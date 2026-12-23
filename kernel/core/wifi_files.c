#include "wifi_files.h"
#include "vfs.h"
#include "console.h"
#include "compress.h"
#include "heap.h"
#include <string.h>
static struct fat32_file file;
static unsigned char *expanded;
static size_t expanded_size;
static struct brcm_fw_state checked = {.error = BLOCK_NOT_READY};
void wifi_file_close(void)
{
    (void)kfree(expanded);
    expanded = NULL;
    expanded_size = 0;
    file.ready = false;
}
static enum block_result compressed_firmware(uint32_t *bytes)
{
    enum fs_result r = vfs_boot_open("/boot/FW43455.GZ", &file);
    if (r != FS_OK || !file.entry.size || file.entry.size >= brcm_fw_assets[0].bytes) { return BLOCK_IO; }
    size_t capacity = brcm_fw_assets[0].bytes, got;
    void *packed = kvmalloc(file.entry.size);
    unsigned char *output = kvmalloc(capacity);
    bool ok = packed && output && fat32_file_read(&file, 0, packed, file.entry.size, &got) == FS_OK &&
        got == file.entry.size && gzip_unpack(packed, got, output, capacity, &expanded_size) &&
        expanded_size == capacity;
    (void)kfree(packed);
    if (!ok) {
        (void)kfree(output);
        expanded_size = 0;
        return BLOCK_IO;
    }
    expanded = output;
    *bytes = (uint32_t)capacity;
    return BLOCK_OK;
}
enum block_result wifi_file_open(void *context, unsigned asset, uint32_t *bytes)
{
    (void)context;
    if (asset >= BRCM_FW_ASSETS || !bytes) { return BLOCK_ARGUMENT; }
    wifi_file_close();
    char path[32] = "/boot/";
    unsigned at = 6;
    const char *name = brcm_fw_assets[asset].name;
    while (*name) { path[at++] = *name++; }
    path[at] = 0;
    enum fs_result r = vfs_boot_open(path, &file);
    if (!asset && r == FS_NOT_FOUND) { return compressed_firmware(bytes); }
    if (r != FS_OK) {
        console_write("Wi-Fi file: ");
        console_write(path);
        console_write(" ");
        console_write(ramfs_error(r));
        console_write("\n");
        return BLOCK_IO;
    }
    *bytes = file.entry.size;
    return BLOCK_OK;
}
enum block_result wifi_file_read(void *context, uint32_t offset, void *data, size_t length)
{
    (void)context;
    if (expanded) {
        if (offset > expanded_size || length > expanded_size - offset) { return BLOCK_RANGE; }
        memcpy(data, expanded + offset, length);
        if (offset + length == expanded_size) { wifi_file_close(); }
        return BLOCK_OK;
    }
    size_t count = 0;
    enum fs_result r = fat32_file_read(&file, offset, data, length, &count);
    return r == FS_OK && count == length ? BLOCK_OK : BLOCK_IO;
}
void wifi_files_report(const struct brcm_fw_state *s)
{
    console_write("Wi-Fi firmware files: ");
    console_write(s->files_valid ? "SHA256 pins verified\n" : "not verified\n");
    if (s->files_valid) {
        for (unsigned a = 0; a < BRCM_FW_ASSETS; ++a) {
            console_write(brcm_fw_assets[a].name);
            console_write(" bytes=");
            console_u64(brcm_fw_assets[a].bytes);
            console_write(" SHA256=");
            console_write(brcm_fw_assets[a].sha256);
            console_write("\n");
        }
    } else {
        console_write("asset=");
        console_u64(s->asset);
        console_write(" result=");
        console_write(block_error(s->error));
        console_write("\n");
    }
    console_write("Vendor firmware is separate from the OurOS kernel. WIFILIC.TXT retains its notices.\n");
}
void wifi_files_command(void)
{
    if (!vfs_boot_mounted()) {
        console_write("Run storageinit before wififiles.\n");
        return;
    }
    struct brcm_fw_io io = {.open = wifi_file_open, .file_read = wifi_file_read};
    console_write("Verifying pinned Wi-Fi files from /boot; no radio access.\n");
    (void)brcm_fw_check_files(&io, &checked);
    wifi_file_close();
    wifi_files_report(&checked);
}
