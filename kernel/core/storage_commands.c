#include "mmu.h"
#include "virtio_mmio.h"
#include "partition.h"
#include "platform_boot.h"
#include "block.h"
#include "block_queue.h"
#include "xhci_test.h"
#include "sdhci.h"
#include "vfs.h"
#include "ourfs_v7.h"
#include "console.h"
#include "dt_property.h"
#include "wifi.h"
#include "wifi_files.h"
#include "dhcp.h"
#include "netprobe.h"
#include "sha256.h"
#include "network_worker.h"
#include "rp1_probe.h"
#include "cpu.h"
#include "memory.h"
#include "namespace.h"
#include "storage_crypt.h"
#include "attest.h"
#include "keyring.h"
#include "crypto.h"
#include "user_abi.h"
#include "installer.h"
#include "package.h"
#include "ouros-build.h"
#include "app_args.h"
#include "firewall.h"
static struct block_device disk;
static struct block_device rescue_disk;
static bool rescue_mode, trial_reconcile_failed;
static struct ourfs_v7_scrub scrub;
static struct storage_crypt encrypted;
static bool attached;
static unsigned mounted_boot_partition;
static unsigned trial_partition, trial_generation;
static bool simulated_slot;
static uintptr_t firmware_dtb;
static const char *board_name;
static char wifi_path[256], wifi_compatible[64];
static unsigned char wifi_mac[6];
static bool have_wifi_mac;
static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static bool begins(const char *a, const char *b)
{
    while (*b) {
        if (*a++ != *b++) { return false; }
    }
    return true;
}
static bool radio_command(const char *line)
{
    if (!same(line, "radio") && !begins(line, "radio ")) { return false; }
#ifdef OUROS_PI5
    const struct wifi_radio *radio = &pi5_wifi_radio;
#else
    const struct wifi_radio *radio = NULL;
#endif
    if (!radio) {
        console_write("No Wi-Fi backend on this platform.\n");
        return true;
    }
    if (same(line, "radio status")) {
        console_write("Wi-Fi backend=");
        console_write(radio->name);
        console_write("\n");
        radio->status();
    } else if (same(line, "radio scan")) {
        if (network_worker_active_on(NETWORK_WORKER_DEFAULT)) {
            console_write("Stop the Wi-Fi session before scanning.\n");
        } else {
            radio->scan();
        }
    } else if (begins(line, "radio join ")) {
        radio->session(line + 11);
    } else if (same(line, "radio disconnect")) {
        bool active = network_worker_active_on(NETWORK_WORKER_DEFAULT);
        bool stopped = active && network_worker_stop_on(NETWORK_WORKER_DEFAULT);
        console_write(
            !active       ? "No background Wi-Fi session.\n"
                : stopped ? "Wi-Fi worker stopped.\n"
                          : "Wi-Fi worker still running.\n");
    } else {
        console_write("Usage: radio scan | join [-r|-R] SSID | status | disconnect\n");
    }
    return true;
}
void storage_set_rescue(void) { rescue_mode = true; }
static const char digits[] = "0123456789abcdef";
static void print_digest(const unsigned char digest[32])
{
    for (unsigned i = 0; i < 32; ++i) {
        console_putc(digits[digest[i] >> 4]);
        console_putc(digits[digest[i] & 15]);
    }
}
struct export_stream {
    struct sha256 hash;
    unsigned offset;
};
static bool export_hex(const void *data, size_t bytes, void *context)
{
    struct export_stream *s = context;
    const unsigned char *p = data;
    if (!s->offset) { console_write("-----BEGIN OUROS DATA BACKUP V1-----\n"); }
    sha256_update(&s->hash, data, bytes);
    for (unsigned i = 0; i < bytes; i += 32) {
        console_putc('D');
        for (int shift = 28; shift >= 0; shift -= 4) { console_putc(digits[(s->offset >> shift) & 15]); }
        console_putc(':');
        for (unsigned j = 0; j < 32; ++j) {
            console_putc(digits[p[i + j] >> 4]);
            console_putc(digits[p[i + j] & 15]);
        }
        s->offset += 32;
        console_putc('\n');
    }
    return true;
}
void storage_setup(const char *board, uintptr_t dtb)
{
    board_name = board;
    firmware_dtb = dtb;
    const unsigned char *p;
    uint32_t n;
    if (!dtb || !dt_property((const void *)dtb, 0x200000, "/aliases", "wifi0", &p, &n) || n < 2 ||
        n > sizeof(wifi_path) || p[n - 1]) {
        return;
    }
    for (uint32_t i = 0; i < n; ++i) { wifi_path[i] = (char)p[i]; }
    if (dt_property((const void *)dtb, 0x200000, wifi_path, "compatible", &p, &n)) {
        uint32_t i = 0;
        while (i < n && i + 1 < sizeof(wifi_compatible) && p[i]) {
            wifi_compatible[i] = (char)p[i];
            ++i;
        }
        wifi_compatible[i] = '\0';
    }
    if (dt_property((const void *)dtb, 0x200000, wifi_path, "local-mac-address", &p, &n) && n == 6) {
        for (unsigned i = 0; i < 6; ++i) { wifi_mac[i] = p[i]; }
        have_wifi_mac = true;
    }
}
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
static bool boot_slot_requested(uintptr_t dtb, const char *value)
{
    const unsigned char *args;
    uint32_t length = 0;
    if (!dtb || !dt_property((const void *)dtb, 0x200000, "/chosen", "bootargs", &args, &length) || !length ||
        args[length - 1] != 0) {
        return false;
    }
    static const char key[] = "ouros.bootslot=";
    bool selected = false;
    for (uint32_t pos = 0; pos < length - 1;) {
        if (args[pos] == ' ' || args[pos] == '\t') {
            ++pos;
            continue;
        }
        uint32_t first = pos;
        while (pos < length - 1 && args[pos] != ' ' && args[pos] != '\t') {
            if (!args[pos]) { return false; }
            ++pos;
        }
        uint32_t n = pos - first, p = 0;
        while (p < n && key[p] && args[first + p] == (unsigned char)key[p]) { ++p; }
        if (key[p]) { continue; }
        uint32_t m = 0;
        while (p + m < n && value[m] && args[first + p + m] == (unsigned char)value[m]) { ++m; }
        if (selected || value[m] || p + m != n) { return false; }
        selected = true;
    }
    return selected;
}
#endif

static uint32_t firmware_boot_value(const char *name)
{
    const unsigned char *cell;
    uint32_t bytes;
    return firmware_dtb &&
            dt_property((const void *)firmware_dtb, 0x200000, "/chosen/bootloader", name, &cell, &bytes) && bytes == 4
        ? dt_cell(cell)
        : UINT32_MAX;
}
bool storage_boot_device(struct block_device *out)
{
    if (!attached || !out) { return false; }
    *out = disk;
    return true;
}
unsigned storage_boot_partition(void) { return vfs_boot_mounted() ? mounted_boot_partition : 0u; }

unsigned storage_trial_partition(void)
{
    struct installer_slot_state state;
    return trial_partition && storage_boot_partition() == trial_partition &&
            installer_read_state(&disk, &state) == FS_OK && state.generation == trial_generation
        ? trial_partition
        : 0;
}

bool storage_trial_ready(void)
{
    unsigned slot = storage_boot_partition();
    return slot && firmware_boot_value("partition") == slot && firmware_boot_value("tryboot") != 1 &&
        installer_trial_ready(&disk, slot);
}

bool storage_trial_arm(void)
{ return storage_trial_ready() && installer_arm_trial(&disk, storage_boot_partition()) == FS_OK; }
bool storage_trial_resolve(bool healthy)
{
    unsigned partition = storage_trial_partition();
    if (!partition) { return false; }
    if (healthy) { return installer_commit(&disk, partition, 0) == FS_OK; }
    trial_partition = 0;
    return installer_recover(&disk, false) == FS_OK;
}
static bool attach_boot_storage(void)
{
    if (!attached) {
        attached = platform_storage_attach(&disk, firmware_dtb);
        if (attached && rescue_mode) {
            rescue_disk = disk;
            disk.write = NULL;
            disk.flush = NULL;
            disk.cached = false;
        }
    }
    return attached;
}
static bool mount_boot(const struct partition_id *id)
{
    if (!ramfs_get_stats().ready) {
        console_write("Storage mount requires an available RAM root.\n");
        return false;
    }
    if (!attach_boot_storage()) {
        console_write("Storage attachment failed; /boot stays unmounted. No disk writes were issued.\n");
        platform_storage_info();
        return false;
    }
    if (!vfs_boot_mounted()) {
        if (same(disk.name, "qemu-virtio-blk")) { namespace_virtio(&disk); }
        if (!block_cache_stats().capacity) {
            uint64_t physical;
            bool allocated = page_pool_range(PAGE_POOL_HEAP).size
                ? page_pool_alloc(
                      PAGE_POOL_HEAP, BLOCK_CACHE_BACKING_PAGES, (struct memory_range){0, PMM_ADDRESS_LIMIT}, &physical)
                : page_alloc_run(BLOCK_CACHE_BACKING_PAGES, &physical);
            if (allocated &&
                !block_cache_init((void *)(uintptr_t)physical, BLOCK_CACHE_BACKING_PAGES * BLOCK_CACHE_PAGE_BYTES)) {
                (void)page_free_run(physical, BLOCK_CACHE_BACKING_PAGES);
            }
        }
        unsigned observed = firmware_boot_value("partition");
        unsigned partition = observed == 4 ? 4 : 0;
        struct installer_slot_state before;
        bool managed = installer_read_state(&disk, &before) == FS_OK;
        bool trial = firmware_boot_value("tryboot") == 1;
        if (id && (managed || observed == 4 || trial)) {
            console_write("Partition override refused for firmware-managed boot slots.\n");
            return false;
        }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
        if (observed == UINT32_MAX && same(board_name, "qemu_virt")) {
            if (boot_slot_requested(firmware_dtb, "B")) {
                partition = 4;
                simulated_slot = true;
            } else if (boot_slot_requested(firmware_dtb, "A")) {
                partition = 0;
                simulated_slot = true;
            } else if (boot_slot_requested(firmware_dtb, "auto")) {
                simulated_slot = installer_boot_slot_from_autoboot(&disk, &partition);
            }
            if (simulated_slot) {
                observed = partition == 4 ? 4 : 1;
                trial = managed && (before.state == BOOT_STATE_TRIAL || before.state == BOOT_STATE_ARMED) &&
                    before.pending_slot == observed && before.attempts_left != 0 &&
                    boot_slot_requested(firmware_dtb, "auto");
            }
        }
#endif
        enum fs_result r;
        if (id) {
            const struct block_device *selected = &disk;
            struct disk_partition match;
            size_t index;
            enum partition_result result = partition_find(&selected, 1, id, &index, &match);
            if (result != PARTITION_OK) {
                console_write("Boot partition ID unavailable or invalid.\n");
                return false;
            }
            partition = match.number;
            r = vfs_mount_boot_id(&disk, id);
        } else {
            r = vfs_mount_boot_slot(&disk, partition);
        }
        if (r == FS_OK) {
            console_write("PLATFORM_BOOT_MEDIA_V1 driver=");
            console_write(disk.name);
            console_write(" partition=");
            console_u64(partition ? partition : 1);
            console_write("\n");
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
            if (mmu_enabled()) { virtio_mmio_inventory(console_write); }
#endif
            mounted_boot_partition = partition ? partition : 1;
            if (managed && observed == mounted_boot_partition && disk.write && disk.flush) {
                struct installer_slot_state after;
                r = installer_boot_reconcile(&disk, observed, trial, true, &after);
                if (r != FS_OK) {
                    console_write("Release reconciliation failed: ");
                    console_write(ramfs_error(r));
                    console_write("\n");
                    trial_reconcile_failed = trial || before.state == BOOT_STATE_COMMITTING;
                } else if (trial && (before.state == BOOT_STATE_TRIAL || before.state == BOOT_STATE_ARMED) &&
                           before.pending_slot == observed && before.attempts_left && after.state == BOOT_STATE_TRIAL &&
                           !after.attempts_left) {
                    trial_partition = observed;
                    trial_generation = after.generation;
                }
            }
        } else {
            console_write("FAT mount failed: ");
            console_write(ramfs_error(r));
            console_write("\n");
        }
    }
    vfs_boot_info();
    attest_boot_config();
    return vfs_boot_mounted() && !trial_reconcile_failed;
}
bool storage_mount_boot(void) { return mount_boot(NULL); }
static bool prepare_data_device(struct block_device *selected, bool *crypt_out)
{
    *selected = disk;
    *crypt_out = false;
    unsigned char header[512];
    if (block_read(&disk, STORAGE_CRYPT_HEADER_LBA, header) != BLOCK_OK) {
        console_write("Could not read the data encryption header sector.\n");
        return false;
    }
    bool crypt = storage_crypt_present(header);
    if (crypt) {
        unsigned char mbr[512], password[UOS_PASSWORD_MAX + 1];
        size_t length = 0;
        if (!disk.capacity_known || block_read(&disk, 0, mbr) != BLOCK_OK ||
            persist_data_partition(mbr, disk.sectors, &encrypted.start, &encrypted.sectors) != FS_OK) {
            console_write("Encrypted data partition bounds are invalid.\n");
            return false;
        }
        console_write("OurFS-Crypt password (input hidden):\n");
        bool ok = console_read_secret(password, sizeof(password), &length) &&
            storage_crypt_unlock(header, password, length, encrypted.start, encrypted.sectors, keyring_disk_buffer());
        crypto_wipe(password, sizeof(password));
        if (!ok) {
            keyring_disk_clear();
            console_write("OurFS-Crypt unlock failed.\n");
            return false;
        }
        encrypted.kernel_keys = keyring_disk_buffer();
        encrypted.raw = disk;
        encrypted.raw.cached = false;
        *selected = storage_crypt_device(&encrypted);
        *crypt_out = true;
    }
    return true;
}
bool storage_mount_data(void)
{
    if (!attached || !vfs_boot_mounted()) {
        console_write("Run storageinit before datainit.\n");
        return false;
    }
    if (!vfs_data_mounted()) {
        struct block_device selected;
        bool crypt = false;
        if (!prepare_data_device(&selected, &crypt)) { return false; }
        enum fs_result r = vfs_mount_data(&selected);
        if (r != FS_OK) {
            if (crypt) {
                keyring_disk_clear();
                crypto_wipe(&encrypted, sizeof(encrypted));
            }
            console_write("Data mount failed: ");
            console_write(ramfs_error(r));
            console_write(". No formatting attempted.\n");
            vfs_data_info();
            platform_storage_info();
            return false;
        }
        if (crypt) { console_write("OurFS-Crypt unlocked.\n"); }
        scrub = (struct ourfs_v7_scrub){0};
        if (!rescue_mode) { firewall_load_saved(); }
    }
    vfs_data_info();
    return !vfs_data_failed();
}
static const char *bank_state(enum persist_bank_state state)
{
    static const char *const states[] = {
        [PERSIST_BANK_EMPTY] = "empty",
        [PERSIST_BANK_BAD_HEADER] = "invalid header",
        [PERSIST_BANK_BAD_PAYLOAD] = "invalid payload",
        [PERSIST_BANK_UNREADABLE] = "unreadable",
        [PERSIST_BANK_VALID] = "valid"};
    return states[state];
}
static void data_repair(bool explicit_rescue)
{
    if (!attached || !vfs_boot_mounted()) {
        console_write("Run storageinit before datarepair.\n");
        return;
    }
    if (rescue_mode && (!explicit_rescue || vfs_data_mounted())) {
        console_write("Rescue repair requires 'rescue repair' before mounting /data.\n");
        return;
    }
    if (vfs_data_mounted() && !vfs_data_v7()) {
        console_write("Data repair requires an OurFS v7 partition.\n");
        return;
    }
    struct block_device selected = disk;
    bool crypt = false;
    if (!vfs_data_mounted() && !prepare_data_device(&selected, &crypt)) { return; }
    if (rescue_mode) {
        if (crypt) {
            encrypted.raw = rescue_disk;
            encrypted.raw.cached = false;
            selected = storage_crypt_device(&encrypted);
        } else {
            selected = rescue_disk;
        }
    }
    struct ourfs_v7_repair_report report;
    enum fs_result r = vfs_data_v7_repair(vfs_data_mounted() ? NULL : &selected, &report);
    if (crypt) {
        keyring_disk_clear();
        crypto_wipe(&encrypted, sizeof(encrypted));
    }
    if (r != FS_OK) {
        console_write("Data repair failed for OurFS v7: ");
        console_write(ramfs_error(r));
        console_write("\n");
        return;
    }
    console_write("PASS: OurFS v7 repaired (journal_replayed=");
    console_u64(report.journal_replayed);
    console_write(" journal_cleared=");
    console_u64(report.journal_cleared);
    console_write(" staging_reclaimed=");
    console_u64(report.staging_reclaimed);
    console_write(" inodes_cleared=");
    console_u64(report.inodes_cleared);
    console_write(" inode_blocks_reclaimed=");
    console_u64(report.inode_blocks_reclaimed);
    console_write(" extent_errors_cleared=");
    console_u64(report.extent_errors_cleared);
    console_write(" bitmap_fixed=");
    console_u64(report.bitmap_fixed);
    console_write(").\n");
}

static void rescue_export(const char *text)
{
    if (!attached || !disk.capacity_known) {
        console_write("Run storageinit before rescue export.\n");
        return;
    }
    uint64_t lba = 0;
    for (const char *p = text; *p; ++p) {
        if (*p < '0' || *p > '9' || lba > (UINT64_MAX - (unsigned)(*p - '0')) / 10) {
            console_write("Usage: rescue export LBA\n");
            return;
        }
        lba = lba * 10 + (unsigned)(*p - '0');
    }
    unsigned char sector[512], digest[32];
    if (!*text || lba >= disk.sectors || block_read(&disk, lba, sector) != BLOCK_OK) {
        console_write("Rescue export could not read that sector.\n");
        return;
    }
    console_write("RESCUE-LBA=");
    console_u64(lba);
    console_write("\n");
    for (unsigned i = 0; i < sizeof(sector); ++i) {
        if (!(i % 32)) { console_write("RESCUE-DATA "); }
        console_putc(digits[sector[i] >> 4]);
        console_putc(digits[sector[i] & 15]);
        if (i % 32 == 31) { console_write("\n"); }
    }
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, sector, sizeof(sector));
    sha256_final(&hash, digest);
    console_write("RESCUE-SHA256 ");
    print_digest(digest);
    console_write("\n");
}
static void data_scrub(void)
{
    unsigned char block[OURFS_V7_BLOCK_SECTORS * OURFS_V7_SECTOR];
    for (unsigned step = 0; step < 8 && !scrub.done; ++step) {
        enum fs_result r = vfs_data_v7_scrub_step(&scrub, block);
        if (r != FS_OK) {
            console_write("Data scrub stopped: ");
            console_write(ramfs_error(r));
            console_write(" inode=");
            console_u64(scrub.inode);
            console_write(" name=");
            console_write(scrub.name);
            console_write(" logical_block=");
            console_u64(scrub.offset / sizeof(block));
            console_write(" extent_root=");
            console_u64(scrub.extent);
            console_write(" failed_block=");
            console_u64(scrub.failed_block);
            console_write("\n");
            return;
        }
    }
    if (scrub.done) {
        console_write("PASS: OurFS v7 scrub reached the end of the inode table.\n");
    } else {
        console_write("Data scrub paused inode=");
        console_u64(scrub.inode);
        console_write(" next_byte=");
        console_u64(scrub.offset);
        console_write("\n");
    }
}

static void data_check(void)
{
    if (vfs_data_v7()) {
        enum fs_result r = vfs_data_v7_check();
        console_write(
            r == FS_OK ? "PASS: OurFS v7 inode reachability, extent ownership and allocation bitmap.\n"
                       : "Data check failed for OurFS v7.\n");
        return;
    }
    if (vfs_on_extents("/data")) {
        struct data_extent_report checked;
        enum fs_result r = vfs_data_extent_check(&checked);
        if (r != FS_OK) {
            console_write("Data check unavailable: ");
            console_write(ramfs_error(r));
            console_write("\n");
            return;
        }
        console_write("Mounted /data checkpoint=");
        console_u64(checked.mounted_slot);
        console_write(" generation=");
        console_u64(checked.mounted_generation);
        console_write("\n");
        console_write("Valid extent superblocks=");
        console_u64((checked.superblocks & 1) + (checked.superblocks >> 1));
        console_write("/2\n");
        for (unsigned i = 0; i < DATA_EXTENT_SLOTS; ++i) {
            const struct data_extent_slot *slot = &checked.slots[i];
            static const char *const states[] = {"empty", "invalid", "valid"};
            console_write("checkpoint=");
            console_u64(i);
            console_write(" status=");
            console_write(states[slot->state]);
            if (slot->generation) {
                console_write(" generation=");
                console_u64(slot->generation);
            }
            if (i == checked.mounted_slot) {
                console_write(slot->matches_mounted ? " matches_mounted=yes" : " matches_mounted=no");
            }
            console_write("\n");
        }
        return;
    }
    struct persist_report report;
    enum fs_result result = vfs_data_check(&report);
    if (result != FS_OK) {
        console_write("Data check unavailable: ");
        console_write(ramfs_error(result));
        console_write("\n");
        return;
    }
    console_write("Mounted /data bank=");
    console_u64(report.mounted_bank);
    console_write(" generation=");
    console_u64(report.mounted_generation);
    console_write("\n");
    for (unsigned bank = 0; bank < 2; ++bank) {
        const struct persist_bank_report *info = &report.banks[bank];
        console_write("bank=");
        console_u64(bank);
        console_write(" status=");
        console_write(bank_state(info->state));
        if (info->generation) {
            console_write(" generation=");
            console_u64(info->generation);
        }
        if (info->state == PERSIST_BANK_UNREADABLE) {
            console_write(" lba=");
            console_u64(info->lba);
            console_write(" result=");
            console_write(block_error(info->io));
        }
        if (bank == report.mounted_bank) {
            console_write(info->matches_mounted ? " matches_mounted=yes" : " matches_mounted=no");
        }
        console_write("\n");
    }
}
static void path_version(const char *label, unsigned bank, const struct persist_path_history *history)
{
    const struct persist_bank_report *info = &history->snapshots.banks[bank];
    const struct persist_path_entry *entry = &history->entries[bank];
    bool mounted = bank == history->snapshots.mounted_bank;
    bool available = mounted
        ? info->matches_mounted
        : info->state == PERSIST_BANK_VALID && info->generation < history->snapshots.mounted_generation;
    console_write(label);
    console_write(" bank=");
    console_u64(bank);
    if (info->generation) {
        console_write(" generation=");
        console_u64(info->generation);
    }
    console_write(" status=");
    console_write(bank_state(info->state));
    if (!available) {
        console_write(" path=unavailable");
    } else if (entry->kind == PERSIST_PATH_FILE) {
        console_write(" path=file bytes=");
        console_u64(entry->bytes);
        console_write(" sha256=");
        print_digest(entry->digest);
    } else {
        console_write(entry->kind == PERSIST_PATH_DIRECTORY ? " path=directory" : " path=missing");
    }
    console_write("\n");
}
static void data_history(const char *path)
{
    struct persist_path_history history;
    enum fs_result result = vfs_data_history(path, &history);
    if (result != FS_OK) {
        console_write("Data history unavailable: ");
        console_write(ramfs_error(result));
        console_write("\n");
        return;
    }
    console_write("Data history ");
    console_write(path);
    console_write("\n");
    path_version("mounted", history.snapshots.mounted_bank, &history);
    path_version("previous", history.snapshots.mounted_bank ^ 1, &history);
}
static bool data_word(const char **line, char out[RAMFS_PATH_MAX])
{
    while (**line == ' ') { ++*line; }
    unsigned n = 0;
    while (**line && **line != ' ') {
        if (n == RAMFS_PATH_MAX - 1) { return false; }
        out[n++] = *(*line)++;
    }
    out[n] = 0;
    while (**line == ' ') { ++*line; }
    return n != 0;
}
static void maintenance_result(enum fs_result result)
{
    if (result != FS_OK) {
        console_write("v7 maintenance: ");
        console_write(ramfs_error(result));
        console_write("\n");
    }
}

static bool maintenance_command(const char *line)
{
    if (same(line, "datacompress") || begins(line, "datacompress ")) {
        struct app_args args;
        if (!app_args_parse(line, &args) || (args.count != 2 && args.count != 3) ||
            (args.count == 3 && !same(args.bytes + args.offset[2], "on") &&
             !same(args.bytes + args.offset[2], "off"))) {
            console_write("Usage: datacompress ABSOLUTE_PATH [on|off]\n");
            return true;
        }
        bool enabled = args.count == 3 && same(args.bytes + args.offset[2], "on");
        enum fs_result r = vfs_data_compression(args.bytes + args.offset[1], &enabled, args.count == 3);
        if (r == FS_OK) { console_write(enabled ? "Compression policy: on\n" : "Compression policy: off\n"); }
        maintenance_result(r);
        return true;
    }
    if (same(line, "datatrim") || begins(line, "datatrim ")) {
        unsigned start = 0;
        if (line[8] && !app_args_uint(line + 9, UINT32_MAX, &start)) {
            console_write("Usage: datatrim [block]\n");
            return true;
        }
        uint64_t cursor = start, discarded = 0;
        enum fs_result r = vfs_data_trim(&cursor, &discarded);
        if (r == FS_OK) {
            console_write("Trim blocks=");
            console_u64(discarded);
            console_write(" next=");
            console_u64(cursor);
            console_write("\n");
        }
        maintenance_result(r);
        return true;
    }
    if (same(line, "snapshotinfo") || begins(line, "snapshotinfo ")) {
        maintenance_result(vfs_snapshot_report(line[12] ? line + 13 : NULL));
        return true;
    }
    if (begins(line, "snapshotdetach ")) {
        enum fs_result r = vfs_data_snapshot_detach(filesystem_cwd(), line + 15);
        if (r == FS_OK) { console_write("Snapshot detached. Use snapshotreclaim.\n"); }
        maintenance_result(r);
        return true;
    }
    if (same(line, "snapshotreclaim")) {
        unsigned steps = 0;
        enum fs_result r = vfs_data_reclaim(4, &steps);
        if (r == FS_OK) {
            console_write("Snapshot reclaim transactions=");
            console_u64(steps);
            console_write(" budget=4\n");
        }
        maintenance_result(r);
        return true;
    }
    if (!begins(line, "dataquota ")) { return false; }
    struct app_args args;
    struct ourfs_v7_quota info = {0};
    unsigned nodes = 0, blocks = 0;
    if (!app_args_parse(line, &args) || (args.count != 2 && args.count != 4) ||
        (args.count == 4 &&
         (!app_args_uint(args.bytes + args.offset[2], UINT32_MAX, &nodes) ||
          !app_args_uint(args.bytes + args.offset[3], UINT32_MAX, &blocks)))) {
        console_write("Usage: dataquota /data/DIR [INODES BLOCKS]\n");
        return true;
    }
    const char *path = args.bytes + args.offset[1];
    info.max_nodes = nodes;
    info.max_blocks = blocks;
    enum fs_result r = vfs_data_quota(path, &info, args.count == 4);
    if (r == FS_OK && args.count == 4) { r = vfs_data_quota(path, &info, false); }
    if (r == FS_OK) {
        console_write("Quota nodes=");
        console_u64(info.nodes);
        console_putc('/');
        console_u64(info.max_nodes);
        console_write(" logical_blocks=");
        console_u64(info.blocks);
        console_putc('/');
        console_u64(info.max_blocks);
        console_write("\n");
    }
    maintenance_result(r);
    return true;
}
static bool recovery_menu_open;
static void inventory_mount(void *context, const char *path, unsigned type, unsigned refs)
{
    (void)context;
    console_write("Mount ");
    console_write(path);
    console_write(" type=");
    console_u64(type);
    console_write(" references=");
    console_u64(refs);
    console_write("\n");
}

static void recovery_diagnostics(void)
{
    console_write("RECOVERY DIAGNOSTICS BEGIN\n");
    (void)storage_command("bootslot");
    bool readable = attach_boot_storage();
    struct block_device device = disk;
    device.write = NULL;
    device.write_batch = NULL;
    device.flush = NULL;
    device.cached = false;
    struct installer_slot_state state;
    enum fs_result result = readable ? installer_read_state(&device, &state) : FS_NOT_READY;
    if (result == FS_OK) {
        installer_print_slot_state(&state);
    } else {
        console_write("Release state unavailable: ");
        console_write(ramfs_error(result));
        console_write("\n");
    }
    unsigned char sector[512];
    uint32_t start, sectors;
    if (!readable || !device.capacity_known || block_read(&device, 0, sector) != BLOCK_OK ||
        persist_data_partition(sector, device.sectors, &start, &sectors) != FS_OK) {
        console_write("Data partition unavailable.\n");
    } else {
        const char *format = "unknown";
        if (block_read(&device, STORAGE_CRYPT_HEADER_LBA, sector) == BLOCK_OK && storage_crypt_present(sector)) {
            format = "OurFS-Crypt";
        } else if (block_read(&device, start, sector) == BLOCK_OK) {
            if (crypto_equal(sector, "OUROSFV7", 8)) {
                format = "OurFS v7";
            } else if (crypto_equal(sector, "OUROSE06", 8)) {
                format = "OurOS extents v6";
            } else if (crypto_equal(sector, "OUROSDAT", 8)) {
                format = "OurOS persistent data";
            }
        }
        console_write("Data partition format=");
        console_write(format);
        console_write(" sectors=");
        console_u64(sectors);
        console_write(" mounted=");
        console_write(vfs_data_mounted() ? "yes\n" : "no\n");
    }
    console_write("RECOVERY DIAGNOSTICS END\n");
}

/* blkqbench (task 554): 256 single-sector reads in random and in
 * sequential order, issued directly and through the block queue. Four
 * separate LBA ranges keep one run from warming another's cache. */
enum { BENCH_READS = 256, BENCH_BASE = 4096, BENCH_SPAN = 8192 };
static unsigned char bench_sectors[BENCH_READS][512];
static struct block_request bench_requests[BENCH_READS];

static uint64_t bench_direct(const struct block_device *device, const uint64_t *lbas)
{
    uint64_t start = timer_ticks();
    for (unsigned i = 0; i < BENCH_READS; ++i) {
        if (block_read(device, lbas[i], bench_sectors[i]) != BLOCK_OK) { return 0; }
    }
    return timer_ticks() - start;
}

static uint64_t bench_queued(const struct block_device *device, const uint64_t *lbas, struct block_queue *q)
{
    uint64_t start = timer_ticks(), hz = timer_frequency();
    block_queue_init(q, device, hz / 20, hz / 2);
    for (unsigned i = 0; i < BENCH_READS; ++i) {
        bench_requests[i] =
            (struct block_request){.op = BLOCK_OP_READ, .lba = lbas[i], .count = 1, .buffer = bench_sectors[i]};
        if (!block_queue_submit(q, &bench_requests[i], start)) { return 0; }
    }
    while (!block_queue_idle(q)) { (void)block_queue_run(q, timer_ticks(), BENCH_READS); }
    return q->stats.failures ? 0 : timer_ticks() - start;
}

static void block_queue_bench(void)
{
    const struct block_device *device = vfs_boot_block_device();
    if (!device || device->sectors < BENCH_BASE + 4 * BENCH_SPAN) {
        console_write("blkqbench: mount /boot first (storageinit).\n");
        return;
    }
    uint64_t lbas[4][BENCH_READS], seed = timer_ticks() | 1, hz = timer_frequency();
    for (unsigned i = 0; i < BENCH_READS; ++i) {
        for (unsigned r = 0; r < 2; ++r) {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            lbas[r][i] = BENCH_BASE + r * BENCH_SPAN + seed % BENCH_SPAN;
        }
        lbas[2][i] = BENCH_BASE + 2 * BENCH_SPAN + i;
        lbas[3][i] = BENCH_BASE + 3 * BENCH_SPAN + i;
    }
    struct block_queue random_q, sequential_q;
    uint64_t times[4] = {
        bench_direct(device, lbas[0]), bench_queued(device, lbas[1], &random_q), bench_direct(device, lbas[2]),
        bench_queued(device, lbas[3], &sequential_q)};
    static const char *const names[4] = {
        " random_direct_us=", " random_queued_us=", " sequential_direct_us=", " sequential_queued_us="};
    console_write(
        times[0] && times[1] && times[2] && times[3] ? "Block queue reads=256" : "FAIL: block queue reads=256");
    for (unsigned i = 0; i < 4; ++i) {
        console_write(names[i]);
        console_u64(hz ? times[i] * 1000000 / hz : 0);
    }
    console_write(" random_merged=");
    console_u64(random_q.stats.merged);
    console_write(" sequential_merged=");
    console_u64(sequential_q.stats.merged);
    console_write(" sequential_dispatches=");
    console_u64(sequential_q.stats.dispatches);
    console_write("\n");
}

bool storage_command(const char *line)
{
    if (same(line, "blkqbench")) {
        block_queue_bench();
        return true;
    }
    if (same(line, "devices")) {
        if (attached) {
            console_write("Boot storage transport=");
            console_write(disk.name);
            console_write(" sectors=");
            console_u64(disk.sectors);
            console_write("\n");
        }
        xhci_device_inventory();
        xhci_keyboard_info();
        xhci_pointer_info();
        vfs_visit_mounts(inventory_mount, NULL);
        return true;
    }
    if (same(line, "rescue menu")) {
        recovery_menu_open = true;
        console_write("Recovery: D diagnostics (read-only), Q return\n");
        return true;
    }
    if (same(line, "rescue diagnostics") || (recovery_menu_open && (same(line, "d") || same(line, "D")))) {
        recovery_menu_open = false;
        recovery_diagnostics();
        return true;
    }
    if (recovery_menu_open && (same(line, "q") || same(line, "Q"))) {
        recovery_menu_open = false;
        console_write("Recovery menu closed.\n");
        return true;
    }
    if (maintenance_command(line)) { return true; }
    if (same(line, "osprovenance") || same(line, "osverify")) {
        bool verify = same(line, "osverify");
        if (!vfs_boot_mounted()) {
            console_write("Run storageinit first.\n");
            return true;
        }
#ifdef OUROS_BUILD_COMMIT
        console_write("Running source revision=" OUROS_BUILD_COMMIT "\n");
#endif
        enum fs_result result = installer_boot_provenance(&disk, storage_boot_partition(), verify);
        if (verify && result == FS_OK) { console_write("OS kernel verification passed.\n"); }
        if (result != FS_OK) {
            console_write("OS verification unavailable or failed: ");
            console_write(ramfs_error(result));
            console_write("\n");
        }
        if (vfs_data_mounted()) { (void)package_command(verify ? "pkgverify" : "pkginfo", ""); }
        return true;
    }
    if (rescue_mode && begins(line, "rescue pkginstall ")) {
        if (storage_mount_data()) {
            package_rescue_install(line + 18, &rescue_disk);
            vfs_data_info();
        }
        return true;
    }
    if (same(line, "bootslot")) {
        uint32_t partition = firmware_boot_value("partition"), tryboot = firmware_boot_value("tryboot");
        if (partition == UINT32_MAX) {
            console_write("Firmware boot partition unavailable.");
        } else {
            console_write("Firmware boot partition=");
            console_u64(partition);
            if (tryboot != UINT32_MAX) {
                console_write(" tryboot=");
                console_u64(tryboot);
            }
        }
        console_write("\nMounted /boot partition=");
        console_u64(storage_boot_partition());
        console_write(
            simulated_slot                ? " source=qemu-override"
                : partition == UINT32_MAX ? " source=default"
                                          : " source=firmware");
        console_write("\n");
        return true;
    }
    if (same(line, "exchange mount")) {
        enum fs_result r = vfs_exchange_mount();
        if (r == FS_OK) {
            console_write("/exchange: FAT32 mounted.\n");
        } else {
            console_write(ramfs_error(r));
            console_write("\n");
        }
        return true;
    }
    if (same(line, "exchange check") || same(line, "exchange repair")) {
        enum fs_result r = vfs_exchange_check(same(line, "exchange repair"));
        console_write(r == FS_OK ? "PASS: exchange FAT32 allocation and mirrors.\n" : ramfs_error(r));
        if (r != FS_OK) { console_write("\n"); }
        return true;
    }
    if (same(line, "exchange on") || same(line, "fatwrite on")) {
        enum fs_result r = vfs_exchange_enable_writes();
        console_write(r == FS_OK ? "/exchange: FAT32 file writes enabled for this boot.\n" : ramfs_error(r));
        if (r != FS_OK) { console_write("\n"); }
        return true;
    }
    if (same(line, "datacheck")) {
        data_check();
        return true;
    }
    if (same(line, "datascrub reset")) {
        scrub = (struct ourfs_v7_scrub){0};
        console_write("Data scrub reset.\n");
        return true;
    }
    if (same(line, "datascrub")) {
        data_scrub();
        return true;
    }
    if (same(line, "datarepair")) {
        data_repair(false);
        return true;
    }
    if (rescue_mode && same(line, "rescue repair")) {
        data_repair(true);
        return true;
    }
    if (rescue_mode && begins(line, "rescue export ")) {
        rescue_export(line + 14);
        return true;
    }
    if (same(line, "datacut")) {
        enum fs_result result = vfs_data_interruption_test();
        if (result == FS_OK) {
            console_write(
                vfs_on_extents("/data")
                    ? "CUT READY: new data and index flushed; checkpoint unpublished. Power off the spare-media Pi now.\n"
                    : "CUT READY: new data flushed; index unpublished. Power off the spare-media Pi now.\n");
        } else {
            console_write("Spare-media cut test refused/failed: ");
            console_write(ramfs_error(result));
            console_write("\n");
        }
        return true;
    }
    if (same(line, "datahistory") || begins(line, "datahistory ")) {
        const char *args = line + 11;
        char path[RAMFS_PATH_MAX];
        if (data_word(&args, path) && !*args) {
            data_history(path);
        } else {
            console_write("Usage: datahistory /data/PATH (v5)\n");
        }
        return true;
    }
    if (same(line, "datarecover") || begins(line, "datarecover ")) {
        const char *args = line + 11;
        char from[RAMFS_PATH_MAX], to[RAMFS_PATH_MAX];
        if (!data_word(&args, from) || !data_word(&args, to) || *args) {
            console_write("Usage: datarecover /data/OLD /data/NEW (v5, new destination)\n");
            return true;
        }
        uint64_t generation;
        enum fs_result result = vfs_data_recover(from, to, &generation);
        if (result == FS_OK) {
            console_write("Recovered generation ");
            console_u64(generation);
            console_write(" to ");
            console_write(to);
            console_write("\n");
        } else {
            console_write("Data recovery refused/failed: ");
            console_write(ramfs_error(result));
            console_write("\n");
            if (vfs_data_failed()) {
                vfs_data_info();
                platform_storage_info();
            }
        }
        return true;
    }
    bool previous = same(line, "dataexport previous");
    if (previous || same(line, "dataexport")) {
        struct export_stream stream = {0};
        sha256_init(&stream.hash);
        enum fs_result r =
            previous ? vfs_data_export_previous(export_hex, &stream) : vfs_data_export(export_hex, &stream);
        if (r == FS_OK) {
            unsigned char hash[32];
            sha256_final(&stream.hash, hash);
            console_write("OUROS-DATA-SHA256 ");
            print_digest(hash);
            console_write("\n-----END OUROS DATA BACKUP V1-----\nData export complete; files unchanged.\n");
        } else if (previous && r == FS_NOT_FOUND) {
            console_write("No older committed snapshot available.\n");
        } else {
            console_write("Data export failed: ");
            console_write(ramfs_error(r));
            console_write("\n");
        }
        return true;
    }
    if (same(line, "datarestore") || begins(line, "datarestore ")) {
        const char *path = line + 11;
        while (*path == ' ') { ++path; }
        if (!*path) {
            console_write("Usage: datarestore /boot/DATA.BAK (empty /data; v5 accepts v4 backups)\n");
            return true;
        }
        enum fs_result r = vfs_data_restore(path);
        console_write(
            r == FS_OK ? "Data restore committed and read back; run datainfo and verify files.\n"
                       : "Data restore refused/failed: ");
        if (r != FS_OK) {
            console_write(ramfs_error(r));
            console_write("; requires empty healthy /data and a valid compatible boot backup.\n");
        }
        if (vfs_data_failed()) {
            vfs_data_info();
            platform_storage_info();
        }
        return true;
    }
    if (same(line, "datainit")) {
        (void)storage_mount_data();
        return true;
    }
    if (same(line, "overlaymount") || begins(line, "overlaymount ")) {
        const char *name = same(line, "overlaymount") ? NULL : line + 13;
        enum fs_result r = name ? vfs_overlay_mount_named(name) : vfs_overlay_mount();
        if (r == FS_OK && name) {
            console_write("Writable boot overlay mounted at /ovl-");
            console_write(name);
            console_write(".\n");
        } else {
            console_write(r == FS_OK ? "Writable boot overlay mounted at /overlay." : ramfs_error(r));
            console_write("\n");
        }
        return true;
    }
    bool deferred = same(line, "datawrite deferred");
    if (deferred || same(line, "datawrite on")) {
        enum fs_result r = vfs_data_enable_writes(deferred);
        if (r == FS_OK) {
            vfs_data_info();
        } else {
            console_write("Data write enable failed: ");
            console_write(ramfs_error(r));
            console_write("\n");
        }
        return true;
    }
    if (same(line, "datainfo")) {
        vfs_data_info();
        return true;
    }
    if (same(line, "sync")) {
        enum fs_result r = vfs_data_sync();
        console_write(
            r != FS_OK                                              ? "Data sync failed: "
                : vfs_on_extents("/data") && vfs_read_only("/data") ? "Data volume is read-only.\n"
                                                                    : "Data cache flushed.\n");
        if (r != FS_OK) {
            console_write(ramfs_error(r));
            console_write("\n");
            if (vfs_data_failed()) {
                vfs_data_info();
                platform_storage_info();
            }
        }
        return true;
    }
#ifndef OUROS_SELFTESTS
    if (same(line, "nettest") || same(line, "networktest routes") || same(line, "fdmodeltest") ||
        same(line, "tcpmodeltest") || same(line, "tcpmodeltest slow") || same(line, "udpmodeltest")) {
        console_write("Self-tests are not built into this release kernel.\n");
        return true;
    }
#else
    if (same(line, "nettest")) {
        console_write(
            dhcp_selftest() ? "PASS: Ethernet/IPv4/UDP/DHCP public packet fixtures; no network I/O.\n"
                            : "FAIL: DHCP packet fixtures.\n");
        console_write(
            netprobe_selftest() ? "PASS: ARP/ICMP gateway public packet fixtures; no network I/O.\n"
                                : "FAIL: ARP/ICMP packet fixtures.\n");
        console_write(
            dns_selftest() ? "PASS: DNS A query/compressed-answer public fixtures; no network I/O.\n"
                           : "FAIL: DNS packet fixtures.\n");
        return true;
    }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (same(line, "networktest routes")) {
        console_write(
            network_uplink_test() ? "PASS: IPv4 wired preference, fallback, socket loss and restoration.\n"
                                  : "FAIL: concurrent IPv4 uplink routing.\n");
        return true;
    }
    if (same(line, "fdmodeltest")) {
        console_write(
            numbered_socket_test() ? "PASS: numbered socket worker integration.\n"
                                   : "FAIL: numbered socket worker integration.\n");
        return true;
    }
    if (same(line, "tcpmodeltest")) {
        console_write(
            tcp_worker_test() ? "PASS: TCP worker and EL0 file transfer.\n" : "FAIL: TCP worker integration.\n");
        return true;
    }
    if (same(line, "tcpmodeltest slow")) {
        console_write(
            tcp_worker_slow_test() ? "PASS: paced TCP echo exceeded ten seconds and finished within the runio budget.\n"
                                   : "FAIL: paced TCP echo.\n");
        return true;
    }
    if (same(line, "udpmodeltest")) {
        console_write(
            udp_worker_test() ? "PASS: UDP worker and EL0 socket integration.\n" : "FAIL: UDP worker integration.\n");
        return true;
    }
#endif
#endif
    if (same(line, "networktest cleanup")) {
        console_write(
            network_worker_cleanup_test() ? "PASS: network DMA page released during EL0 with clean app teardown.\n"
                                          : "FAIL: network DMA page accounting.\n");
        return true;
    }
    if (same(line, "networktest") || begins(line, "networktest ")) {
        bool el0 = same(line, "networktest el0") || same(line, "networktest e10") || same(line, "networktest elO");
        if (!el0 && !same(line, "networktest")) {
            console_write("Usage: networktest [el0] (e, lowercase L, digit zero) or networktest cleanup\n");
            return true;
        }
        if (network_worker_active()) {
            console_write("Stop the active network worker first.\n");
            return true;
        }
        console_write(
            network_worker_test(el0)
                ? "PASS: network worker yielded, resumed, preserved its stack and stopped.\n"
                : "Network worker test did not pass. Check MMU, timer and /boot for the EL0 test.\n");
        return true;
    }
    if (radio_command(line) || firewall_config_command(line)) { return true; }
    if (same(line, "netup") || begins(line, "netup ")) {
        platform_wifi_background(line[5] ? line + 6 : "");
        return true;
    }
    if (same(line, "netping") || begins(line, "netping ")) {
        platform_network_ping(line[7] ? line + 8 : "");
        return true;
    }
    if (same(line, "netrenew")) {
        platform_network_renew();
        return true;
    }
    if (same(line, "netdown")) {
        if (!network_worker_active_on(NETWORK_WORKER_DEFAULT)) {
            console_write("No background Wi-Fi session.\n");
            return true;
        }
        console_write(
            network_worker_stop_on(NETWORK_WORKER_DEFAULT) ? "Wi-Fi worker stopped. Use netinfo for cleanup status.\n"
                                                           : "Wi-Fi worker still running.\n");
        return true;
    }
    if (network_worker_active_on(NETWORK_WORKER_DEFAULT) && begins(line, "wifi")) {
        console_write("Background Wi-Fi owns the radio. Use netinfo or netdown.\n");
        return true;
    }
    if (same(line, "wifiinit")) {
        platform_wifi_init(firmware_dtb);
        return true;
    }
    if (same(line, "wificores")) {
        platform_wifi_cores();
        return true;
    }
    if (same(line, "wififiles")) {
        wifi_files_command();
        return true;
    }
    if (same(line, "wifiload")) {
        platform_wifi_load();
        return true;
    }
    if (same(line, "wifistart")) {
        platform_wifi_start();
        return true;
    }
    if (same(line, "wificontrol")) {
        platform_wifi_control();
        return true;
    }
    if (same(line, "wificaps")) {
        platform_wifi_caps();
        return true;
    }
    if (same(line, "wifiscan")) {
        platform_wifi_scan();
        return true;
    }
    if (same(line, "wifitarget")) {
        platform_wifi_target("");
        return true;
    }
    if (begins(line, "wifitarget ")) {
        platform_wifi_target(line + 11);
        return true;
    }
    if (same(line, "wifiauthprep")) {
        platform_wifi_auth_prepare("");
        return true;
    }
    if (begins(line, "wifiauthprep ")) {
        platform_wifi_auth_prepare(line + 13);
        return true;
    }
    if (same(line, "wifijoinprobe")) {
        platform_wifi_join_probe("");
        return true;
    }
    if (begins(line, "wifijoinprobe ")) {
        platform_wifi_join_probe(line + 14);
        return true;
    }
    if (same(line, "wifisaeprobe")) {
        platform_wifi_sae_probe("");
        return true;
    }
    if (begins(line, "wifisaeprobe ")) {
        platform_wifi_sae_probe(line + 13);
        return true;
    }
    if (same(line, "wifisaeauth")) {
        platform_wifi_sae_auth("");
        return true;
    }
    if (begins(line, "wifisaeauth ")) {
        platform_wifi_sae_auth(line + 12);
        return true;
    }
    if (same(line, "wifiassoc")) {
        platform_wifi_assoc("");
        return true;
    }
    if (begins(line, "wifiassoc ")) {
        platform_wifi_assoc(line + 10);
        return true;
    }
    if (same(line, "wifidhcp")) {
        platform_wifi_dhcp("");
        return true;
    }
    if (begins(line, "wifidhcp ")) {
        platform_wifi_dhcp(line + 9);
        return true;
    }
    if (same(line, "wifiping")) {
        platform_wifi_ping("");
        return true;
    }
    if (begins(line, "wifiping ")) {
        platform_wifi_ping(line + 9);
        return true;
    }
    if (same(line, "wificonnect")) {
        platform_wifi_connect("");
        return true;
    }
    if (begins(line, "wificonnect ")) {
        platform_wifi_connect(line + 12);
        return true;
    }
    if (same(line, "netinfo")) {
        platform_network_info();
        return true;
    }
    if (same(line, "wifiprepare")) {
        platform_wifi_prepare("");
        return true;
    }
    if (begins(line, "wifiprepare ")) {
        platform_wifi_prepare(line + 12);
        return true;
    }
    if (same(line, "wifiprobe")) {
        platform_wifi_probe();
        return true;
    }
    if (same(line, "storageinit")) {
        (void)storage_mount_boot();
        return true;
    }
    if (begins(line, "storageinit ")) {
        struct partition_id id;
        if (vfs_boot_mounted()) {
            console_write("Boot volume already mounted.\n");
        } else if (partition_parse_id(line + 12, &id)) {
            (void)mount_boot(&id);
        } else {
            console_write("Usage: storageinit [PARTUUID]\n");
        }
        return true;
    }
    if (same(line, "storagetest") || same(line, "storagebench")) {
        if (!attached) {
            console_write("Run storageinit first.\n");
            return true;
        }
        bool benchmark = line[7] == 'b';
        if (benchmark && !disk.read_batch) {
            console_write("Storage batch reads unavailable.\n");
            return true;
        }
        unsigned char sector[BLOCK_BATCH_SECTORS * 512];
        uint32_t hash = 2166136261u;
        uint64_t count = disk.capacity_known && disk.sectors < 512 ? disk.sectors : 512;
        uint32_t single_hash = 0;
        uint64_t elapsed[2];
        for (unsigned pass = 0; pass < (benchmark ? 2u : 1u); ++pass) {
            uint64_t start = timer_ticks();
            hash = 2166136261u;
            for (uint64_t lba = 0; lba < count;) {
                unsigned span =
                    pass ? (count - lba < BLOCK_BATCH_SECTORS ? (unsigned)(count - lba) : BLOCK_BATCH_SECTORS) : 1;
                enum block_result r =
                    pass ? disk.read_batch(disk.context, lba, sector, span) : block_read(&disk, lba, sector);
                if (r != BLOCK_OK) {
                    console_write("Storage read test failed: ");
                    console_write(block_error(r));
                    console_write("\n");
                    return true;
                }
                for (unsigned i = 0; i < span * 512; ++i) { hash = (hash ^ sector[i]) * 16777619u; }
                lba += span;
            }
            elapsed[pass] = timer_ticks() - start;
            if (!pass) { single_hash = hash; }
        }
        if (benchmark) {
            console_write("Storage read benchmark counter_hz=");
            console_u64(timer_frequency());
            console_write(" single_ticks=");
            console_u64(elapsed[0]);
            console_write(" batch_ticks=");
            console_u64(elapsed[1]);
            console_write("\n");
            if (single_hash != hash) {
                console_write("FAIL: single and batched storage hashes differ.\n");
                return true;
            }
        }
        console_write("PASS: read-only storage sectors=");
        console_u64(count);
        console_write(" fnv1a32=");
        console_hex(hash);
        console_write("\n");
        return true;
    }
    bool sd_batch = same(line, "sdbatch") || same(line, "sdbatch tail");
    if (sd_batch || same(line, "sdtest") || same(line, "sdscan") || same(line, "sdscan tail")) {
#ifdef OUROS_PI5
        bool tail = same(line, "sdscan tail") || same(line, "sdbatch tail");
        pi5_sd_test((const void *)firmware_dtb, line[2] == 't' ? 1 : SDHCI_TEST_MAX_SECTORS, tail, sd_batch);
#else
        console_write("microSD read test requires a Raspberry Pi 5.\n");
#endif
        return true;
    }
    if (same(line, "sdprobe")) {
#ifdef OUROS_PI5
        pi5_sd_probe((const void *)firmware_dtb);
#else
        console_write("microSD host probe requires a Raspberry Pi 5.\n");
#endif
        return true;
    }
    if (same(line, "sdinfo")) {
#ifdef OUROS_PI5
        pi5_sd_info();
#else
        console_write("microSD host status requires a Raspberry Pi 5.\n");
#endif
        return true;
    }
    bool sd_cut_recover = same(line, "sdcut recover");
    if (sd_cut_recover || same(line, "sdcut")) {
#ifdef OUROS_PI5
        pi5_sd_cut((const void *)firmware_dtb, sd_cut_recover);
        return true;
#endif
    }
    if (same(line, "sdwrite")) {
#ifdef OUROS_PI5
        pi5_sd_write_test((const void *)firmware_dtb);
#else
        console_write("microSD spare write test requires a Raspberry Pi 5.\n");
#endif
        return true;
    }
    if (same(line, "storageinfo")) {
        platform_storage_info();
        if (attached) {
            console_write("device=");
            console_write(disk.name);
            console_write(" sector_size=512 boot=read-only data=opt-in\n");
            if (disk.capacity_known) {
                console_write("Capacity: ");
                console_memory_size(disk.sectors * 512);
                console_write("\n");
            } else {
                console_write("Card capacity not discovered; SDHC 32-bit sector addressing limit only.\n");
            }
        }
        vfs_boot_info();
        return true;
    }
    if (same(line, "wifiinfo") || same(line, "wifi")) {
        console_write("Wi-Fi state: manual firmware/control bring-up; wificonnect opens a foreground session.\n");
        if (wifi_path[0]) {
            console_write("Firmware DT Wi-Fi node: ");
            console_write(wifi_path);
            console_write("\nDT compatible: ");
            console_write(wifi_compatible);
            console_write("\n");
            if (have_wifi_mac) {
                static const char hex[] = "0123456789abcdef";
                console_write("Firmware-described MAC: ");
                for (unsigned i = 0; i < 6; ++i) {
                    if (i) { console_putc(':'); }
                    console_putc(hex[wifi_mac[i] >> 4]);
                    console_putc(hex[wifi_mac[i] & 15]);
                }
                console_write("\n");
            }
        } else {
            console_write("No wifi0 alias discovered in firmware DT.\n");
        }
        if (board_name && board_name[0] == 'r') {
            console_write("Pi 5 platform plan: BCM43455-class FullMAC over separate SDIO host 0x1001100000.\n");
            console_write("DT compatible brcm,bcm4329-fmac is a family binding, not a measured chip ID.\n");
        } else {
            console_write("QEMU virt has no emulated Pi Wi-Fi adapter.\n");
        }
        console_write("Requested network security: WPA3-Personal (SAE + protected management frames).\n");
        console_write(
            "Commands: wifiinfo, wifiprobe, wifiinit, wificores, wififiles, wifiload, wifistart, wificontrol.\n");
        console_write("wificaps (read features/MAC) wifiprepare <CC> (CLM + country, no scan)\n");
        console_write("wifiscan (refresh the passive scan after country preparation)\n");
        console_write("wifitarget <SSID> (cached WPA3 cipher/PMF checks; no connection)\n");
        console_write("wifiauthprep <SSID> (verify/restore firmware SAE/PMF/events; no join)\n");
        console_write("wifijoinprobe <SSID> (observe external-SAE request, then DOWN/restore; no password)\n");
        console_write("wifisaeprobe <SSID> (hidden password, fresh SAE commit/reply probe; no confirm or IP)\n");
        console_write(
            "wifisaeauth <SSID> (hidden password, live SAE confirm test; then DOWN/restore, no association/IP)\n");
        console_write(
            "wifiassoc <SSID> (verified SAE/M3, key-install/live-M4 test; then DOWN/delete, no persistent link/IP)\n");
        console_write(
            "wifidhcp <SSID> (fresh SAE/M4, peer-port authorization/readback, DHCP test; DOWN/delete) netinfo\n");
        console_write("wifiping <SSID> (fresh DHCP, address checks, ARP and gateway ICMP; then DOWN)\n");
        console_write("wificonnect <SSID> (foreground network console: ping, netinfo, disconnect)\n");
        platform_wifi_status();
        console_write(
            "netup [-r|-R] <SSID> starts background Wi-Fi. -r pins the BSSID. -R allows a changed hotspot BSSID.\n");
        return true;
    }
    return false;
}
