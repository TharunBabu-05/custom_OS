/* QEMU ECAM/SMMUv3 NVMe host adapter built on the shared nvme_core engine. */
#include "qemu_peripherals.h"
#include "qemu_pci.h"
#include "device_binding.h"
#include "dma_mapping.h"
#include "nvme.h"
#include "block_queue.h"
#include "vfs.h"
#include "storage_cut.h"
#include "console.h"
#include "cpu.h"
#include "crypto.h"
#include "heap.h"
#include "memory.h"
#include "mmu.h"
#include "ourfs_v7.h"
#include "resources.h"
#include "smmuv3.h"
#include "smp.h"
#include "xhci_test.h"
#include <string.h>

struct nvme_slot {
    struct nvme_controller core;
    struct block_queue request_queue;
    struct qemu_pci pci;
    struct smmu_domain domain;
    struct pci_msix msix;
    struct device_binding binding;
    struct dma_mapping dma;
    uintptr_t config;
    const char *irq_cpu;
    uint64_t physical;
    unsigned ticket;
    uint32_t namespace_id;
    uint64_t completion_irqs;
    bool poll_only;
};
static struct nvme_slot controller[2];
enum removable_transport { REMOVABLE_NONE, REMOVABLE_NVME, REMOVABLE_USB };
static enum removable_transport removable;

static bool removable_detach(void)
{
    bool ok = removable == REMOVABLE_USB ? qemu_usb_storage_detach()
        : removable == REMOVABLE_NVME    ? qemu_nvme_detach(0)
                                         : true;
    if (ok) { removable = REMOVABLE_NONE; }
    return ok;
}

static enum block_result usb_media_check(void *context)
{
    (void)context;
    return xhci_storage_disconnected() ? BLOCK_NOT_READY : BLOCK_OK;
}

static uint32_t read_reg(void *context, unsigned offset)
{
    uint32_t v = *(volatile uint32_t *)((uintptr_t)context + offset);
    __asm__ volatile("dmb sy" ::: "memory");
    return v;
}

static void write_reg(void *context, unsigned offset, uint32_t value)
{
    __asm__ volatile("dsb sy" ::: "memory");
    *(volatile uint32_t *)((uintptr_t)context + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint64_t nv_ticks(void *context)
{
    (void)context;
    return timer_ticks();
}

static bool acquire_pci(void *context)
{
    struct nvme_slot *nv = context;
    return qemu_pci_open(&nv->pci, "qemu-nvme", nv->config, 0, NVME_BAR_APERTURE);
}

static bool release_pci(void *context, enum device_remove mode)
{
    struct nvme_slot *nv = context;
    return mode == DEVICE_SURPRISE ? qemu_pci_forget(&nv->pci) : qemu_pci_close(&nv->pci);
}

static void dma_barrier(void *context)
{
    (void)context;
    __asm__ volatile("dsb sy" ::: "memory");
}

static bool acquire_dma(void *context)
{
    struct nvme_slot *nv = context;
    const size_t bytes = NVME_DMA_PAGES * PAGE_SIZE;
    if (!page_pool_alloc(PAGE_POOL_DMA, NVME_DMA_PAGES, (struct memory_range){0, PMM_ADDRESS_LIMIT}, &nv->physical)) {
        return false;
    }
    const struct resource_range range = {RESOURCE_DMA_MEMORY, 0, nv->physical, bytes};
    nv->ticket = resource_acquire("qemu-nvme-dma", &range, 1);
    if (!nv->ticket || !mmu_dma_buffer(nv->physical, bytes)) { return false; }
    const struct dma_buffer buffer = {(void *)(uintptr_t)nv->physical, nv->physical, bytes};
    const struct dma_policy policy = {
        .window = {0, 0, PMM_ADDRESS_LIMIT},
        .address_mask = UINT64_MAX,
        .alignment = PAGE_SIZE,
        .barrier = dma_barrier,
        .coherent = true};
    return dma_map_sg(&nv->dma, &policy, &buffer, 1, NULL, DMA_BIDIRECTIONAL);
}

static bool release_dma(void *context, enum device_remove mode)
{
    (void)mode;
    struct nvme_slot *nv = context;
    if (nv->dma.count && !dma_unmap_sg(&nv->dma, true, 0)) { return false; }
    if (nv->ticket && !resource_release(nv->ticket)) { return false; }
    nv->ticket = 0;
    if (nv->physical && !page_free_run(nv->physical, NVME_DMA_PAGES)) { return false; }
    nv->physical = 0;
    return true;
}

static bool acquire_domain(void *context)
{
    struct nvme_slot *nv = context;
    const struct smmu_region regions[] = {
        {nv->physical, 2 * PAGE_SIZE}, {nv->physical + 2 * PAGE_SIZE, (NVME_DMA_PAGES - 2) * PAGE_SIZE}};
    return smmu_bind_regions(&nv->domain, qemu_pci_requester(nv->config), regions, 2);
}

static bool release_domain(void *context, enum device_remove mode)
{
    (void)mode;
    struct nvme_slot *nv = context;
    return smmu_unbind(&nv->domain);
}

static bool signal_ack(void *context)
{
    struct nvme_slot *nv = context;
    if (!nv->irq_cpu) { ++nv->completion_irqs; }
    return true;
}

static bool acquire_irq(void *context)
{
    struct nvme_slot *nv = context;
    nv->completion_irqs = 0;
    if (nv->poll_only) { return true; }
    if (!smmu_enabled() && irq_timer_running() &&
        qemu_pci_msix_open(&nv->msix, &nv->pci, 0, nv->irq_cpu, signal_ack, nv)) {
        return true;
    }
    /* Explicit worker diagnostics require their requested route. An ordinary
     * mount can poll if the controller or interrupt route is unavailable. */
    return !nv->irq_cpu && !nv->msix.route.ticket && !nv->msix.boot_route.ticket;
}

static bool release_irq(void *context, enum device_remove mode)
{
    struct nvme_slot *nv = context;
    return mode == DEVICE_SURPRISE ? qemu_pci_msix_forget(&nv->msix) : qemu_pci_msix_close(&nv->msix, true);
}

static void wait_completion(volatile uint32_t *status, unsigned phase, uint64_t deadline)
{
    uint64_t flags;
    __asm__ volatile("mrs %0, daif" : "=r"(flags));
    if (flags & 0x80) { return; }
    flags = irq_save();
    if (((*status >> 16) & 1u) != phase) { irq_idle_wait(flags, deadline, true); }
    irq_restore(flags);
}

static bool acquire_controller(void *context)
{
    struct nvme_slot *nv = context;
    const struct nvme_io_ops ops = {
        .context = (void *)nv->pci.mmio,
        .read32 = read_reg,
        .write32 = write_reg,
        .ticks = nv_ticks,
        .hz = timer_frequency(),
        .dma_base = nv->dma.segment[0].bus,
        .phys_base = (void *)(uintptr_t)nv->physical,
        .msix_irq = nv->msix.irq != 0,
        .wait_completion = nv->msix.boot_route.bound ? wait_completion : NULL};
    if (nvme_core_init_namespace(&nv->core, &ops, nv->namespace_id)) { return true; }
    console_write("NVMe controller enable or Identify failed, CSTS=");
    console_hex(read_reg((void *)nv->pci.mmio, 0x1c));
    console_write("\n");
    return false;
}

static bool release_controller(void *context, enum device_remove mode)
{
    struct nvme_slot *nv = context;
    if (mode == DEVICE_ORDERLY && !nvme_core_shutdown(&nv->core)) { return false; }
    nv->core = (struct nvme_controller){0};
    return true;
}

static const struct device_step steps[] = {
    {acquire_pci, release_pci},
    {acquire_dma, release_dma},
    {acquire_domain, release_domain},
    {acquire_irq, release_irq},
    {acquire_controller, release_controller}};

static bool shutdown(struct nvme_slot *nv)
{
    enum device_remove mode = qemu_pci_removed(&nv->pci) ? DEVICE_SURPRISE : DEVICE_ORDERLY;
    return device_detach(&nv->binding, mode);
}

static bool start_namespace(struct nvme_slot *nv, uintptr_t dtb, unsigned index, const char *irq_cpu, uint32_t ns)
{
    uintptr_t config;
    if (!mmu_enabled() || !timer_frequency() || nv->binding.state != DEVICE_DETACHED ||
        !qemu_pci_find_nth(dtb, 0x010802u, index, &config)) {
        console_write("NVMe ECAM or BAR unavailable.\n");
        return false;
    }
    nv->config = config;
    nv->irq_cpu = irq_cpu;
    nv->namespace_id = ns;
    return device_attach(&nv->binding, steps, sizeof(steps) / sizeof(*steps), nv);
}

static bool start(struct nvme_slot *nv, uintptr_t dtb, unsigned index, const char *irq_cpu)
{ return start_namespace(nv, dtb, index, irq_cpu, 0); }

enum { BENCH_PAGE = 4096, BENCH_PAGES = 1024, BENCH_RANDOM = 64, BENCH_FIRST = 2048, BENCH_MIB = 32 };
static const char bench_path[] = "/queue-bench";

static bool benchmark_spare(const struct block_device *device, struct ourfs_v7_volume *volume)
{
    static const char signature[] = "OUROS-NVME-BENCH-V1";
    unsigned char mbr[512];
    size_t length;
    bool committed, directory;
    uint64_t bytes;
    return device->sectors == BENCH_FIRST + BENCH_MIB * 2048 && block_read(device, 0, mbr) == BLOCK_OK &&
        crypto_equal(mbr, signature, sizeof(signature)) && ourfs_v7_volume_open(volume, device, BENCH_FIRST) == FS_OK &&
        volume->blocks == BENCH_MIB * 256 && (volume->features & OURFS_V7_PATH_COW) &&
        ourfs_v7_check(&volume->journal, &committed) == FS_OK && !committed &&
        ourfs_v7_read(volume, "/bench-fixture", 0, mbr, sizeof(mbr), &length) == FS_OK && length == sizeof(signature) &&
        crypto_equal(mbr, signature, length) && ourfs_v7_stat(volume, bench_path, &directory, &bytes) == FS_NOT_FOUND;
}

static bool benchmark_phase(
    const struct ourfs_v7_volume *volume, struct ourfs_v7_mutation *work, unsigned inode, unsigned char *page,
    bool random, bool write)
{
    unsigned pages = random ? BENCH_RANDOM : BENCH_PAGES;
    for (unsigned i = 0; i < pages; ++i) {
        unsigned index = random ? (i * 73 + 19) % BENCH_PAGES : i;
        unsigned char value = (unsigned char)(random ? 255 - i : index % 251);
        unsigned offset = index * BENCH_PAGE;
        if (write) {
            memset(page, value, BENCH_PAGE);
            if (ourfs_v7_patch_inode(volume, work, inode, BENCH_PAGES * BENCH_PAGE, offset, page, BENCH_PAGE) !=
                FS_OK) {
                return false;
            }
        } else {
            size_t count;
            if (ourfs_v7_read_inode(volume, inode, offset, page, BENCH_PAGE, &count) != FS_OK || count != BENCH_PAGE) {
                return false;
            }
            for (unsigned j = 0; j < BENCH_PAGE; ++j) {
                if (page[j] != value) { return false; }
            }
        }
    }
    return !write || block_flush(volume->device) == BLOCK_OK;
}

static void nvme_benchmark(uintptr_t dtb, bool direct)
{
    struct nvme_slot *nv = &controller[0];
    if (nv->binding.state != DEVICE_DETACHED) {
        console_write("NVMe benchmark needs a detached spare.\n");
        return;
    }
    nv->poll_only = direct;
    bool attached = start(nv, dtb, 0, NULL);
    nv->poll_only = false;
    if (!attached) {
        console_write("NVMe benchmark attachment failed.\n");
        return;
    }
    struct block_device disk;
    nvme_core_block_device(&nv->core, "nvme", true, &disk);
    if (!direct) { block_queue_attach(&nv->request_queue, &disk); }
    struct ourfs_v7_volume volume;
    unsigned inode;
    bool ok = benchmark_spare(&disk, &volume);
    struct ourfs_v7_mutation *work = ok ? kmalloc(sizeof(*work)) : NULL;
    unsigned char *page = work ? kmalloc(BENCH_PAGE) : NULL;
    ok = page && ourfs_v7_replace(&volume, work, bench_path, 0, 0, NULL, 0, false) == FS_OK &&
        ourfs_v7_file_id(&volume, bench_path, &inode) == FS_OK;
    uint64_t times[4], hz = timer_frequency();
    for (unsigned i = 0; ok && i < 4; ++i) {
        uint64_t start = timer_ticks();
        ok = benchmark_phase(&volume, work, inode, page, i >= 2, !(i & 1));
        times[i] = (timer_ticks() - start) * 1000000 / hz;
    }
    if (page) { (void)kfree(page); }
    if (work) { (void)kfree(work); }
    uint64_t interrupts = nv->completion_irqs;
    if (!shutdown(nv) || !ok) {
        console_write("NVMe benchmark failed or spare fixture refused.\n");
        return;
    }
    static const char *const fields[] = {" seq_write_us=", " seq_read_us=", " random_write_us=", " random_read_us="};
    console_write(direct ? "NVMe v7 bench direct" : "NVMe v7 bench queued");
    for (unsigned i = 0; i < 4; ++i) {
        console_write(fields[i]);
        console_u64(times[i]);
    }
    console_write(" irq_completions=");
    console_u64(interrupts);
    console_write("\n");
}

bool qemu_nvme_fault(unsigned index)
{
    if (index >= 2u || !controller[index].core.ready) { return false; }
    controller[index].core.fail_next_read = true;
    return true;
}

bool qemu_nvme_attach(uintptr_t dtb, unsigned index, struct block_device *device)
{
    if (index >= 2u || !device || !start(&controller[index], dtb, index, NULL)) { return false; }
    nvme_core_block_device(&controller[index].core, "nvme", true, device);
    block_queue_attach(&controller[index].request_queue, device);
    return true;
}

bool qemu_nvme_detach(unsigned index) { return index < 2u && shutdown(&controller[index]); }

static bool write_fixture(struct nvme_controller *nv)
{
    unsigned char original[512], test[512], observed[512], neighbor[512];
    static const char marker[] = "OUROS NVME SCRATCH";
    if (nv->sectors < 2 || nvme_core_io(nv, 0, original, false) != BLOCK_OK ||
        !crypto_equal(original, marker, sizeof(marker) - 1)) {
        return false;
    }
    uint64_t last = nv->sectors - 1;
    if (nvme_core_io(nv, last, original, false) != BLOCK_OK ||
        nvme_core_io(nv, last - 1, neighbor, false) != BLOCK_OK) {
        return false;
    }
    for (unsigned i = 0; i < sizeof(test); ++i) { test[i] = (unsigned char)(i * 53 + 17); }
    bool good = nvme_core_io(nv, last, test, true) == BLOCK_OK && nvme_core_flush(nv) == BLOCK_OK &&
        nvme_core_io(nv, last, observed, false) == BLOCK_OK && crypto_equal(test, observed, sizeof(test)) &&
        nvme_core_io(nv, last - 1, observed, false) == BLOCK_OK && crypto_equal(neighbor, observed, sizeof(neighbor));
    bool restored = nvme_core_io(nv, last, original, true) == BLOCK_OK && nvme_core_flush(nv) == BLOCK_OK &&
        nvme_core_io(nv, last, observed, false) == BLOCK_OK && crypto_equal(original, observed, sizeof(original));
    return good && restored;
}

bool qemu_nvme_command(const char *line, uintptr_t dtb)
{
    bool direct = qemu_command_is(line, "nvmebench direct");
    if (direct || qemu_command_is(line, "nvmebench")) {
        nvme_benchmark(dtb, direct);
        return true;
    }
    if (qemu_command_is(line, "nvmetest smmu-pair")) {
        struct nvme_slot *first = &controller[0], *second = &controller[1];
        if (!smmu_enabled() || first->binding.state != DEVICE_DETACHED || second->binding.state != DEVICE_DETACHED) {
            console_write("SMMUv3 pair requires translation and two idle controllers.\n");
            return true;
        }
        unsigned char original[512], observed[512];
        bool good = start(first, dtb, 0, NULL) && start(second, dtb, 1, NULL) &&
            first->domain.sid != second->domain.sid && nvme_core_io(&second->core, 0, original, false) == BLOCK_OK &&
            shutdown(first) && nvme_core_io(&second->core, 0, observed, false) == BLOCK_OK &&
            crypto_equal(original, observed, sizeof(original)) && start(first, dtb, 0, NULL) &&
            nvme_core_io(&second->core, 0, observed, false) == BLOCK_OK &&
            crypto_equal(original, observed, sizeof(original));
        bool released_first = shutdown(first), released_second = shutdown(second);
        console_write(
            good && released_first && released_second ? "PASS: NVMe peer DMA survived requester revoke and reattach.\n"
                                                      : "FAIL: SMMUv3 requester pair.\n");
        return true;
    }
    if (qemu_command_is(line, "nvmeroundtrip")) {
        struct block_device spare;
        if (!qemu_nvme_attach(dtb, 0, &spare)) {
            console_write("NVMe initialization failed.\n");
            return true;
        }
        bool ok = storage_spare_roundtrip(&spare, "nvme") && nvme_core_recover(&controller[0].core);
        bool closed = qemu_nvme_detach(0);
        console_write(ok && closed ? "PASS: NVMe spare recovery and detach.\n" : "FAIL: NVMe spare recovery.\n");
        return true;
    }
    if (qemu_command_is(line, "removable info")) {
        if (removable == REMOVABLE_USB) {
            console_write("Secondary USB");
            console_write(vfs_removable_mounted() ? " mount=/removable\n" : " unmounted\n");
            return true;
        }
        console_write("Secondary NVMe ");
        if (controller[0].core.ready) {
            console_write("serial=");
            console_write(controller[0].core.serial);
            console_write(" sectors=");
            console_u64(controller[0].core.sectors);
            console_write(vfs_removable_mounted() ? " mount=/removable\n" : " unmounted\n");
            const struct block_queue_stats *stats = &controller[0].request_queue.stats;
            console_write("NVMe block queue submitted=");
            console_u64(stats->submitted);
            console_write(" completed=");
            console_u64(stats->completed);
            console_write(" flushes=");
            console_u64(stats->flushes);
            console_write(" irq_completions=");
            console_u64(controller[0].completion_irqs);
            console_write("\n");
        } else {
            console_write("not attached\n");
        }
        return true;
    }
    if (qemu_command_is(line, "removable lost")) {
        bool missing = removable == REMOVABLE_USB ? xhci_storage_disconnected()
                                                  : removable == REMOVABLE_NVME && qemu_pci_removed(&controller[0].pci);
        if (!missing) {
            console_write("Removal not confirmed. Use removable eject.\n");
            return true;
        }
        enum fs_result result = vfs_on_removable(filesystem_cwd()) ? FS_BUSY : vfs_removable_lost();
        if (result == FS_OK || result == FS_NOT_FOUND) {
            console_write(removable_detach() ? "Missing media detached.\n" : "Controller detach unverified.\n");
        } else {
            console_write(ramfs_error(result));
            console_write("\n");
        }
        return true;
    }
    const char namespace_prefix[] = "removable mount ns ";
    bool explicit_ns = true;
    for (unsigned i = 0; namespace_prefix[i]; ++i) {
        if (line[i] != namespace_prefix[i]) {
            explicit_ns = false;
            break;
        }
    }
    bool usb = qemu_command_is(line, "removable mount usb") || qemu_command_is(line, "removable mount usb rw");
    if (usb || explicit_ns || qemu_command_is(line, "removable mount") || qemu_command_is(line, "removable mount rw")) {
        struct block_device device;
        if (vfs_removable_mounted() || removable != REMOVABLE_NONE) {
            console_write("Secondary volume already mounted or awaiting detach.\n");
            return true;
        }
        uint32_t ns = 0;
        if (explicit_ns) {
            const char *arg = line + sizeof(namespace_prefix) - 1;
            while (*arg >= '0' && *arg <= '9' && ns <= (UINT32_MAX - 9) / 10) {
                ns = ns * 10 + (unsigned)(*arg++ - '0');
            }
            if (!ns || *arg) {
                console_write("Usage: removable mount ns NAMESPACE_ID\n");
                return true;
            }
        }
        if (usb) {
            if (!usb_storage_attach(&device)) {
                console_write("Secondary USB unavailable.\n");
                return true;
            }
            device.check_media = usb_media_check;
            removable = REMOVABLE_USB;
        } else if (!start_namespace(&controller[0], dtb, 0, NULL, ns)) {
            console_write("Secondary NVMe unavailable.\n");
            return true;
        } else {
            nvme_core_block_device(&controller[0].core, "nvme", true, &device);
            block_queue_attach(&controller[0].request_queue, &device);
            removable = REMOVABLE_NVME;
        }
        bool writable = qemu_command_is(line, "removable mount rw") || qemu_command_is(line, "removable mount usb rw");
        enum fs_result result = vfs_removable_mount(&device, writable);
        if (result != FS_OK) { (void)removable_detach(); }
        console_write(result == FS_OK ? "Secondary FAT32 mounted at /removable.\n" : ramfs_error(result));
        if (result != FS_OK) { console_write("\n"); }
        return true;
    }
    if (qemu_command_is(line, "removable eject")) {
        enum fs_result result = vfs_on_removable(filesystem_cwd()) ? FS_BUSY : vfs_removable_unmount();
        if (result == FS_OK || (result == FS_NOT_FOUND && removable != REMOVABLE_NONE)) {
            console_write(
                removable_detach() ? "Secondary volume flushed and detached.\n"
                                   : "Controller detach failed; keep media connected.\n");
        } else {
            console_write(
                result == FS_BUSY ? "Secondary volume busy: close files and leave mounted directory.\n"
                                  : ramfs_error(result));
            console_write("\n");
        }
        return true;
    }
    enum storage_cut_case cut = STORAGE_CUT_COMMITTED;
    if (qemu_command_is(line, "nvmecut recover")) {
        cut = STORAGE_CUT_RECOVER_NEW;
    } else if (qemu_command_is(line, "nvmecut recover-old")) {
        cut = STORAGE_CUT_RECOVER_OLD;
    } else if (qemu_command_is(line, "nvmecut before")) {
        cut = STORAGE_CUT_BEFORE;
    } else if (qemu_command_is(line, "nvmecut replay-cut")) {
        cut = STORAGE_CUT_REPLAY;
    }
    if (cut != STORAGE_CUT_COMMITTED || qemu_command_is(line, "nvmecut")) {
        struct block_device spare;
        if (!qemu_nvme_attach(dtb, 0, &spare)) {
            console_write("NVMe initialization failed.\n");
            return true;
        }
        (void)storage_cut_run(&spare, "nvme", cut);
        if (!qemu_nvme_detach(0)) { console_write("FAIL: NVMe cut test detach unverified.\n"); }
        return true;
    }
    bool write = qemu_command_is(line, "nvmetest write"), isolation = qemu_command_is(line, "nvmetest smmu");
    bool msix = true;
    const char prefix[] = "nvmetest msix ";
    for (unsigned i = 0; prefix[i]; ++i) {
        if (line[i] != prefix[i]) {
            msix = false;
            break;
        }
    }
    if (!write && !isolation && !msix && !qemu_command_is(line, "nvmetest")) { return false; }
    if (isolation && !smmu_enabled()) {
        console_write("Run smmu on first.\n");
        return true;
    }
    struct nvme_slot *nv = &controller[0];
    if (!start(nv, dtb, 0, msix ? line + sizeof(prefix) - 1 : NULL)) {
        console_write("NVMe initialization failed.\n");
        return true;
    }
    console_write("NVMe namespace=");
    console_u64(nv->core.namespace_id);
    console_write(" sectors=");
    console_u64(nv->core.sectors);
    console_write("\n");
    unsigned char first[512], again[512];
    bool good = nvme_core_io(&nv->core, 0, first, false) == BLOCK_OK;
    for (unsigned i = 0; good && i < 2u * NVME_QUEUE_DEPTH; ++i) {
        good = nvme_core_io(&nv->core, 0, again, false) == BLOCK_OK && crypto_equal(first, again, sizeof(first));
    }
    good = good && nvme_core_io(&nv->core, nv->core.sectors, again, false) == BLOCK_RANGE &&
        (!write || write_fixture(&nv->core));
    if (msix) {
        uint64_t start_ticks = timer_ticks();
        struct smp_spi_result result;
        do {
            result = smp_spi_read(nv->msix.route.worker);
        } while (!result.received && timer_ticks() - start_ticks < timer_frequency() / 4);
        good = good && result.received && !result.errors;
        console_write("MSI-X SPI=");
        console_u64(nv->msix.irq);
        console_write(" delivered=");
        console_u64(result.received);
        console_write(" cpu=");
        console_u64(nv->msix.route.worker + 1);
        console_write("\n");
    }
    if (isolation) {
        uint64_t guard = 0;
        good = good && page_pool_alloc(PAGE_POOL_DMA, 1, (struct memory_range){0, PMM_ADDRESS_LIMIT}, &guard);
        if (guard) {
            unsigned char *bytes = (void *)(uintptr_t)guard;
            memset(bytes, 0x5a, PAGE_SIZE);
            unsigned sid = nv->domain.sid;
            enum block_result r = nvme_core_submit(&nv->core, 1, 2, nv->core.namespace_id, guard, 0, 0, 0);
            bool fault = smmu_write_fault(sid, guard);
            console_write("NVMe DMA denied event=");
            console_u64(fault);
            console_write(" completion=");
            console_u64(r);
            console_write("\n");
            good = fault && good;
            for (unsigned i = 0; i < PAGE_SIZE; ++i) {
                if (bytes[i] != 0x5a) {
                    good = false;
                    break;
                }
            }
        }
        bool stopped = shutdown(nv);
        if (guard && stopped) { stopped = page_free(guard); }
        console_write(
            good && stopped ? "PASS: mapped NVMe DMA worked; SMMUv3 blocked an unmapped DMA write.\n"
                            : "FAIL: SMMUv3 DMA test or cleanup.\n");
        return true;
    }
    bool restored = shutdown(nv);
    console_write(
        good && restored ? (write      ? "PASS: NVMe write, flush, readback, restore and queue wrap.\n"
                                : msix ? "PASS: NVMe MSI-X routed and restored.\n"
                                       : "PASS: NVMe namespace reads, bounds and queue wrap.\n")
                         : "NVMe test failed or scratch marker missing.\n");
    return true;
}
