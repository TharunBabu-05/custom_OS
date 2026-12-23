#include "console.h"
#include "firewall.h"
#include "vfs.h"

static const char policy_path[] = "/data/.net-policy";
_Static_assert(sizeof(struct firewall_config) == 1064, "firewall file format v1");
static bool equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static enum fs_result policy_file(void)
{
    struct fs_metadata file;
    enum fs_result result = vfs_metadata(policy_path, &file);
    if (result != FS_OK) { return result; }
    if ((file.mode & FS_MODE_TYPE) != FS_MODE_FILE || (file.mode & 022) || file.uid || file.links != 1) {
        return FS_ACCESS;
    }
    return FS_OK;
}

void firewall_load_saved(void)
{
    if (!vfs_data_v7()) { return; }
    enum fs_result result = policy_file();
    if (result == FS_NOT_FOUND) { return; }
    struct firewall_config config;
    size_t bytes;
    uint32_t size;
    if (result == FS_OK && vfs_file_size(policy_path, &size) == FS_OK && size == sizeof(config) &&
        vfs_read(policy_path, 0, &config, sizeof(config), &bytes) == FS_OK && bytes == sizeof(config) &&
        firewall_import(&config)) {
        console_write("Saved network policy applied.\n");
        return;
    }
    firewall_clear();
    firewall_profile(true);
    console_write("Saved network policy rejected. Default-deny profile applied.\n");
}

bool firewall_config_command(const char *line)
{
    bool load = equal(line, "netguard load");
    if (!load && !equal(line, "netguard save")) { return false; }
    if (!vfs_data_v7()) {
        console_write("Network policy persistence requires mounted OurFS v7.\n");
        return true;
    }
    if (load) {
        firewall_load_saved();
        return true;
    }
    struct firewall_config config;
    firewall_export(&config);
    enum fs_result result = policy_file();
    bool create = result == FS_NOT_FOUND;
    if (create || result == FS_OK) {
        if (create) { vfs_file_defaults(077, 0); }
        result = vfs_write(policy_path, &config, sizeof(config));
        if (create) { vfs_file_defaults(0, 0); }
        if (result == FS_OK) { result = vfs_data_sync(); }
    }
    console_write(result == FS_OK ? "Network policy saved.\n" : ramfs_error(result));
    if (result != FS_OK) { console_write("\n"); }
    return true;
}
