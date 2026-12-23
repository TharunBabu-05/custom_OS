#include "pci_ecam.h"
#include "dt_property.h"
#include "dt_resources.h"

enum { PCI_MEMORY = 1u << 1, PCI_MASTER = 1u << 2, BRIDGE_WINDOW = 0x1000000, BUS_WINDOW = 0x100000 };
static uint32_t be32(const unsigned char *p)
{ return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t be64(const unsigned char *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
uint32_t pci_config_read(uintptr_t config, unsigned offset) { return *(volatile uint32_t *)(config + offset); }
static void config_barrier(void)
{
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}
void pci_config_write(uintptr_t config, unsigned offset, uint32_t value)
{
    *(volatile uint32_t *)(config + offset) = value;
    config_barrier();
}
void pci_config_write16(uintptr_t config, unsigned offset, uint16_t value)
{
    *(volatile uint16_t *)(config + offset) = value;
    config_barrier();
}

static bool parse_root(const struct dt_node *node, struct pci_ecam *out)
{
    const unsigned char *p;
    uint32_t bytes;
    if (dt_node_property(node, "reg", &p, &bytes) != DT_FOUND || bytes != 16) { return false; }
    uint64_t base = be64(p), span = be64(p + 8);
    if (!base || base % 0x100000 || !span || span > 0x10000000 || base > UINTPTR_MAX - span) { return false; }
    if (dt_node_property(node, "bus-range", &p, &bytes) != DT_FOUND || bytes != 8) { return false; }
    unsigned first = be32(p), last = be32(p + 4);
    if (first > last || last > 255 || ((uint64_t)(last - first) + 1) * 0x100000 > span) { return false; }
    struct pci_ecam host_info = {.base = base, .first = first, .last = last};
    enum dt_lookup domain = dt_node_property(node, "linux,pci-domain", &p, &bytes);
    if (domain != DT_MISSING) {
        if (domain != DT_FOUND || bytes != 4 || be32(p) > UINT16_MAX) { return false; }
        host_info.segment = (uint16_t)be32(p);
    }
    if (dt_node_property(node, "ranges", &p, &bytes) == DT_FOUND) {
        if (bytes % 28) { return false; }
        while (bytes) {
            uint64_t cpu = be64(p + 12), length = be64(p + 20);
            unsigned space = (be32(p) >> 24) & 3;
            if (be64(p + 4) == cpu && length && length <= UINT64_MAX - cpu) {
                if (space == 2 && !host_info.mmio_bytes && cpu <= UINT32_MAX && length <= 0x100000000ULL - cpu) {
                    host_info.mmio = cpu;
                    host_info.mmio_bytes = length;
                } else if (space == 3 && !host_info.mmio64_bytes) {
                    host_info.mmio64 = cpu;
                    host_info.mmio64_bytes = length;
                }
            }
            p += 28;
            bytes -= 28;
        }
    }
    *out = host_info;
    return true;
}

bool pci_ecam_add_root(struct pci_ecam_roots *roots, const struct pci_ecam *root)
{
    if (!roots || !root || roots->count >= PCI_ECAM_ROOT_LIMIT || !root->base || root->base % 0x100000 ||
        root->first > root->last || root->last > 255 || root->mmio_bytes > UINT64_MAX - root->mmio ||
        root->mmio64_bytes > UINT64_MAX - root->mmio64) {
        return false;
    }
    uint64_t bytes = ((uint64_t)root->last - root->first + 1) << 20;
    if (bytes > UINTPTR_MAX - root->base) { return false; }
    for (size_t i = 0; i < roots->count; ++i) {
        const struct pci_ecam *prior = &roots->root[i];
        uint64_t prior_bytes = ((uint64_t)prior->last - prior->first + 1) << 20;
        if ((root->segment == prior->segment && root->first <= prior->last && prior->first <= root->last) ||
            (root->base < prior->base + prior_bytes && prior->base < root->base + bytes)) {
            return false;
        }
    }
    roots->root[roots->count++] = *root;
    return true;
}

struct discovery {
    uintptr_t dtb;
    struct pci_ecam_roots *roots;
    bool ok, implicit;
};
static void discover(const char *path, const struct dt_node *node, void *context)
{
    struct discovery *search = context;
    const unsigned char *p;
    uint32_t bytes;
    if (!search->ok || dt_node_property(node, "compatible", &p, &bytes) != DT_FOUND) { return; }
    static const char ecam[] = "pci-host-ecam-generic";
    while (bytes) {
        uint32_t length = 0;
        while (length < bytes && p[length]) { ++length; }
        if (length == bytes) { return; }
        unsigned equal = 0;
        while (equal < length && equal < sizeof(ecam) - 1 && p[equal] == (unsigned char)ecam[equal]) { ++equal; }
        if (length == sizeof(ecam) - 1 && equal == length) {
            if (dt_device_state((const void *)search->dtb, 0x200000, path) != DT_ENABLED) { return; }
            bool implicit = dt_node_property(node, "linux,pci-domain", &p, &bytes) == DT_MISSING;
            if (implicit != search->implicit) { return; }
            struct pci_ecam root;
            if (!parse_root(node, &root)) {
                search->ok = false;
                return;
            }
            if (implicit) {
                /* An implicit domain gets the lowest number unused by an explicit root. */
                for (size_t i = 0; i < search->roots->count;) {
                    if (root.segment == search->roots->root[i].segment) {
                        ++root.segment;
                        i = 0;
                    } else {
                        ++i;
                    }
                }
            }
            search->ok = pci_ecam_add_root(search->roots, &root);
            return;
        }
        p += length + 1;
        bytes -= length + 1;
    }
}

bool pci_ecam_roots_dt(uintptr_t dtb, struct pci_ecam_roots *roots)
{
    if (!roots) { return false; }
    *roots = (struct pci_ecam_roots){0};
    struct discovery search = {.dtb = dtb, .roots = roots, .ok = true};
    if (dt_walk((const void *)dtb, 0x200000, discover, &search) && search.ok) {
        search.implicit = true;
        if (dt_walk((const void *)dtb, 0x200000, discover, &search) && search.ok && roots->count) { return true; }
    }
    roots->count = 0;
    return false;
}

unsigned pci_ecam_requester(const struct pci_ecam *host, uintptr_t cfg)
{
    uint64_t max = ((uint64_t)host->last - host->first + 1) << 20;
    if (cfg < host->base || cfg - host->base >= max || (cfg & 4095)) { return UINT16_MAX + 1u; }
    return (unsigned)((cfg - host->base) >> 12) + (host->first << 8);
}

struct walk {
    const struct pci_ecam *host;
    pci_visit visit;
    void *context;
    bool assign;
    unsigned next;
    uint8_t visited[256];
    struct bridge_change {
        uintptr_t cfg;
        uint32_t buses, window;
        uint16_t command;
    } saved[64];
    unsigned changed;
};
static void bridge_window(uintptr_t config, uint64_t *start, uint64_t *end)
{
    uint32_t value = pci_config_read(config, 0x20);
    *start = (uint64_t)(value & 0xfff0) << 16;
    *end = (value & 0xfff00000u) + 0x100000ULL;
}

struct bus_window {
    uint64_t cursor, limit;
};

static bool scan(struct walk *state, unsigned bus, unsigned limit, unsigned depth, struct bus_window *aperture)
{
    if (depth > 8 || bus > limit || state->visited[bus]) { return true; }
    state->visited[bus] = 1;
    uintptr_t base = (uintptr_t)(state->host->base + ((uint64_t)(bus - state->host->first) << 20));
    struct pci_function bridges[32];
    unsigned bridge_count = 0;
    for (unsigned slot = 0; slot < 32; ++slot) {
        uintptr_t dev = base + ((uintptr_t)slot << 15);
        if ((pci_config_read(dev, 0) & 0xffff) == 0xffff) { continue; }
        unsigned functions = pci_config_read(dev, 0x0c) & 0x00800000 ? 8 : 1;
        for (unsigned f = 0; f < functions; ++f) {
            uintptr_t cfg = dev + ((uintptr_t)f << 12);
            uint32_t id = pci_config_read(cfg, 0);
            if ((id & 0xffff) == 0xffff) { continue; }
            struct pci_function fn = {
                .config = cfg,
                .id = (uint16_t)(id >> 16),
                .vendor = (uint16_t)id,
                .requester = (uint16_t)(bus << 8 | slot << 3 | f),
                .class_code = pci_config_read(cfg, 8) >> 8,
                .header = (uint8_t)((pci_config_read(cfg, 0x0c) >> 16) & 0x7f),
                .segment = state->host->segment};
            if (!state->visit(&fn, state->context)) { return false; }
            if (fn.class_code >> 8 != 0x0604 || fn.header != 1) { continue; }
            if (bridge_count == sizeof(bridges) / sizeof(*bridges)) { return false; }
            bridges[bridge_count++] = fn;
            uint32_t buses = pci_config_read(cfg, 0x18);
            unsigned secondary = buses >> 8 & 255, subordinate = buses >> 16 & 255;
            if (secondary <= bus || secondary > subordinate || subordinate > limit) { continue; }
            if (state->next <= subordinate) { state->next = subordinate + 1; }
            uint64_t child_begin, child_end;
            bridge_window(cfg, &child_begin, &child_end);
            if (child_begin < child_end && child_begin < aperture->limit && child_end > aperture->cursor) {
                aperture->cursor = child_end;
            }
        }
    }
    for (unsigned i = 0; i < bridge_count; ++i) {
        uintptr_t cfg = bridges[i].config;
        uint32_t buses = pci_config_read(cfg, 0x18);
        unsigned secondary = buses >> 8 & 255, subordinate = buses >> 16 & 255;
        if (secondary > bus && secondary <= subordinate && subordinate <= limit) {
            uint64_t child_begin, child_end;
            bridge_window(cfg, &child_begin, &child_end);
            struct bus_window child = {child_begin + BUS_WINDOW, child_end};
            if (!scan(state, secondary, subordinate, depth + 1, &child)) { return false; }
            continue;
        }
        if (!state->assign || state->next > limit || (buses & 0x00ffff00) || depth == 8) { continue; }
        unsigned direct = depth ? BUS_WINDOW : BRIDGE_WINDOW;
        uint64_t begin = aperture->cursor;
        if (!begin || begin >= aperture->limit || direct > aperture->limit - begin) { continue; }
        if (state->changed == sizeof(state->saved) / sizeof(*state->saved)) { return false; }
        state->saved[state->changed++] =
            (struct bridge_change){cfg, buses, pci_config_read(cfg, 0x20), (uint16_t)pci_config_read(cfg, 4)};
        struct bus_window root = {begin + BUS_WINDOW, begin + BRIDGE_WINDOW};
        struct bus_window *child = depth ? aperture : &root;
        aperture->cursor += direct;
        secondary = state->next++;
        pci_config_write(cfg, 0x18, (buses & 0xff000000) | bus | (secondary << 8) | (limit << 16));
        bool found = scan(state, secondary, limit, depth + 1, child);
        uint64_t end = depth ? child->cursor : root.limit;
        pci_config_write(cfg, 0x20, ((uint32_t)begin >> 16) | ((uint32_t)(end - 1) & 0xfff00000));
        pci_config_write16(cfg, 4, (uint16_t)(pci_config_read(cfg, 4) | PCI_MEMORY | PCI_MASTER));
        pci_config_write(cfg, 0x18, (buses & 0xff000000) | bus | (secondary << 8) | ((state->next - 1) << 16));
        if (!found) { return false; }
    }
    return true;
}
bool pci_ecam_walk(const struct pci_ecam *host, bool assign, pci_visit visit, void *context)
{
    if (!host || !visit || host->first > host->last || host->last > 255) { return false; }
    struct walk state = {.host = host, .visit = visit, .context = context, .assign = assign, .next = host->first + 1};
    struct bus_window window = {host->mmio ? host->mmio + 0x10000000 : 0, host->mmio + host->mmio_bytes};
    if (scan(&state, host->first, host->last, 0, &window)) { return true; }
    while (state.changed) {
        const struct bridge_change *change = &state.saved[--state.changed];
        pci_config_write16(change->cfg, 4, change->command & ~(PCI_MASTER | PCI_MEMORY));
        pci_config_write(change->cfg, 0x20, change->window);
        pci_config_write(change->cfg, 0x18, change->buses);
        pci_config_write16(change->cfg, 4, change->command);
    }
    return false;
}

struct bridge_window {
    unsigned bus;
    uint64_t first, last;
};
static bool containing_bridge(const struct pci_function *fn, void *context)
{
    if (fn->class_code >> 8 == 0x0604 && fn->header == 1) {
        struct bridge_window *w = context;
        uint32_t buses = pci_config_read(fn->config, 0x18);
        if (w->bus < (buses >> 8 & 255) || w->bus > (buses >> 16 & 255)) { return true; }
        uint64_t start, end;
        bridge_window(fn->config, &start, &end);
        if (start > w->first) { w->first = start; }
        if (end < w->last) { w->last = end; }
    }
    return true;
}
bool pci_ecam_window(const struct pci_ecam *host, uintptr_t cfg, bool wide, uint64_t *base, uint64_t *size)
{
    unsigned requester = pci_ecam_requester(host, cfg);
    if (requester > UINT16_MAX) { return false; }
    if (wide) {
        if (requester >> 8 != host->first || !host->mmio64_bytes) { return false; }
        *base = host->mmio64;
        *size = host->mmio64_bytes;
        return true;
    }
    if (host->mmio_bytes <= 0x100000) { return false; }
    struct bridge_window w = {requester >> 8, host->mmio + 0x100000, host->mmio + host->mmio_bytes};
    if (w.bus == host->first && w.last - w.first > 0xff00000) { w.last = w.first + 0xff00000; }
    (void)pci_ecam_walk(host, false, containing_bridge, &w);
    if (w.first >= w.last) { return false; }
    if (w.bus != host->first && w.last - w.first > BUS_WINDOW) { w.last = w.first + BUS_WINDOW; }
    *base = w.first;
    *size = w.last - w.first;
    return true;
}

unsigned pci_find_capability(uintptr_t config, unsigned id)
{
    if (!(pci_config_read(config, 4) & (1u << 20))) { return 0; }
    unsigned offset = pci_config_read(config, 0x34) & 255;
    uint64_t seen = 0;
    while (offset >= 0x40 && offset < 0x100 && !(offset & 3) && !(seen & (1ULL << (offset / 4)))) {
        uint32_t cap = pci_config_read(config, offset);
        if ((cap & 255) == id) { return offset; }
        seen |= 1ULL << (offset / 4);
        offset = cap >> 8 & 255;
    }
    return 0;
}

static uint16_t config16(uintptr_t config, unsigned offset)
{ return (uint16_t)(pci_config_read(config, offset & ~3u) >> ((offset & 2) * 8)); }

bool pci_msi_prepare(uintptr_t config, struct pci_msi *msi)
{
    if (!msi) { return false; }
    unsigned cap = pci_find_capability(config, 5);
    if (!cap || cap > 0xf4) { return false; }
    uint16_t control = config16(config, cap + 2);
    bool wide = (control & (1u << 7)) != 0;
    unsigned data = cap + (wide ? 12 : 8);
    unsigned mask = (control & (1u << 8)) ? data + 4 : 0;
    if ((control & 1) || data > 0xfc || mask > 0xf8) { return false; }
    *msi = (struct pci_msi){
        .config = config,
        .cap = cap,
        .data_offset = data,
        .mask_offset = mask,
        .low = pci_config_read(config, cap + 4),
        .high = wide ? pci_config_read(config, cap + 8) : 0,
        .mask = mask ? pci_config_read(config, mask) : 0,
        .control = control,
        .data = config16(config, data)};
    return true;
}

bool pci_msi_enable(const struct pci_msi *msi, uint64_t address, uint16_t data)
{
    uintptr_t config = msi->config;
    bool wide = (msi->control & (1u << 7)) != 0;
    if ((address & 3) || (!wide && address > UINT32_MAX)) { return false; }
    if (msi->mask_offset) { pci_config_write(config, msi->mask_offset, msi->mask | 1u); }
    pci_config_write(config, msi->cap + 4, (uint32_t)address);
    if (wide) { pci_config_write(config, msi->cap + 8, (uint32_t)(address >> 32)); }
    pci_config_write16(config, msi->data_offset, data);
    uint16_t control = (msi->control & ~(7u << 4)) | 1u;
    pci_config_write16(config, msi->cap + 2, control);
    if (msi->mask_offset) { pci_config_write(config, msi->mask_offset, msi->mask & ~1u); }
    return config16(config, msi->cap + 2) == control && config16(config, msi->data_offset) == data &&
        pci_config_read(config, msi->cap + 4) == (uint32_t)address &&
        (!wide || pci_config_read(config, msi->cap + 8) == (uint32_t)(address >> 32)) &&
        (!msi->mask_offset || pci_config_read(config, msi->mask_offset) == (msi->mask & ~1u));
}

bool pci_msi_restore(const struct pci_msi *msi)
{
    uintptr_t config = msi->config;
    bool wide = (msi->control & (1u << 7)) != 0;
    pci_config_write16(config, msi->cap + 2, msi->control);
    pci_config_write(config, msi->cap + 4, msi->low);
    if (wide) { pci_config_write(config, msi->cap + 8, msi->high); }
    pci_config_write16(config, msi->data_offset, msi->data);
    if (msi->mask_offset) { pci_config_write(config, msi->mask_offset, msi->mask); }
    return config16(config, msi->cap + 2) == msi->control && config16(config, msi->data_offset) == msi->data &&
        pci_config_read(config, msi->cap + 4) == msi->low &&
        (!wide || pci_config_read(config, msi->cap + 8) == msi->high) &&
        (!msi->mask_offset || pci_config_read(config, msi->mask_offset) == msi->mask);
}

bool pci_probe_bar(uintptr_t config, unsigned bar, struct pci_bar *out)
{
    unsigned type = (pci_config_read(config, 0x0c) >> 16) & 127, slots = type == 0 ? 6 : type == 1 ? 2 : 0;
    if (!out || bar >= slots || (pci_config_read(config, 4) & 7)) { return false; }
    unsigned offset = 0x10 + bar * 4;
    for (unsigned i = 0; i < bar; ++i) {
        if ((pci_config_read(config, 0x10 + i * 4) & 7) == 4 && ++i == bar) { return false; }
    }
    uint32_t low = pci_config_read(config, offset), high = 0;
    bool io = (low & 1) != 0, wide = !io && (low & 6) == 4;
    if ((!io && (low & 6) && !wide) || (wide && bar + 1 == slots)) { return false; }
    if (wide) { high = pci_config_read(config, offset + 4); }
    pci_config_write(config, offset, UINT32_MAX);
    if (wide) { pci_config_write(config, offset + 4, UINT32_MAX); }
    uint32_t mask = io ? ~3u : ~15u;
    uint64_t bits = (uint64_t)(wide ? pci_config_read(config, offset + 4) : UINT32_MAX) << 32;
    uint32_t low_bits = pci_config_read(config, offset) & mask;
    if (wide) { pci_config_write(config, offset + 4, high); }
    pci_config_write(config, offset, low);
    uint64_t size = 0 - (bits | low_bits);
    if ((!wide && !low_bits) || !size || (size & (size - 1))) { return false; }
    *out = (struct pci_bar){
        .address = (uint64_t)high << 32 | (low & mask),
        .size = size,
        .low = low,
        .high = high,
        .wide = wide,
        .io = io,
        .prefetch = !io && (low & 8)};
    return true;
}
