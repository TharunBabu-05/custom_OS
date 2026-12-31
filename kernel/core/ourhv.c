#include "ourhv.h"
#include "ourhv_internal.h"
#include "console.h"
#include "lockup.h"
#include "cpu.h"
#include "heap.h"
#include "irq.h"
#include "kfile.h"
#include "memory.h"
#include "process.h"
#include "sha256.h"
#include "crypto.h"
#include "smp.h"
#include "vfs.h"
#include <string.h>

extern int ourhv_run(void);
static bool available;
static struct hv_vm guests[HV_VMS];
static uint64_t serial;
static uint64_t total_smp_rounds, total_concurrent_pairs, total_worker_slices, last_worker_mask;
static unsigned peak_guest_lanes;
extern int
ourhv_enter(struct hv_context *, uint64_t deadline, bool interrupt, uint64_t root, unsigned cpu, struct fp_state *);

void ourhv_init(unsigned long boot_el) { available = boot_el == 2; }
bool ourhv_available(void) { return available; }
static bool hv_same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
bool hv_data_path(const char *path)
{
    const char *prefix = "/data/";
    while (*prefix && *prefix == *path) {
        ++prefix;
        ++path;
    }
    return !*prefix && *path;
}
static size_t path_length(const char *p)
{
    size_t n = 0;
    while (p[n]) { ++n; }
    return n;
}
static bool terminated(const char *text, size_t size)
{
    for (size_t i = 0; i < size; ++i) {
        if (!text[i]) { return true; }
    }
    return false;
}

bool ourhv_command(const char *line)
{
    if (hv_same(line, "hvinfo")) {
        unsigned live = 0, pages = 0, devices = 0, group_pages = 0, group_devices = 0;
        for (unsigned i = 0; i < HV_VMS; ++i) {
            if (!guests[i].token) { continue; }
            ++live;
            pages += guests[i].mem.used;
            devices += 1u + guests[i].rng_enabled + guests[i].network.enabled + (guests[i].disk_bytes != 0);
            if (guests[i].group_weight) {
                group_pages += guests[i].page_limit;
                group_devices += guests[i].device_limit;
            }
        }
        console_write("OurHV v2 VMs=");
        console_u64(live);
        console_write(" pages=");
        console_u64(pages);
        console_write(" smp_rounds=");
        console_u64(total_smp_rounds);
        console_write(" pairs=");
        console_u64(total_concurrent_pairs);
        console_write(" worker_slices=");
        console_u64(total_worker_slices);
        console_write(" worker_mask=");
        console_hex(last_worker_mask);
        console_write(" nat_flows=");
        console_u64(hv_nat_stats_flows());
        console_write(" devices=");
        console_u64(devices);
        console_write(" group_pages=");
        console_u64(group_pages);
        console_write(" group_devices=");
        console_u64(group_devices);
        console_write(" peak_guest_lanes=");
        console_u64(peak_guest_lanes);
        console_write(available ? " EL2 ready\n" : " EL2 unavailable\n");
        return true;
    }
    const char *name = "hvtest";
    while (*name && *line == *name) {
        ++line;
        ++name;
    }
    if (*line || *name) { return false; }
    if (!available) {
        console_write("OurHV requires QEMU virtualization=on and an EL2 boot.\n");
        return true;
    }
    uint64_t flags = irq_save();
    int result = ourhv_run();
    irq_restore(flags);
    console_write(
        result == 1 ? "PASS: OurHV guest boot, stage-2 RAM, HVC, trapped MMIO and unmapped IPA.\n"
                    : "FAIL: OurHV guest stopped before completing its probe.\n");
    return true;
}

uint64_t hv_domain_owner(const struct hv_vm *vm) { return UINT64_MAX - 64 - (uint64_t)(vm - guests); }

struct hv_vm *hv_nat_guest_slot(unsigned vm_index)
{
    if (vm_index >= HV_VMS) { return NULL; }
    struct hv_vm *vm = &guests[vm_index];
    return vm->token && vm->network.enabled && vm->network.uplink ? vm : NULL;
}

static struct hv_vm *lookup(uint64_t owner, uint64_t token)
{
    unsigned at = token & 255;
    if (!at || at > HV_VMS) { return NULL; }
    struct hv_vm *vm = &guests[at - 1];
    return vm->token == token && vm->owner == owner && !vm->running ? vm : NULL;
}

static void network_deliver(struct hv_vm *from, struct hv_vm *to)
{
    struct hv_network *src = &from->network, *dst = &to->network;
    if (!src->tx_size || src->tx_copied || dst->rx_size || (dst->device.status & 15) != 15 ||
        !dst->device.queue[0].ready) {
        return;
    }
    memcpy(dst->rx, src->tx, src->tx_size);
    dst->rx_copied = dst->rx_size = src->tx_size;
    src->tx_size = 0;
    hv_devices_poll(to);
}

static void network_forward(struct hv_vm *vm)
{
    if (!vm->network_peer) { return; }
    struct hv_vm *peer = lookup(vm->owner, vm->network_peer);
    if (peer && peer->network_peer == vm->token) {
        network_deliver(vm, peer);
        network_deliver(peer, vm);
    }
}

static enum fs_result network_link(struct hv_vm *vm, uint64_t token)
{
    if (!token) {
        struct hv_vm *peer = lookup(vm->owner, vm->network_peer);
        if (peer) { peer->network_peer = 0; }
        vm->network_peer = 0;
        return FS_OK;
    }
    struct hv_vm *peer = lookup(vm->owner, token);
    if (!peer || peer == vm) { return FS_BAD_HANDLE; }
    if (vm->network.uplink || peer->network.uplink) { return FS_BUSY; }
    if (!vm->network.enabled || !peer->network.enabled) { return FS_NOT_READY; }
    if (vm->network_peer || peer->network_peer || vm->network.tx_copied || peer->network.tx_copied) { return FS_BUSY; }
    vm->network_peer = peer->token;
    peer->network_peer = vm->token;
    network_forward(vm);
    return FS_OK;
}

static void destroy(struct hv_vm *vm)
{
    (void)network_link(vm, 0);
    hv_nat_release_vm((unsigned)(vm - guests));
    hv_console_close(vm);
    hv_detach_disk(vm);
    hv_memory_destroy(&vm->mem);
    memset(vm, 0, sizeof(*vm));
}

static struct hv_vm *create(uint64_t owner)
{
    for (unsigned i = 0; i < HV_VMS; ++i) {
        struct hv_vm *vm = &guests[i];
        if (vm->token) { continue; }
        if (serial == UINT64_MAX >> 8) { return NULL; }
        vm->token = (++serial << 8) | (i + 1);
        vm->owner = owner;
        vm->page_limit = HV_PAGES;
        vm->cpu_limit = 2;
        vm->online_cpus = 1;
        vm->device_limit = 3;
        if (!hv_memory_init(&vm->mem) || !hv_console_open(vm)) {
            destroy(vm);
            return NULL;
        }
        vm->regs[0].sctlr = 0x30d00800;
        vm->regs[0].pstate = 0x3c5;
        vm->gic[0].enabled = 0xffff;
        vm->clock_base = timer_ticks();
        return vm;
    }
    return NULL;
}

void ourhv_close_owner(uint64_t owner)
{
    for (unsigned i = 0; i < HV_VMS; ++i) {
        if (guests[i].token && guests[i].owner == owner && !guests[i].running) { destroy(&guests[i]); }
    }
}

static void record(struct hv_vm *vm, const struct hv_context *regs, unsigned reason, uint64_t ipa, uint64_t value)
{
    if (vm->event_count == HV_EVENTS) {
        vm->event_at = (vm->event_at + 1) % HV_EVENTS;
        --vm->event_count;
        ++vm->lost;
    }
    unsigned at = (vm->event_at + vm->event_count++) % HV_EVENTS;
    vm->events[at] = (struct uos_hv_event){reason, regs->pc, regs->esr, ipa, value};
}

static bool valid_pstate(uint64_t pstate)
{
    uint64_t mode = pstate & 15;
    const uint64_t supported = UINT64_C(0xf00003cf) | (UINT64_C(1) << 22); /* NZCV, DAIF, mode and PAN. */
    return !(pstate & ~supported) && (mode == 5 || mode == 4 || mode == 0);
}

static bool valid_entry(struct hv_vm *vm, uint64_t pc)
{
    unsigned rights;
    return !(pc & 3) && hv_page_at(&vm->mem, pc, &rights) && (rights & HV_RAM_EXEC);
}

static struct hv_gic *cpu_gic(struct hv_vm *vm, unsigned cpu) { return &vm->gic[cpu]; }

static bool psci(struct hv_vm *vm, struct hv_context *r, unsigned cpu)
{
    int64_t result = 0;
    switch ((uint32_t)r->x[0]) {
        case 0x84000000: result = 0x00010000; break;
        case 0x84000002:
            if (cpu) {
                vm->online_cpus &= ~(1u << cpu);
            } else {
                result = -3;
            }
            break;
        case 0x84000003:
        case 0xc4000003:
            if (r->x[1] >= vm->cpu_limit) {
                result = -2;
                break;
            }
            unsigned target = (unsigned)r->x[1];
            if (vm->online_cpus & (1u << target)) {
                result = -4;
                break;
            }
            uint64_t entry = r->x[0] == 0x84000003 ? (uint32_t)r->x[2] : r->x[2];
            if (!valid_entry(vm, entry)) {
                result = -9;
                break;
            }
            vm->regs[target] = (struct hv_context){.pc = entry, .pstate = 0x3c5, .sctlr = 0x30d00800};
            memset(&vm->fp[target], 0, sizeof(vm->fp[target]));
            vm->fp_used[target] = false;
            vm->regs[target].x[0] = r->x[0] == 0x84000003 ? (uint32_t)r->x[3] : r->x[3];
            vm->gic[target] = (struct hv_gic){.enabled = 0xffff};
            memset(vm->sgi_sources[target], 0, sizeof(vm->sgi_sources[target]));
            vm->online_cpus |= 1u << target;
            break;
        case 0x84000004:
        case 0xc4000004:
            result = r->x[1] >= vm->cpu_limit || r->x[2] ? -2 : !(vm->online_cpus & (1u << r->x[1]));
            break;
        case 0x84000008: vm->halted = true; break;
        case 0x8400000a:
            switch (r->x[1]) {
                case 0x84000000:
                case 0x84000002:
                case 0x84000003:
                case 0xc4000003:
                case 0x84000004:
                case 0xc4000004:
                case 0x84000008:
                case 0x8400000a: break;
                default: result = -1; break;
            }
            break;
        default: return false;
    }
    r->x[0] = (uint64_t)result;
    return true;
}

/* GICD_CPENDSGIR (0xf10) and GICD_SPENDSGIR (0xf20): one byte per SGI, one
 * bit per source CPU. A guest clears them before it closes its SGI route. */
static void guest_sgi_pending(struct hv_vm *vm, unsigned cpu, uint64_t ipa, bool write, uint32_t *value)
{
    struct hv_gic *g = cpu_gic(vm, cpu);
    bool set = (ipa & 0x20) != 0;
    uint32_t state = 0;
    for (unsigned i = 0; i < 4; ++i) {
        unsigned id = (unsigned)(ipa & 12u) + i;
        uint8_t *sources = &vm->sgi_sources[cpu][id], bits = (*value >> (8 * i)) & ((1u << vm->cpu_limit) - 1);
        if (write && bits) {
            *sources = set ? *sources | bits : *sources & ~bits;
            g->pending = *sources ? g->pending | (1ULL << id) : g->pending & ~(1ULL << id);
        }
        state |= (uint32_t)*sources << (8 * i);
    }
    if (!write) { *value = state; }
}

static bool
guest_gic_inner(struct hv_vm *vm, unsigned cpu, uint64_t ipa, bool write, uint32_t *value, uint32_t *sgi_targets)
{
    struct hv_gic *g = cpu_gic(vm, cpu);
    if (ipa >= HV_GICD + 0xf10 && ipa < HV_GICD + 0xf30) {
        guest_sgi_pending(vm, cpu, ipa, write, value);
        return true;
    }
    if (ipa == HV_GICD + 0xf00 && write) {
        unsigned filter = (*value >> 24) & 3, targets = (*value >> 16) & 255, id = *value & 15;
        if (filter == 1) { targets = vm->online_cpus & ~(1u << cpu); }
        if (filter == 2) { targets = 1u << cpu; }
        if (filter == 3) { targets = 0; }
        for (unsigned peer = 0; peer < vm->cpu_limit; ++peer) {
            if (!(targets & vm->online_cpus & (1u << peer))) { continue; }
            vm->sgi_sources[peer][id] |= 1u << cpu;
            cpu_gic(vm, peer)->pending |= 1ULL << id;
            if (sgi_targets) { *sgi_targets |= 1u << peer; }
        }
        return true;
    }
    if (ipa == HV_GICD + 4 && !write) {
        *value = 1 | ((vm->cpu_limit - 1) << 5);
        return true;
    }
    if (ipa >= HV_GICD + 0x800 && ipa < HV_GICD + 0x820 && !write) {
        *value = 0x01010101u << cpu;
        return true;
    }
    if (!hv_gic_mmio(g, ipa, write, value)) { return false; }
    if (ipa == HV_GICD && write) { __atomic_store_n(&vm->gic[0].distributor, g->distributor, __ATOMIC_RELEASE); }
    if (ipa == HV_GICC + 12 && *value < 16) {
        unsigned id = *value;
        uint8_t *sources = &vm->sgi_sources[cpu][id];
        if (*sources) {
            unsigned source = (unsigned)__builtin_ctz((unsigned)*sources);
            *sources &= ~(1u << source);
            *value |= source << 10;
        }
        if (!*sources) { g->pending &= ~(1ULL << id); }
    }
    return true;
}

static bool guest_gic(struct hv_vm *vm, unsigned cpu, uint64_t ipa, bool write, uint32_t *value, uint32_t *sgi_targets)
{
    unsigned slot = smp_current_slot();
    if (!smp_lock_acquire(&vm->lock, slot, timer_ticks(), timer_frequency() / 20 + 1)) { return false; }
    bool ok = guest_gic_inner(vm, cpu, ipa, write, value, sgi_targets);
    smp_lock_release(&vm->lock, slot);
    return ok;
}

static int try_gic_mmio(struct hv_vm *vm, struct hv_context *r, unsigned cpu, uint64_t ipa, uint32_t *sgi_targets)
{
    if (ipa < HV_GICD || ipa >= HV_GICC + 4096 || (r->esr & ((1u << 10) | (1u << 7)))) { return -1; }
    unsigned dfsc = r->esr & 63u;
    if (dfsc < 4 || dfsc > 7 || !(r->esr & (1u << 24)) || (r->esr & (1u << 21))) { return -1; }
    unsigned access = (r->esr >> 22) & 3u;
    bool write = (r->esr & (1u << 6)) != 0;
    bool narrow = access < 2 && ipa >= HV_GICD + 0x400 && ipa < HV_GICD + 0x440;
    if ((!narrow && access != 2) || (ipa & ((1u << access) - 1))) { return -1; }
    unsigned reg = (r->esr >> 16) & 31u;
    uint32_t value = reg < 31 ? (uint32_t)r->x[reg] : 0;
    bool handled;
    if (narrow) {
        uint32_t word = 0;
        uint64_t aligned = ipa & ~UINT64_C(3);
        unsigned shift = (ipa & 3) * 8, mask = access ? 0xffffu : 0xffu;
        unsigned slot = smp_current_slot();
        if (!smp_lock_acquire(&vm->lock, slot, timer_ticks(), timer_frequency() / 20 + 1)) { return -1; }
        handled = guest_gic_inner(vm, cpu, aligned, false, &word, NULL);
        if (handled && write) {
            word = (word & ~(mask << shift)) | ((value & mask) << shift);
            handled = guest_gic_inner(vm, cpu, aligned, true, &word, sgi_targets);
        } else {
            value = (word >> shift) & mask;
        }
        smp_lock_release(&vm->lock, slot);
    } else {
        handled = guest_gic(vm, cpu, ipa, write, &value, sgi_targets);
    }
    if (!handled) { return -1; }
    if (!write && reg < 31) { r->x[reg] = value; }
    r->pc += 4;
    return 1;
}

/* Hardware omits ISV for writeback addressing. Decode the single-register
 * word forms for a flat guest and publish writeback only after MMIO succeeds. */
static bool
writeback_mmio(struct hv_vm *vm, struct hv_context *r, unsigned cpu, uint64_t ipa, bool write, uint32_t *sgi_targets)
{
    unsigned rights;
    uint8_t bytes[4];
    if ((r->sctlr & 1) || (r->pc & 3) || !hv_page_at(&vm->mem, r->pc, &rights) || !(rights & HV_RAM_EXEC) ||
        !hv_memory_copy(&vm->mem, r->pc, bytes, sizeof(bytes), false, false)) {
        return false;
    }
    uint32_t insn = (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
    unsigned mode = (insn >> 10) & 3u;
    if ((insn & 0xffe00000u) != (write ? 0xb8000000u : 0xb8400000u) || (mode != 1 && mode != 3)) { return false; }
    unsigned reg = insn & 31u, base = (insn >> 5) & 31u;
    if (reg == base && base != 31) { return false; }
    uint64_t *address = base == 31 ? ((r->pstate & 1) ? &r->sp1 : &r->sp0) : &r->x[base];
    unsigned immediate = (insn >> 12) & 511u;
    uint64_t next = *address + (uint64_t)(immediate >= 256 ? (int)immediate - 512 : (int)immediate);
    if ((mode == 3 ? next : *address) != ipa || (ipa & 3)) { return false; }
    uint32_t value = reg < 31 ? (uint32_t)r->x[reg] : 0;
    if (!guest_gic(vm, cpu, ipa, write, &value, sgi_targets) && !hv_device_mmio(vm, ipa, write, &value)) {
        return false;
    }
    *address = next;
    if (!write && reg < 31) { r->x[reg] = value; }
    record(vm, r, HV_EXIT_MMIO, ipa, value);
    r->pc += 4;
    return true;
}

static unsigned
emulate(struct hv_vm *vm, struct hv_context *r, unsigned cpu, unsigned peer_worker_mask, bool *secondary_started)
{
    if (r->exit_kind == 2) {
        record(vm, r, HV_EXIT_BUDGET, 0, 0);
        return HV_EXIT_BUDGET;
    }
    if (r->exit_kind != 1) {
        vm->halted = true;
        record(vm, r, HV_EXIT_FAULT, 0, 0);
        return HV_EXIT_FAULT;
    }
    unsigned ec = (r->esr >> 26) & 63u;
    if (ec == 7 && !vm->fp_used[cpu]) {
        vm->fp_used[cpu] = true;
        return 0;
    }
    if (ec == 0x16) {
        unsigned call = r->esr & 65535u;
        if (!call) {
            if (!smp_lock_acquire(&vm->lock, SMP_LOCK_BOOT, timer_ticks(), timer_frequency() / 20 + 1)) {
                r->pc -= 4; /* HVC saves the address of the following instruction. */
                return HV_EXIT_BUDGET;
            }
            unsigned previous = vm->online_cpus;
            bool handled = psci(vm, r, cpu);
            if ((vm->online_cpus & ~previous) && secondary_started) { *secondary_started = true; }
            smp_lock_release(&vm->lock, SMP_LOCK_BOOT);
            if (handled) {
                if (!vm->halted) { return 0; }
                record(vm, r, HV_EXIT_HALT, 0, 0);
                return HV_EXIT_HALT;
            }
        }
        unsigned reason = call == 0x82 ? HV_EXIT_HALT : HV_EXIT_HVC;
        if (reason == HV_EXIT_HALT) { vm->halted = true; }
        record(vm, r, reason, call, r->x[0]);
        return reason;
    }
    if (ec == 1) {
        record(vm, r, HV_EXIT_WAIT, 0, 0);
        r->pc += 4;
        return HV_EXIT_WAIT;
    }
    /* Preserve the guest counter epoch without exposing the host counter. */
    if (ec == 0x18 && (r->esr & UINT64_C(0x1fffc1f)) == UINT64_C(0x32f801)) {
        unsigned reg = (r->esr >> 5) & 31u;
        if (reg < 31) { r->x[reg] = timer_ticks() - vm->clock_base; }
        r->pc += 4;
        return 0;
    }
    /* Guests have only the virtual timer. A CPU that starts still turns the
     * physical one off (CNTP_CTL_EL0), so ignore that; enabling it faults. */
    if (ec == 0x18 && (r->esr & UINT64_C(0x1fffc1f)) == UINT64_C(0x32f804)) {
        unsigned reg = (r->esr >> 5) & 31u;
        if (reg == 31 || !(r->x[reg] & 1)) {
            r->pc += 4;
            return 0;
        }
    }
    uint64_t ipa = (r->sctlr & 1) ? ((r->hpfar & UINT64_C(0xfffffffff0)) << 8) | (r->far & 4095) : r->far;
    if ((ec == 0x24 || ec == 0x25) && !(r->esr & ((1u << 10) | (1u << 7)))) {
        bool write = (r->esr & (1u << 6)) != 0;
        unsigned dfsc = r->esr & 63u;
        uint32_t sgi_targets = 0;
        if (write && (dfsc >= 13 && dfsc <= 15) && hv_write_fault(&vm->mem, ipa)) { return 0; }
        if (dfsc >= 4 && dfsc <= 7 && !(r->esr & (1u << 24)) && writeback_mmio(vm, r, cpu, ipa, write, &sgi_targets)) {
            if (sgi_targets && peer_worker_mask) { smp_hv_kick(peer_worker_mask); }
            return 0;
        }
        int gic_status = try_gic_mmio(vm, r, cpu, ipa, &sgi_targets);
        if (gic_status > 0) {
            uint32_t value = (uint32_t)((r->esr >> 16) & 31u) < 31 ? (uint32_t)r->x[(r->esr >> 16) & 31u] : 0;
            record(vm, r, HV_EXIT_MMIO, ipa, value);
            if (sgi_targets && peer_worker_mask) { smp_hv_kick(peer_worker_mask); }
            return 0;
        }
        unsigned access = (r->esr >> 22) & 3u;
        if (dfsc >= 4 && dfsc <= 7 && (r->esr & (1u << 24)) && !write && !access && ipa >= HV_NET + 0x100 &&
            ipa < HV_NET + 0x106) {
            uint32_t value = 0;
            unsigned reg = (r->esr >> 16) & 31u;
            if (hv_device_mmio(vm, ipa, false, &value)) {
                if (reg < 31) { r->x[reg] = value & 255u; }
                r->pc += 4;
                return 0;
            }
        }
        if (dfsc >= 4 && dfsc <= 7 && (r->esr & (1u << 24)) && !(r->esr & (1u << 21)) && access == 2 && !(ipa & 3)) {
            unsigned reg = (r->esr >> 16) & 31u;
            uint32_t value = reg < 31 ? (uint32_t)r->x[reg] : 0;
            if (hv_device_mmio(vm, ipa, write, &value)) {
                if (!write && reg < 31) { r->x[reg] = value; }
                record(vm, r, HV_EXIT_MMIO, ipa, value);
                r->pc += 4;
                return 0;
            }
        }
    }
    vm->halted = true;
    record(vm, r, HV_EXIT_FAULT, ipa, r->far);
    return HV_EXIT_FAULT;
}

struct hv_lane_job {
    struct hv_vm *vm;
    struct hv_context *regs;
    uint64_t end;
    unsigned cpu, lock_slot, peer_worker_mask, reason;
    bool worker_only, pending_emulate, faulted;
};

static bool worker_emulate(struct hv_lane_job *job)
{
    struct hv_vm *vm = job->vm;
    struct hv_context *r = job->regs;
    if (r->exit_kind != 1) {
        job->pending_emulate = r->exit_kind != 2;
        return r->exit_kind == 2;
    }
    unsigned ec = (r->esr >> 26) & 63u;
    if (ec == 7 && !vm->fp_used[job->cpu]) {
        vm->fp_used[job->cpu] = true;
        return true;
    }
    if (ec == 0x18 && (r->esr & UINT64_C(0x1fffc1f)) == UINT64_C(0x32f801)) {
        unsigned reg = (r->esr >> 5) & 31u;
        if (reg < 31) { r->x[reg] = timer_ticks() - vm->clock_base; }
        r->pc += 4;
        return true;
    }
    if (ec == 0x24 || ec == 0x25) {
        uint64_t ipa = (r->sctlr & 1) ? ((r->hpfar & UINT64_C(0xfffffffff0)) << 8) | (r->far & 4095) : r->far;
        uint32_t targets = 0;
        if (try_gic_mmio(vm, r, job->cpu, ipa, &targets) > 0) {
            if ((targets & ~(1u << job->cpu)) && job->peer_worker_mask) { smp_hv_kick(job->peer_worker_mask); }
            return true;
        }
    }
    job->pending_emulate = true;
    return false;
}

static void lane_loop(struct hv_lane_job *job)
{
    struct hv_vm *vm = job->vm;
    struct hv_context *regs = job->regs;
    unsigned cpu = job->cpu, slot = job->lock_slot;
    struct hv_gic *gic = cpu_gic(vm, cpu);
    uint64_t hz = timer_frequency(), kick_window = hz / 2000 + 1;
    for (unsigned i = 0; i < 128 && !job->reason; ++i) {
        lockup_progress(); /* a guest exit is progress (task 585) */
        if (job->worker_only && __atomic_load_n(&vm->stop_workers, __ATOMIC_ACQUIRE)) {
            job->reason = HV_EXIT_BUDGET;
            break;
        }
        if (!job->worker_only) { hv_devices_poll(vm); }
        uint64_t now = timer_ticks();
        if ((int64_t)(now - job->end) >= 0) {
            job->reason = HV_EXIT_BUDGET;
            break;
        }
        if (!smp_lock_acquire(&vm->lock, slot, now, hz / 20 + 1)) {
            job->reason = HV_EXIT_BUDGET;
            break;
        }
        uint64_t timer = 1ULL << HV_IRQ_TIMER, deadline = job->end;
        int64_t remaining = (int64_t)(regs->cntv_cval - (now - vm->clock_base));
        if ((regs->cntv_ctl & 3u) == 1 && remaining <= 0) {
            gic->pending |= timer;
        } else {
            gic->pending &= ~timer;
        }
        if ((regs->cntv_ctl & 3u) == 1 && remaining > 0 && (uint64_t)remaining < job->end - now) {
            deadline = now + (uint64_t)remaining;
        }
        if (!job->worker_only && job->peer_worker_mask && deadline - now > kick_window) {
            deadline = now + kick_window;
        }
        gic->distributor = __atomic_load_n(&vm->gic[0].distributor, __ATOMIC_ACQUIRE);
        bool irq_pending = hv_gic_irq(gic) < 64;
        smp_lock_release(&vm->lock, slot);
        regs->cnt_offset = vm->clock_base;
        uint64_t flags = irq_save();
        int ok = ourhv_enter(
            regs, deadline, irq_pending, vm->mem.tables[0] | ((uint64_t)(vm - guests + 2) << 48), cpu,
            vm->fp_used[cpu] ? &vm->fp[cpu] : NULL);
        irq_restore(flags);
        if (ok) {
            job->faulted = true;
            job->reason = HV_EXIT_FAULT;
            break;
        }
        if (regs->exit_kind == 2 && deadline != job->end && (int64_t)(timer_ticks() - deadline) >= 0) { continue; }
        if (job->worker_only) {
            if (!worker_emulate(job)) { break; }
            continue;
        }
        bool started = false;
        job->reason = emulate(vm, regs, cpu, job->peer_worker_mask, &started);
        if (started && !job->reason && !job->peer_worker_mask) {
            unsigned mask = 0;
            if (smp_hv_workers(&mask) > 0) { break; }
        }
        if (!(vm->online_cpus & (1u << cpu)) && !job->reason) { job->reason = HV_EXIT_WAIT; }
    }
    if (!job->worker_only && job->peer_worker_mask &&
        (vm->halted || job->reason == HV_EXIT_FAULT || job->reason == HV_EXIT_HVC || job->reason == HV_EXIT_HALT)) {
        __atomic_store_n(&vm->stop_workers, true, __ATOMIC_RELEASE);
        smp_hv_kick(job->peer_worker_mask);
    }
}

static void worker_lane_run(unsigned slot, void *context)
{
    struct hv_lane_job *job = context;
    job->lock_slot = slot;
    lane_loop(job);
}

static void boot_lane_run(void *context)
{
    struct hv_lane_job *job = context;
    job->lock_slot = SMP_LOCK_BOOT;
    lane_loop(job);
}

static unsigned finish_worker_job(struct hv_lane_job *job)
{
    struct hv_vm *vm = job->vm;
    if (job->faulted) {
        vm->halted = true;
        record(vm, job->regs, HV_EXIT_FAULT, 0, 0);
        return HV_EXIT_FAULT;
    }
    if (job->pending_emulate) { return emulate(vm, job->regs, job->cpu, 0, NULL); }
    return job->reason;
}

static unsigned next_online_cpu(struct hv_vm *vm)
{
    for (unsigned i = 0; i < vm->cpu_limit; ++i) {
        unsigned cpu = vm->next_cpu;
        vm->next_cpu = (cpu + 1) % vm->cpu_limit;
        if (vm->online_cpus & (1u << cpu)) { return cpu; }
    }
    return 0; /* The boot CPU is always online. */
}

static unsigned parallel_round(struct hv_vm *vm, uint64_t end, unsigned workers)
{
    struct hv_lane_job boot_job = {.vm = vm, .regs = &vm->regs[0], .end = end};
    struct hv_lane_job jobs[HV_MAX_VCPUS - 1];
    smp_hv_fn lanes[HV_MAX_VCPUS - 1];
    void *contexts[HV_MAX_VCPUS - 1];
    unsigned count = 0, mask = 0, pending = vm->online_cpus & ~1u;
    for (unsigned attempt = 0; workers && pending && attempt < vm->cpu_limit; ++attempt) {
        unsigned cpu = next_online_cpu(vm);
        if (!(pending & (1u << cpu))) { continue; }
        pending &= ~(1u << cpu);
        unsigned worker = workers & (0u - workers);
        mask |= worker;
        workers &= ~worker;
        jobs[count] =
            (struct hv_lane_job){.vm = vm, .regs = &vm->regs[cpu], .end = end, .cpu = cpu, .worker_only = true};
        lanes[count] = worker_lane_run;
        contexts[count] = &jobs[count];
        ++count;
    }
    boot_job.peer_worker_mask = mask;
    for (unsigned i = 0; i < count; ++i) { jobs[i].peer_worker_mask = mask; }
    __atomic_store_n(&vm->stop_workers, false, __ATOMIC_RELEASE);
    hv_devices_poll(vm);
    smp_hv_round(lanes, contexts, mask, boot_lane_run, &boot_job);
    ++vm->smp_rounds;
    vm->concurrent_pairs += count;
    vm->worker_slices += count;
    ++total_smp_rounds;
    total_concurrent_pairs += count;
    total_worker_slices += count;
    last_worker_mask = mask;
    if (count + 1 > peak_guest_lanes) { peak_guest_lanes = count + 1; }

    unsigned worker_reason = 0, worker_progress = 0;
    for (unsigned i = 0; i < count; ++i) {
        unsigned reason = finish_worker_job(&jobs[i]);
        worker_progress |= jobs[i].pending_emulate;
        if (reason == HV_EXIT_FAULT || reason == HV_EXIT_HALT || reason == HV_EXIT_HVC) { worker_reason = reason; }
    }
    if (boot_job.faulted) {
        vm->halted = true;
        record(vm, boot_job.regs, HV_EXIT_FAULT, 0, 0);
        return HV_EXIT_FAULT;
    }
    if (worker_reason) { return worker_reason; }
    if (boot_job.reason == HV_EXIT_WAIT) { return hv_gic_irq(&vm->gic[0]) < 64 ? 0 : HV_EXIT_WAIT; }
    if (boot_job.reason) { return boot_job.reason; }
    return !worker_progress && (int64_t)(timer_ticks() - end) >= 0 ? HV_EXIT_BUDGET : 0;
}

static unsigned run(struct hv_vm *vm, unsigned usec)
{
    if (vm->halted || (!vm->started && !valid_entry(vm, vm->regs[0].pc))) { return 0; }
    uint64_t budget = (timer_frequency() * usec + 999999) / 1000000;
    uint64_t end = timer_ticks() + budget;
    vm->running = vm->started = true;
    unsigned reason = 0;
    for (unsigned round = 0; round < 16 && !reason; ++round) {
        uint64_t now = timer_ticks();
        if ((int64_t)(now - end) >= 0) {
            reason = HV_EXIT_BUDGET;
            break;
        }
        unsigned worker_mask = 0;
        if (vm->online_cpus != 1 && !vm->group_weight && smp_hv_workers(&worker_mask)) {
            reason = parallel_round(vm, end, worker_mask);
        } else {
            unsigned cpu = next_online_cpu(vm);
            struct hv_lane_job job = {.vm = vm, .regs = &vm->regs[cpu], .end = end, .cpu = cpu};
            boot_lane_run(&job);
            if (job.faulted) {
                vm->halted = true;
                record(vm, job.regs, HV_EXIT_FAULT, 0, 0);
                reason = HV_EXIT_FAULT;
            } else if (job.reason) {
                reason = job.reason;
            } else if (vm->online_cpus == 1 || !smp_hv_workers(&worker_mask)) {
                reason = HV_EXIT_BUDGET;
            }
        }
    }
    vm->running = false;
    return reason ? reason : HV_EXIT_BUDGET;
}

#define SNAPSHOT_VERSION 6u
struct snapshot {
    uint8_t tag[8], digest[32], disk_digest[32];
    uint64_t version, clock, slot_count, dirty, flags;
    struct hv_context regs;
    struct hv_gic gic;
    struct hv_virtio devices[2];
    char disk[RAMFS_PATH_MAX];
    struct hv_slot slots[HV_SLOTS];
};
struct snapshot_cpus {
    struct hv_context secondary;
    struct hv_gic gic;
    uint64_t online, next;
    uint8_t sources[2][16];
};
struct snapshot_runtime {
    uint32_t fp_mask, network;
    uint32_t rx_size, rx_copied, tx_size, tx_copied;
    struct hv_virtio net_device;
    unsigned char fp[2][sizeof(struct fp_state)];
    uint8_t rx[HV_FRAME_MAX], tx[HV_FRAME_MAX];
};
struct snapshot_inventory {
    struct uos_hv_inventory data;
    char overlay[RAMFS_PATH_MAX];
};
/* Versions 1–5 retain their original layout. The four-vCPU profile
 * appends state for vCPUs 2 and 3 before the dirty page records. */
struct snapshot_extra_cpu {
    struct hv_context regs;
    struct hv_gic gic;
    unsigned char fp[sizeof(struct fp_state)];
    uint8_t sources[16];
};
struct snapshot_extended_cpus {
    uint32_t online, fp_mask;
    struct snapshot_extra_cpu extra[HV_MAX_VCPUS - 2];
};

static unsigned device_mask(const struct hv_vm *vm)
{
    return HV_DEVICE_CONSOLE | (vm->disk_bytes ? HV_DEVICE_BLOCK : 0) | (vm->network.enabled ? HV_DEVICE_NETWORK : 0) |
        (vm->rng_enabled ? HV_DEVICE_ENTROPY : 0);
}

static bool overlay_available(const char *path)
{
    for (unsigned i = 0; i < HV_VMS; ++i) {
        if (guests[i].overlay && hv_same(path, guests[i].overlay_path)) { return false; }
    }
    return true;
}

static size_t snapshot_extra(uint64_t version)
{
    switch (version) {
        case 2: return sizeof(struct snapshot_cpus);
        case 3: return sizeof(struct snapshot_cpus) + sizeof(struct snapshot_runtime);
        case 4: return snapshot_extra(3) + sizeof(struct snapshot_inventory);
        case 5: return snapshot_extra(4) + sizeof(struct hv_virtio);
        case 6: return snapshot_extra(5) + sizeof(struct snapshot_extended_cpus);
        default: return 0;
    }
}
static const unsigned char tag[8] = {'O', 'U', 'R', 'H', 'V', 'C', 'P', 0};

static void hash_snapshot(const void *bytes, size_t length, unsigned char out[32])
{
    struct sha256 sum;
    sha256_init(&sum);
    size_t at = offsetof(struct snapshot, disk_digest);
    sha256_update(&sum, (const uint8_t *)bytes + at, length - at);
    sha256_final(&sum, out);
}

static enum fs_result save(struct hv_vm *vm, const char *path)
{
    if (!hv_devices_valid(vm)) { return FS_CORRUPT; }
    unsigned version = vm->cpu_limit > 2 ? SNAPSHOT_VERSION : vm->rng_enabled || vm->device_limit > 3 ? 5 : 4;
    if (hv_same(path, vm->disk_path) || hv_same(path, vm->overlay_path)) { return FS_INVALID_PATH; }
    unsigned dirty = 0;
    for (unsigned i = 0; i < vm->mem.used; ++i) { dirty += vm->mem.pages[i].dirty; }
    size_t bytes = sizeof(struct snapshot) + snapshot_extra(version) + dirty * (sizeof(uint64_t) + PAGE_SIZE);
    if (bytes > vfs_write_limit(path)) { return FS_FILE_TOO_LARGE; }
    struct snapshot *header = kvmalloc(bytes);
    if (!header) { return FS_NO_MEMORY; }
    memset(header, 0, sizeof(*header));
    memcpy(header->tag, tag, sizeof(tag));
    header->version = version;
    header->clock = timer_ticks() - vm->clock_base;
    header->slot_count = vm->mem.slot_count;
    header->dirty = dirty;
    header->flags = vm->started | (vm->halted << 1);
    header->regs = vm->regs[0];
    header->gic = vm->gic[0];
    memcpy(header->devices, vm->dev, sizeof(vm->dev));
    memcpy(header->disk, vm->disk_path, sizeof(header->disk));
    memcpy(header->slots, vm->mem.slots, sizeof(header->slots));
    struct snapshot_cpus *cpus = (void *)(header + 1);
    memset(cpus, 0, sizeof(*cpus));
    cpus->secondary = vm->regs[1];
    cpus->gic = vm->gic[1];
    cpus->online = (vm->online_cpus >> 1) & 1u;
    cpus->next = vm->next_cpu;
    memcpy(cpus->sources, vm->sgi_sources, sizeof(cpus->sources));
    {
        struct snapshot_runtime *runtime = (void *)(cpus + 1);
        memset(runtime, 0, sizeof(*runtime));
        for (unsigned cpu = 0; cpu < 2; ++cpu) {
            if (!vm->fp_used[cpu]) { continue; }
            runtime->fp_mask |= 1u << cpu;
            memcpy(runtime->fp[cpu], &vm->fp[cpu], sizeof(vm->fp[cpu]));
        }
        if (vm->network.enabled) {
            runtime->network = vm->network.uplink ? 2 : 1;
            runtime->net_device = vm->network.device;
            runtime->rx_size = vm->network.rx_size;
            runtime->rx_copied = vm->network.rx_copied;
            runtime->tx_size = vm->network.tx_size;
            runtime->tx_copied = vm->network.tx_copied;
            memcpy(runtime->rx, vm->network.rx, runtime->rx_copied);
            memcpy(runtime->tx, vm->network.tx, runtime->tx_size);
        }
    }
    enum fs_result result = FS_IO;
    struct snapshot_inventory *inventory = (void *)((unsigned char *)(header + 1) + snapshot_extra(3));
    memset(inventory, 0, sizeof(*inventory));
    inventory->data = (struct uos_hv_inventory){
        version, vm->mem.used, vm->page_limit, vm->cpu_limit, vm->device_limit, device_mask(vm), vm->disk_bytes,
        {0},     {0}};
    memcpy(inventory->overlay, vm->overlay_path, sizeof(inventory->overlay));
    if (version >= 5) { memcpy((unsigned char *)(header + 1) + snapshot_extra(4), &vm->rng, sizeof(vm->rng)); }
    if (version >= 6) {
        struct snapshot_extended_cpus *extended = (void *)((unsigned char *)(header + 1) + snapshot_extra(5));
        memset(extended, 0, sizeof(*extended));
        extended->online = vm->online_cpus;
        for (unsigned cpu = 2; cpu < vm->cpu_limit; ++cpu) {
            struct snapshot_extra_cpu *extra = &extended->extra[cpu - 2];
            extra->regs = vm->regs[cpu];
            extra->gic = vm->gic[cpu];
            memcpy(extra->sources, vm->sgi_sources[cpu], sizeof(extra->sources));
            if (vm->fp_used[cpu]) {
                extended->fp_mask |= 1u << cpu;
                memcpy(extra->fp, &vm->fp[cpu], sizeof(extra->fp));
            }
        }
    }
    if ((!vm->overlay || hv_disk_flush(vm)) && hv_disk_digest(vm, false, header->disk_digest) &&
        hv_disk_digest(vm, true, inventory->data.base_sha256)) {
        memcpy(inventory->data.disk_sha256, header->disk_digest, 32);
        uint8_t *raw = (uint8_t *)(header + 1) + snapshot_extra(version);
        for (unsigned i = 0; i < vm->mem.used; ++i) {
            struct hv_page *p = &vm->mem.pages[i];
            if (!p->dirty) { continue; }
            uint64_t index = i;
            memcpy(raw, &index, sizeof(index));
            memcpy(raw + sizeof(index), (void *)(uintptr_t)p->physical, PAGE_SIZE);
            raw += sizeof(index) + PAGE_SIZE;
        }
        hash_snapshot(header, bytes, header->digest);
        result = vfs_write(path, header, bytes);
        if (result == FS_OK) { result = vfs_data_sync(); }
    }
    (void)kfree(header);
    return result;
}

static bool restore_pages(struct hv_vm *vm, const struct snapshot *header)
{
    for (unsigned i = 0; i < header->slot_count; ++i) {
        const struct hv_slot *s = &header->slots[i];
        if (s->first != vm->mem.used || s->count > vm->page_limit - vm->mem.used ||
            !hv_map(&vm->mem, s->ipa, s->count, s->rights)) {
            return false;
        }
    }
    const uint8_t *raw = (const uint8_t *)(header + 1);
    raw += snapshot_extra(header->version);
    uint64_t next = 0;
    for (unsigned i = 0; i < header->dirty; ++i) {
        uint64_t page;
        memcpy(&page, raw, sizeof(page));
        if (page < next || page >= vm->mem.used) { return false; }
        unsigned slot = 0;
        while (slot + 1 < vm->mem.slot_count && vm->mem.slots[slot + 1].first <= page) { ++slot; }
        const struct hv_slot *s = &vm->mem.slots[slot];
        if (!hv_memory_copy(
                &vm->mem, s->ipa + (page - s->first) * PAGE_SIZE, (void *)(raw + sizeof(page)), PAGE_SIZE, true,
                true)) {
            return false;
        }
        next = page + 1;
        raw += sizeof(page) + PAGE_SIZE;
    }
    return true;
}

static bool snapshot_regs_valid(const struct hv_context *regs)
{ return valid_pstate(regs->pstate) && !(regs->cntv_ctl & ~7ULL) && !(regs->sctlr & (1ULL << 25)); }

static bool restore_extended_cpus(struct hv_vm *vm, const struct snapshot *header)
{
    const struct snapshot_extended_cpus *extended =
        (const void *)((const unsigned char *)(header + 1) + snapshot_extra(5));
    unsigned mask = (1u << vm->cpu_limit) - 1;
    if ((extended->online & 3u) != vm->online_cpus || (extended->online & ~mask) ||
        (extended->fp_mask & ~(mask & ~3u))) {
        return false;
    }
    for (unsigned cpu = 2; cpu < vm->cpu_limit; ++cpu) {
        const struct snapshot_extra_cpu *extra = &extended->extra[cpu - 2];
        if ((extended->online & (1u << cpu)) && !snapshot_regs_valid(&extra->regs)) { return false; }
        for (unsigned id = 0; id < 16; ++id) {
            if (extra->sources[id] & ~mask) { return false; }
        }
        vm->regs[cpu] = extra->regs;
        vm->gic[cpu] = extra->gic;
        memcpy(vm->sgi_sources[cpu], extra->sources, sizeof(extra->sources));
        vm->fp_used[cpu] = (extended->fp_mask & (1u << cpu)) != 0;
        if (vm->fp_used[cpu]) { memcpy(&vm->fp[cpu], extra->fp, sizeof(extra->fp)); }
    }
    vm->online_cpus = extended->online;
    return true;
}

static bool restore_state(struct hv_vm *vm, const struct snapshot *header, const char *bundle)
{
    if (!snapshot_regs_valid(&header->regs) || header->flags > 3 || !terminated(header->disk, sizeof(header->disk))) {
        return false;
    }
    const struct snapshot_inventory *inventory = NULL;
    if (header->version >= 4) {
        inventory = (const void *)((const unsigned char *)(header + 1) + snapshot_extra(3));
        const struct uos_hv_inventory *info = &inventory->data;
        if (info->version != header->version || !info->page_limit || info->page_limit > HV_PAGES ||
            info->pages > info->page_limit || !info->vcpus || info->vcpus > (header->version >= 6 ? HV_MAX_VCPUS : 2) ||
            (header->version >= 6 && info->vcpus <= 2) || !info->device_limit ||
            info->device_limit > (header->version >= 5 ? 4u : 3u) ||
            !terminated(inventory->overlay, sizeof(inventory->overlay))) {
            return false;
        }
        vm->page_limit = (unsigned)info->page_limit;
        vm->cpu_limit = (unsigned)info->vcpus;
        vm->device_limit = (unsigned)info->device_limit;
    }
    if (bundle && !inventory) { return false; }
    char portable_base[RAMFS_PATH_MAX], portable_overlay[RAMFS_PATH_MAX];
    const char *base = header->disk;
    const char *overlay = inventory ? inventory->overlay : "";
    if (bundle && *base) {
        if (!*overlay) { return false; }
        size_t n = path_length(bundle);
        if (n + sizeof("/overlay.ov") > sizeof(portable_overlay)) { return false; }
        memcpy(portable_base, bundle, n);
        memcpy(portable_base + n, "/base.img", sizeof("/base.img"));
        memcpy(portable_overlay, bundle, n);
        memcpy(portable_overlay + n, "/overlay.ov", sizeof("/overlay.ov"));
        base = portable_base;
        if (*overlay) { overlay = portable_overlay; }
    }
    if (*overlay) {
        char absolute[RAMFS_PATH_MAX];
        uint32_t bytes;
        if (!hv_data_path(overlay) || !overlay_available(overlay) ||
            vfs_prepare_in("/", "/", overlay, absolute) != FS_OK || !hv_same(absolute, overlay) ||
            vfs_file_size(absolute, &bytes) != FS_OK || !hv_attach_overlay(vm, base, absolute)) {
            return false;
        }
    } else if (*base && !hv_attach_disk(vm, base)) {
        return false;
    }
    uint8_t disk_digest[32];
    if (!hv_disk_digest(vm, false, disk_digest) ||
        !crypto_equal(disk_digest, header->disk_digest, sizeof(disk_digest))) {
        return false;
    }
    if (inventory &&
        (inventory->data.disk_bytes != vm->disk_bytes || !crypto_equal(disk_digest, inventory->data.disk_sha256, 32) ||
         !hv_disk_digest(vm, true, disk_digest) || !crypto_equal(disk_digest, inventory->data.base_sha256, 32))) {
        return false;
    }
    if (header->version >= 5) {
        vm->rng_enabled = (inventory->data.devices & HV_DEVICE_ENTROPY) != 0;
        memcpy(&vm->rng, (const unsigned char *)(header + 1) + snapshot_extra(4), sizeof(vm->rng));
    }
    if (!restore_pages(vm, header)) { return false; }
    vm->regs[0] = header->regs;
    vm->clock_base = timer_ticks() - header->clock;
    vm->gic[0] = header->gic;
    memcpy(vm->dev, header->devices, sizeof(vm->dev));
    vm->started = (header->flags & 1) != 0;
    vm->halted = (header->flags & 2) != 0;
    if (header->version >= 2) {
        const struct snapshot_cpus *cpus = (const void *)(header + 1);
        if (cpus->online > 1 || cpus->online >= vm->cpu_limit || cpus->next >= vm->cpu_limit ||
            (cpus->online && !snapshot_regs_valid(&cpus->secondary))) {
            return false;
        }
        for (unsigned cpu = 0; cpu < 2; ++cpu) {
            for (unsigned id = 0; id < 16; ++id) {
                unsigned mask = header->version >= 6 ? (1u << vm->cpu_limit) - 1 : 3u;
                if (cpus->sources[cpu][id] & ~mask) { return false; }
            }
        }
        vm->regs[1] = cpus->secondary;
        vm->gic[1] = cpus->gic;
        vm->online_cpus = 1u | ((unsigned)cpus->online << 1);
        vm->next_cpu = (unsigned)cpus->next;
        memcpy(vm->sgi_sources, cpus->sources, sizeof(vm->sgi_sources));
        if (header->version >= 3) {
            const struct snapshot_runtime *runtime = (const void *)(cpus + 1);
            unsigned legacy_cpus = vm->cpu_limit < 2 ? vm->cpu_limit : 2;
            if (runtime->network > 2 || (runtime->fp_mask & ~((1u << legacy_cpus) - 1))) { return false; }
            for (unsigned cpu = 0; cpu < 2; ++cpu) {
                if (!(runtime->fp_mask & (1u << cpu))) { continue; }
                vm->fp_used[cpu] = true;
                memcpy(&vm->fp[cpu], runtime->fp[cpu], sizeof(vm->fp[cpu]));
            }
            if (runtime->network) {
                if (vm->device_limit < 2u + vm->rng_enabled + (vm->disk_bytes != 0)) { return false; }
                vm->network.enabled = true;
                vm->network.uplink = runtime->network == 2;
                vm->network.device = runtime->net_device;
                vm->network.rx_size = runtime->rx_size;
                vm->network.rx_copied = runtime->rx_copied;
                vm->network.tx_size = runtime->tx_size;
                vm->network.tx_copied = runtime->tx_copied;
                if (!hv_network_valid(vm)) { return false; }
                memcpy(vm->network.rx, runtime->rx, runtime->rx_copied);
                memcpy(vm->network.tx, runtime->tx, runtime->tx_size);
                if (vm->network.uplink) { hv_nat_activate_vm((unsigned)(vm - guests), true); }
            }
        }
    }
    if (header->version >= 6 && !restore_extended_cpus(vm, header)) { return false; }
    return hv_devices_valid(vm) &&
        (1u + vm->rng_enabled + vm->network.enabled + (vm->disk_bytes != 0)) <= vm->device_limit &&
        (!inventory || (vm->mem.used == inventory->data.pages && device_mask(vm) == inventory->data.devices));
}

static enum fs_result
load(uint64_t owner, const char *path, uint64_t *handle, struct uos_hv_inventory *info, const char *bundle)
{
    uint32_t bytes;
    enum fs_result result = vfs_file_size(path, &bytes);
    if (result != FS_OK) { return result; }
    if (bytes < sizeof(struct snapshot) ||
        bytes >
            sizeof(struct snapshot) + snapshot_extra(SNAPSHOT_VERSION) + HV_PAGES * (sizeof(uint64_t) + PAGE_SIZE)) {
        return FS_CORRUPT;
    }
    struct snapshot *header = kvmalloc(bytes);
    if (!header) { return FS_NO_MEMORY; }
    size_t count;
    uint8_t hash[32];
    result = vfs_read(path, 0, header, bytes, &count);
    if (result == FS_OK && count == bytes) {
        hash_snapshot(header, bytes, hash);
        size_t extra = snapshot_extra(header->version);
        if (crypto_equal(header->tag, tag, sizeof(tag)) && header->version >= 1 &&
            header->version <= SNAPSHOT_VERSION && crypto_equal(hash, header->digest, 32) &&
            header->slot_count <= HV_SLOTS && header->dirty <= HV_PAGES &&
            sizeof(*header) + extra + header->dirty * (sizeof(uint64_t) + PAGE_SIZE) == bytes) {
            struct hv_vm *vm = create(owner);
            if (!vm) {
                result = FS_NO_MEMORY;
            } else if (restore_state(vm, header, bundle)) {
                if (info) {
                    *info = (struct uos_hv_inventory){
                        header->version,
                        vm->mem.used,
                        vm->page_limit,
                        vm->cpu_limit,
                        vm->device_limit,
                        device_mask(vm),
                        vm->disk_bytes,
                        {0},
                        {0}};
                    memcpy(info->disk_sha256, header->disk_digest, 32);
                    (void)hv_disk_digest(vm, true, info->base_sha256);
                    destroy(vm);
                } else {
                    *handle = vm->token;
                }
                result = FS_OK;
            } else {
                destroy(vm);
                result = FS_CORRUPT;
            }
        } else {
            result = FS_CORRUPT;
        }
    } else if (result == FS_OK) {
        result = FS_IO;
    }
    (void)kfree(header);
    return result;
}

static bool path_of(const struct uos_hv_call *io, char path[RAMFS_PATH_MAX], bool create_path)
{
    const char *raw = (const char *)io->data.raw;
    if (!hv_data_path(raw) || !terminated(raw, RAMFS_PATH_MAX)) { return false; }
    bool directory;
    enum fs_result r = create_path ? vfs_prepare_write("/", raw, path) : vfs_resolve("/", raw, path, &directory);
    return r == FS_OK && (create_path || !directory) && hv_data_path(path);
}

static enum fs_result load_segment(struct hv_vm *vm, uint64_t owner, const struct uos_hv_call *io)
{
    uint64_t address;
    memcpy(&address, io->data.raw, sizeof(address));
    struct kfile_status status;
    if (vm->started || !io->c || io->c > 2 * 1024 * 1024 || !kfile_regular(owner, io->a) ||
        kfile_stat(owner, io->a, &status) != FS_OK || io->b > status.bytes || io->c > status.bytes - io->b ||
        !hv_guest_range(&vm->mem, address, (size_t)io->c, false)) {
        return FS_BAD_ARGUMENT;
    }
    unsigned char *data = kmalloc(PAGE_SIZE);
    if (!data) { return FS_NO_MEMORY; }
    enum fs_result result = FS_OK;
    for (uint64_t at = 0; at < io->c;) {
        size_t bytes = io->c - at > PAGE_SIZE ? PAGE_SIZE : (size_t)(io->c - at), done;
        result = kfile_pread(owner, io->a, data, bytes, io->b + at, &done);
        if (result != FS_OK || done != bytes || !hv_memory_copy(&vm->mem, address + at, data, bytes, true, true)) {
            if (result == FS_OK) { result = FS_IO; }
            break;
        }
        at += bytes;
    }
    (void)kfree(data);
    return result;
}

static enum fs_result export_boot_base(const struct uos_hv_call *io)
{
    const char *source = (const char *)io->data.raw;
    if (!io->a || io->a >= sizeof(io->data.raw) || !terminated(source, (size_t)io->a) ||
        !terminated(source + io->a, sizeof(io->data.raw) - (size_t)io->a)) {
        return FS_BAD_ARGUMENT;
    }
    char base[RAMFS_PATH_MAX], target[RAMFS_PATH_MAX], existing[RAMFS_PATH_MAX];
    bool directory;
    if (vfs_resolve("/", source, base, &directory) != FS_OK || directory || !vfs_on_boot(base) ||
        !hv_data_path(source + io->a) || vfs_prepare_in("/", "/", source + io->a, target) != FS_OK ||
        !hv_data_path(target) || vfs_resolve("/", target, existing, &directory) != FS_NOT_FOUND) {
        return FS_INVALID_PATH;
    }
    struct fat32_extent extent;
    enum fs_result result = vfs_boot_extent(base, &extent);
    if (result != FS_OK) { return result; }
    uint64_t bytes = (uint64_t)extent.sectors * 512;
    if (!bytes || bytes > 64u * 1024 * 1024 || bytes > vfs_write_limit(target)) { return FS_FILE_TOO_LARGE; }
    unsigned char *image = kvmalloc((size_t)bytes);
    if (!image) { return FS_NO_MEMORY; }
    for (uint32_t i = 0; i < extent.sectors && result == FS_OK;) {
        unsigned count = extent.sectors - i < 8 ? extent.sectors - i : 8;
        result = fat32_extent_read_window(&extent, i, image + (size_t)i * 512, count);
        i += count;
    }
    if (result == FS_OK) { result = vfs_write(target, image, (size_t)bytes); }
    (void)kfree(image);
    return result;
}
static enum fs_result command(uint64_t owner, struct uos_hv_call *io)
{
    if (io->op == HV_MERGE_PROCESSES) {
        io->c = process_merge_anonymous(io->a, io->b);
        return FS_OK;
    }
    if (io->op == HV_CREATE) {
        if (io->a > HV_PAGES || io->b > HV_MAX_VCPUS || io->c > 4) { return FS_BAD_ARGUMENT; }
        struct hv_vm *vm = create(owner);
        if (!vm) { return FS_NO_MEMORY; }
        if (io->a) { vm->page_limit = (unsigned)io->a; }
        if (io->b) { vm->cpu_limit = (unsigned)io->b; }
        if (io->c) { vm->device_limit = (unsigned)io->c; }
        io->handle = vm->token;
        return FS_OK;
    }
    if (io->op == HV_EXPORT_BOOT_BASE) { return export_boot_base(io); }
    if (io->op == HV_GROUP_ROUND) {
        if (io->a < 64 || io->a > 5000) { return FS_BAD_ARGUMENT; }
        unsigned remaining = (unsigned)io->a, weights = 0;
        struct hv_vm *batch[HV_VMS];
        unsigned count = 0;
        for (unsigned i = 0; i < HV_VMS; ++i) {
            struct hv_vm *vm = &guests[i];
            if (!vm->token || vm->owner != owner || !vm->group_weight || vm->running || vm->halted ||
                (!vm->started && !valid_entry(vm, vm->regs[0].pc))) {
                continue;
            }
            batch[count++] = vm;
            weights += vm->group_weight;
        }
        io->b = count;
        io->c = 0;
        for (unsigned i = 0; i < count; ++i) {
            struct hv_vm *vm = batch[i];
            unsigned share = remaining * vm->group_weight / weights;
            remaining -= share;
            weights -= vm->group_weight;
            (void)run(vm, share);
            vm->group_usec += share;
            io->c += share;
            network_forward(vm);
        }
        return FS_OK;
    }
    if (io->op == HV_ROUND) {
        if (!io->a || io->a > 5000) { return FS_BAD_ARGUMENT; }
        io->b = 0;
        struct hv_vm *batch[HV_VMS];
        unsigned count = 0;
        for (unsigned i = 0; i < HV_VMS; ++i) {
            struct hv_vm *vm = &guests[i];
            if (vm->token && vm->owner == owner && !vm->group_weight && !vm->running && !vm->halted &&
                (vm->started || valid_entry(vm, vm->regs[0].pc))) {
                batch[count++] = vm;
            }
        }
        if (!count) { return FS_OK; }
        unsigned worker_mask = 0, wcount = count > 1 ? smp_hv_workers(&worker_mask) : 0;
        if (count > 1 && wcount) {
            uint64_t budget = (timer_frequency() * (unsigned)io->a + 999999) / 1000000;
            uint64_t end = timer_ticks() + budget;
            unsigned parallel = count - 1 < wcount ? count : wcount + 1;
            struct hv_lane_job jobs[HV_VMS] = {0};
            smp_hv_fn lanes[SMP_WORKER_LIMIT] = {0};
            void *contexts[SMP_WORKER_LIMIT] = {0};
            unsigned used_mask = 0, slot = 0;
            for (unsigned i = 0; i < parallel; ++i) {
                struct hv_vm *vm = batch[i];
                unsigned cpu = next_online_cpu(vm);
                vm->running = vm->started = true;
                __atomic_store_n(&vm->stop_workers, false, __ATOMIC_RELEASE);
                hv_devices_poll(vm);
                jobs[i] = (struct hv_lane_job){
                    .vm = vm, .regs = &vm->regs[cpu], .end = end, .cpu = cpu, .worker_only = i > 0};
                if (i > 0) {
                    while (!(worker_mask & (1u << slot))) { ++slot; }
                    used_mask |= 1u << slot;
                    lanes[i - 1] = worker_lane_run;
                    contexts[i - 1] = &jobs[i];
                    ++slot;
                }
            }
            smp_hv_round(lanes, contexts, used_mask, boot_lane_run, &jobs[0]);
            for (unsigned i = 0; i < parallel; ++i) {
                struct hv_vm *vm = batch[i];
                ++vm->smp_rounds;
                ++total_smp_rounds;
                if (i > 0) {
                    ++vm->worker_slices;
                    ++total_worker_slices;
                    (void)finish_worker_job(&jobs[i]);
                } else if (jobs[i].faulted) {
                    vm->halted = true;
                    record(vm, jobs[i].regs, HV_EXIT_FAULT, 0, 0);
                }
                vm->running = false;
                ++io->b;
                network_forward(vm);
            }
            last_worker_mask = used_mask;
            for (unsigned i = parallel; i < count; ++i) {
                if (run(batch[i], (unsigned)io->a)) {
                    ++io->b;
                    network_forward(batch[i]);
                }
            }
            return FS_OK;
        }
        for (unsigned i = 0; i < count; ++i) {
            if (run(batch[i], (unsigned)io->a)) {
                ++io->b;
                network_forward(batch[i]);
            }
        }
        return FS_OK;
    }
    char path[RAMFS_PATH_MAX];
    if (io->op == HV_LOAD) {
        return path_of(io, path, false) ? load(owner, path, &io->handle, NULL, NULL) : FS_INVALID_PATH;
    }
    if (io->op == HV_LOAD_PORTABLE) {
        const char *raw = (const char *)io->data.raw;
        bool directory;
        if (!terminated(raw, RAMFS_PATH_MAX) || !hv_data_path(raw) ||
            vfs_resolve("/", raw, path, &directory) != FS_OK || !directory || !hv_data_path(path)) {
            return FS_INVALID_PATH;
        }
        char state[RAMFS_PATH_MAX];
        size_t n = path_length(path);
        if (n + sizeof("/state.cp") > sizeof(state)) { return FS_INVALID_PATH; }
        memcpy(state, path, n);
        if (!io->a) {
            static const char ready[] = "OURHV-BUNDLE-1";
            char data[sizeof(ready)];
            size_t read;
            memcpy(state + n, "/ready", sizeof("/ready"));
            if (vfs_read(state, 0, data, sizeof(data), &read) != FS_OK || read != sizeof(ready) - 1 ||
                !crypto_equal(data, ready, read)) {
                return FS_CORRUPT;
            }
        }
        memcpy(state + n, "/state.cp", sizeof("/state.cp"));
        struct uos_hv_inventory info;
        return load(owner, state, &io->handle, io->a ? &info : NULL, path);
    }
    if (io->op == HV_CHECKPOINT_INFO) {
        struct uos_hv_inventory info;
        if (!path_of(io, path, false)) { return FS_INVALID_PATH; }
        enum fs_result result = load(owner, path, NULL, &info, NULL);
        if (result == FS_OK) { memcpy(io->data.raw, &info, sizeof(info)); }
        return result;
    }
    struct hv_vm *vm = lookup(owner, io->handle);
    if (!vm) { return FS_BAD_HANDLE; }
    int64_t n;
    switch (io->op) {
        case HV_GROUP_JOIN: {
            if (vm->started || vm->group_weight || !io->a || io->a > HV_GROUP_MAX_WEIGHT) { return FS_BAD_ARGUMENT; }
            unsigned pages = vm->page_limit, cpus = vm->cpu_limit, devices = vm->device_limit;
            for (unsigned i = 0; i < HV_VMS; ++i) {
                if (guests[i].owner != owner || !guests[i].group_weight) { continue; }
                pages += guests[i].page_limit;
                cpus += guests[i].cpu_limit;
                devices += guests[i].device_limit;
            }
            if (pages > HV_PAGES * 2 || cpus > 4 || devices > 6) { return FS_NO_SPACE; }
            vm->group_weight = (unsigned)io->a;
            return FS_OK;
        }
        case HV_GROUP_INFO:
            io->a = vm->group_weight;
            io->b = vm->group_usec;
            io->c = vm->mem.used;
            return FS_OK;
        case HV_RNG_ENABLE:
            if (vm->started || vm->device_limit < 2u + vm->network.enabled + (vm->disk_bytes != 0)) {
                return FS_NO_SPACE;
            }
            vm->rng_enabled = true;
            return FS_OK;
        case HV_DESTROY: destroy(vm); return FS_OK;
        case HV_MAP:
            return io->b <= vm->page_limit - vm->mem.used && io->c <= 15 &&
                    hv_map(&vm->mem, io->a, (unsigned)io->b, (unsigned)io->c)
                ? FS_OK
                : FS_BAD_ARGUMENT;
        case HV_FDT: {
            unsigned char fdt[2048];
            if (vm->started || io->data.raw[0] > 1 || (io->a & 7) || !io->c ||
                io->c > (uint64_t)HV_PAGES * UOS_HV_PAGE || !hv_guest_range(&vm->mem, io->b, (size_t)io->c, false)) {
                return FS_BAD_ARGUMENT;
            }
            size_t bytes = hv_build_fdt(
                fdt, sizeof(fdt), io->b, io->c, vm->disk_bytes != 0 && !io->data.raw[0], vm->cpu_limit,
                device_mask(vm));
            if (!bytes || !hv_memory_copy(&vm->mem, io->a, fdt, bytes, true, false)) { return FS_BAD_ARGUMENT; }
            io->b = bytes;
            return FS_OK;
        }
        case HV_READ:
        case HV_WRITE:
            return io->b <= UOS_HV_TRANSFER &&
                    hv_memory_copy(&vm->mem, io->a, io->data.raw, (size_t)io->b, io->op == HV_WRITE, true)
                ? FS_OK
                : FS_BAD_ARGUMENT;
        case HV_GET_REGS:
            if (io->a >= vm->cpu_limit) { return FS_BAD_ARGUMENT; }
            memcpy(&io->data.regs, &vm->regs[io->a], sizeof(io->data.regs));
            return FS_OK;
        case HV_SET_REGS:
            if (!valid_pstate(io->data.regs.pstate) || (io->data.regs.pc & 3) ||
                (!vm->started && !valid_entry(vm, io->data.regs.pc))) {
                return FS_BAD_ARGUMENT;
            }
            memcpy(&vm->regs[0], &io->data.regs, sizeof(io->data.regs));
            return FS_OK;
        case HV_RUN:
            if (vm->group_weight) { return FS_ACCESS; }
            if (!io->a || io->a > 5000) { return FS_BAD_ARGUMENT; }
            io->b = run(vm, (unsigned)io->a);
            network_forward(vm);
            return io->b ? FS_OK : FS_NOT_READY;
        case HV_EVENT:
            if (!vm->event_count) { return FS_AGAIN; }
            io->data.event = vm->events[vm->event_at];
            io->a = vm->lost;
            vm->event_at = (vm->event_at + 1) % HV_EVENTS;
            --vm->event_count;
            return FS_OK;
        case HV_DISK:
            return !vm->started && terminated((const char *)io->data.raw, RAMFS_PATH_MAX) && io->data.raw[0] == '/' &&
                    hv_attach_disk(vm, (const char *)io->data.raw)
                ? FS_OK
                : FS_INVALID_PATH;
        case HV_DISK_OVERLAY: {
            const char *base = (const char *)io->data.raw;
            if (vm->started || !io->a || io->a >= sizeof(io->data.raw) || !terminated(base, (size_t)io->a) ||
                !terminated(base + io->a, sizeof(io->data.raw) - (size_t)io->a)) {
                return FS_BAD_ARGUMENT;
            }
            const char *overlay = base + io->a;
            if (!hv_data_path(overlay) || vfs_prepare_in("/", "/", overlay, path) != FS_OK || !hv_data_path(path) ||
                hv_same(base, path) || !overlay_available(path)) {
                return FS_INVALID_PATH;
            }
            return hv_attach_overlay(vm, base, path) ? FS_OK : FS_CORRUPT;
        }
        case HV_CONSOLE_IN:
        case HV_CONSOLE_OUT:
            if (!io->b || io->b > UOS_HV_TRANSFER) { return FS_BAD_ARGUMENT; }
            n = io->op == HV_CONSOLE_IN ? hv_console_in(vm, io->data.raw, (unsigned)io->b)
                                        : hv_console_out(vm, io->data.raw, (unsigned)io->b);
            if (n < 0) { return FS_AGAIN; }
            io->b = (uint64_t)n;
            return FS_OK;
        case HV_SAVE: return path_of(io, path, true) ? save(vm, path) : FS_INVALID_PATH;
        case HV_NET_LINK: return network_link(vm, io->a);
        case HV_NET_ENABLE:
        case HV_NET_PUSH:
        case HV_NET_POP: return vm->network_peer ? FS_BUSY : hv_network_call(vm, io);
        case HV_LOAD_SEGMENT: return load_segment(vm, owner, io);
        case HV_MERGE: {
            struct hv_vm *other = lookup(owner, io->a);
            if (!other || other == vm) { return FS_BAD_HANDLE; }
            io->b = hv_merge_memory(&vm->mem, &other->mem, 128);
            return FS_OK;
        }
        default: return FS_BAD_ARGUMENT;
    }
}

enum fs_result ourhv_ioctl(uint64_t owner, unsigned request, void *data, size_t bytes)
{
    if (!available || smp_current_worker()) { return FS_NOT_READY; }
    if (request != UOS_IOCTL_HV || bytes != sizeof(struct uos_hv_call)) { return FS_BAD_ARGUMENT; }
    if (!process_hv_access(owner)) { return FS_ACCESS; }
    return command(owner, data);
}
