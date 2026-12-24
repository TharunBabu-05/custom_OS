/* RAM filesystem cases for the in-kernel test runner. They work in a
 * private directory under /tmp and remove it again. */
#include "ktest.h"
#include "ramfs.h"

enum { ROOT_NODE = 0 };

static bool equal_bytes(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i]) { return false; }
    }
    return true;
}

static void file_lifecycle(struct ktest *t)
{
    struct ramfs_stats before = ramfs_get_stats();
    if (!KTEST_CHECK(t, ramfs_mkdir(ROOT_NODE, "/tmp/ktest") == FS_OK)) { return; }
    KTEST_CHECK(t, ramfs_mkdir(ROOT_NODE, "/tmp/ktest") == FS_EXISTS);
    KTEST_CHECK(t, ramfs_write(ROOT_NODE, "/tmp/ktest/a.txt", "hello, kernel", 13) == FS_OK);
    const char *data = 0;
    size_t length = 0;
    KTEST_CHECK(t, ramfs_read(ROOT_NODE, "/tmp/ktest/a.txt", &data, &length) == FS_OK);
    KTEST_CHECK(t, length == 13 && data && equal_bytes(data, "hello, kernel", 13));
    struct fs_metadata meta;
    KTEST_CHECK(t, ramfs_metadata("/tmp/ktest/a.txt", &meta) == FS_OK && meta.bytes == 13);
    int directory = -1;
    KTEST_CHECK(t, ramfs_chdir(ROOT_NODE, "/tmp/ktest", &directory) == FS_OK && directory >= 0);
    KTEST_CHECK(t, ramfs_rename_file(directory, "a.txt", "b.txt") == FS_OK);
    KTEST_CHECK(t, ramfs_read(ROOT_NODE, "/tmp/ktest/a.txt", &data, &length) == FS_NOT_FOUND);
    KTEST_CHECK(t, ramfs_read(directory, "b.txt", &data, &length) == FS_OK && length == 13);
    KTEST_CHECK(t, ramfs_remove(ROOT_NODE, "/tmp/ktest", true) != FS_OK); /* not empty */
    KTEST_CHECK(t, ramfs_remove(directory, "b.txt", false) == FS_OK);
    KTEST_CHECK(t, ramfs_remove(ROOT_NODE, "/tmp/ktest", true) == FS_OK);
    struct ramfs_stats after = ramfs_get_stats();
    KTEST_CHECK(t, after.files == before.files && after.directories == before.directories);
    KTEST_CHECK(t, after.bytes == before.bytes);
}

static void file_limits(struct ktest *t)
{
    static char big[RAMFS_FILE_MAX + 1];
    struct ramfs_stats before = ramfs_get_stats();
    KTEST_CHECK(t, ramfs_write(ROOT_NODE, "/tmp/ktest-big", big, RAMFS_FILE_MAX) == FS_OK);
    KTEST_CHECK(t, ramfs_write(ROOT_NODE, "/tmp/ktest-big", big, RAMFS_FILE_MAX + 1) != FS_OK);
    KTEST_CHECK(t, ramfs_remove(ROOT_NODE, "/tmp/ktest-big", false) == FS_OK);
    char name[RAMFS_NAME_MAX + 8] = "/tmp/";
    for (unsigned i = 5; i < sizeof(name) - 1; ++i) { name[i] = 'n'; }
    name[sizeof(name) - 1] = 0;
    KTEST_CHECK(t, ramfs_touch(ROOT_NODE, name) != FS_OK); /* name longer than RAMFS_NAME_MAX */
    KTEST_CHECK(t, ramfs_read(ROOT_NODE, "/tmp/ktest-missing", &(const char *){0}, &(size_t){0}) == FS_NOT_FOUND);
    struct ramfs_stats after = ramfs_get_stats();
    KTEST_CHECK(t, after.files == before.files && after.bytes == before.bytes);
}

static const struct ktest_case cases[] = {{"file-lifecycle", file_lifecycle}, {"file-limits", file_limits}};

KTEST_SUITE(ktest_vfs_suite, "vfs", cases);
