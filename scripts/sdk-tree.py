"""Build and verify the pinned upstream tree 1.8.0 utility from an extracted OurOS SDK."""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import urllib.request

VERSION = "1.8.0"
UPSTREAM_URL = f"https://codeload.github.com/Old-Man-Programmer/tree/tar.gz/refs/tags/{VERSION}"
UPSTREAM_SHA256 = "eae2aaf21a272fa2416d43bccdc9eaee736dc3287bef92b2685f266940031c61"
CORE_SOURCES = ("tree.c", "unix.c", "hash.c", "strverscmp.c")
ROOT = Path(__file__).resolve().parents[1]

STUBS_C = r'''
#include "tree.h"

static const struct linedraw ascii_lines = {
    NULL, "|  ", "|--", "`--", "(c)"
};
const struct linedraw *linedraw = &ascii_lines;
bool colorize = 0, linktargetcolor = 0, ansilines = 0;
const char *endcode = "";

static void unsupported_format(const char *name)
{
    fprintf(stderr, "tree: %s output format is not included in the compact OurOS build\n", name);
    exit(2);
}

void emit_html_header(const char *cs, char *t, char *v) { (void)cs; (void)t; (void)v; unsupported_format("HTML"); }
off_t html_listdir(char *d, int *dt, int *ft, u_long l, dev_t dev) { (void)d; (void)dt; (void)ft; (void)l; (void)dev; unsupported_format("HTML"); return 0; }
off_t html_rlistdir(char *d, int *dt, int *ft, u_long l, dev_t dev) { (void)d; (void)dt; (void)ft; (void)l; (void)dev; unsupported_format("HTML"); return 0; }
void htmlr_listdir(struct _info **dir, char *d, int *dt, int *ft, u_long l) { (void)dir; (void)d; (void)dt; (void)ft; (void)l; unsupported_format("HTML"); }
void html_encode(FILE *fd, char *s) { if (fd && s) { fputs(s, fd); } }

off_t xml_listdir(char *d, int *dt, int *ft, u_long l, dev_t dev) { (void)d; (void)dt; (void)ft; (void)l; (void)dev; unsupported_format("XML"); return 0; }
off_t xml_rlistdir(char *d, int *dt, int *ft, u_long l, dev_t dev) { (void)d; (void)dt; (void)ft; (void)l; (void)dev; unsupported_format("XML"); return 0; }
void xmlr_listdir(struct _info **dir, char *d, int *dt, int *ft, u_long l) { (void)dir; (void)d; (void)dt; (void)ft; (void)l; unsupported_format("XML"); }
void xml_indent(int m) { (void)m; }
void xml_fillinfo(struct _info *e) { (void)e; }

off_t json_listdir(char *d, int *dt, int *ft, u_long l, dev_t dev) { (void)d; (void)dt; (void)ft; (void)l; (void)dev; unsupported_format("JSON"); return 0; }
off_t json_rlistdir(char *d, int *dt, int *ft, u_long l, dev_t dev) { (void)d; (void)dt; (void)ft; (void)l; (void)dev; unsupported_format("JSON"); return 0; }
void jsonr_listdir(struct _info **dir, char *d, int *dt, int *ft, u_long l) { (void)dir; (void)d; (void)dt; (void)ft; (void)l; unsupported_format("JSON"); }
void json_indent(int m) { (void)m; }
void json_fillinfo(struct _info *e) { (void)e; }

void parse_dir_colors(void) {}
int color(unsigned short m, char *n, bool o, bool l) { (void)m; (void)n; (void)o; (void)l; return 0; }
const char *getcharset(void) { return "ASCII"; }
void initlinedraw(int flag) { (void)flag; linedraw = &ascii_lines; }

struct _info **file_getfulltree(char *d, u_long l, dev_t dev, off_t *sz, char **err)
{ (void)d; (void)l; (void)dev; (void)sz; if (err) { *err = "fromfile unsupported"; } return NULL; }
'''

HOST_COMPAT_H = r'''
#ifndef HOST_COMPAT_H
#define HOST_COMPAT_H
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>
typedef uint32_t uid_t;
typedef uint32_t gid_t;
typedef unsigned long u_long;
typedef unsigned short u_short;
typedef unsigned int u_int;
#ifndef S_IFLNK
#define S_IFLNK 0120000
#endif
#ifndef S_IFSOCK
#define S_IFSOCK 0140000
#endif
#ifndef S_IFIFO
#define S_IFIFO 0010000
#endif
#ifndef S_ISLNK
#define S_ISLNK(m) (((m)&S_IFMT)==S_IFLNK)
#endif
#ifndef S_ISSOCK
#define S_ISSOCK(m) (((m)&S_IFMT)==S_IFSOCK)
#endif
#ifndef S_ISFIFO
#define S_ISFIFO(m) (((m)&S_IFMT)==S_IFIFO)
#endif
#ifndef S_IXGRP
#define S_IXGRP 0010
#define S_IXOTH 0001
#endif
#ifndef S_ISUID
#define S_ISUID 04000
#define S_ISGID 02000
#define S_ISVTX 01000
#endif
int host_lstat(const char *path, struct stat *st);
int host_readlink(const char *path, char *buf, size_t n);
#define lstat host_lstat
#define readlink host_readlink
#endif
'''

HOST_SHIM_HEADERS = {
    "pwd.h": '#ifndef SHIM_PWD_H\n#define SHIM_PWD_H\n#include <sys/types.h>\n'
             'struct passwd { char *pw_name; };\n'
             'static inline struct passwd *getpwuid(unsigned u) { (void)u; return 0; }\n#endif\n',
    "grp.h": '#ifndef SHIM_GRP_H\n#define SHIM_GRP_H\n#include <sys/types.h>\n'
             'struct group { char *gr_name; };\n'
             'static inline struct group *getgrgid(unsigned g) { (void)g; return 0; }\n#endif\n',
    "langinfo.h": '#ifndef SHIM_LANGINFO_H\n#define SHIM_LANGINFO_H\n#define CODESET 1\n'
                  'static inline char *nl_langinfo(int id) { (void)id; return (char *)"ASCII"; }\n#endif\n',
}

HOST_ADAPTER_C = r'''
#include <sys/stat.h>
int host_lstat(const char *path, struct stat *st) { return stat(path, st); }
int host_readlink(const char *path, char *buf, size_t n) { (void)path; (void)buf; (void)n; return -1; }
'''

TARGET_SHIM_HEADERS = {
    "strings.h": '#ifndef SHIM_STRINGS_H\n#define SHIM_STRINGS_H\n'
                 'int strcasecmp(const char *a, const char *b);\n#endif\n',
    "limits.h": '#ifndef SHIM_LIMITS_H\n#define SHIM_LIMITS_H\n'
                '#define PATH_MAX 256\n#define INT_MAX 0x7fffffff\n#define INT_MIN (-INT_MAX-1)\n'
                '#define LONG_MAX 0x7fffffffffffffffL\n#define ULONG_MAX 0xffffffffffffffffUL\n'
                '#define CHAR_BIT 8\n#endif\n',
    "pwd.h": '#ifndef SHIM_PWD_H\n#define SHIM_PWD_H\n#include <sys/types.h>\n'
             'struct passwd { char *pw_name; };\n'
             'static inline struct passwd *getpwuid(uid_t u) { (void)u; return 0; }\n#endif\n',
    "grp.h": '#ifndef SHIM_GRP_H\n#define SHIM_GRP_H\n#include <sys/types.h>\n'
             'struct group { char *gr_name; };\n'
             'static inline struct group *getgrgid(gid_t g) { (void)g; return 0; }\n#endif\n',
    "locale.h": '#ifndef SHIM_LOCALE_H\n#define SHIM_LOCALE_H\n#define LC_ALL 0\n#define LC_CTYPE 1\n'
                '#define LC_COLLATE 2\n#define LC_TIME 3\n'
                'static inline char *setlocale(int c, const char *l) { (void)c; (void)l; return (char *)"C"; }\n#endif\n',
    "langinfo.h": '#ifndef SHIM_LANGINFO_H\n#define SHIM_LANGINFO_H\n#define CODESET 1\n'
                  'static inline char *nl_langinfo(int id) { (void)id; return (char *)"ASCII"; }\n#endif\n',
    "wchar.h": '#ifndef SHIM_WCHAR_H\n#define SHIM_WCHAR_H\n#include <stddef.h>\n'
               'typedef int wchar_t_shim;\ntypedef unsigned int wint_t;\n'
               'size_t mbstowcs(void *dst, const char *src, size_t n);\n#endif\n',
    "wctype.h": '#ifndef SHIM_WCTYPE_H\n#define SHIM_WCTYPE_H\n'
                'static inline int iswprint(int c) { return c >= 32 && c < 127; }\n#endif\n',
    "sys/time.h": '#ifndef SHIM_SYS_TIME_H\n#define SHIM_SYS_TIME_H\n#include <time.h>\n#endif\n',
    "time.h": '#ifndef SHIM_TIME_H\n#define SHIM_TIME_H\n#include <stddef.h>\n#include <stdint.h>\n'
              'typedef int64_t time_t;\n'
              'struct tm { int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst; };\n'
              'static inline time_t time(time_t *t) { if (t) { *t = 0; } return 0; }\n'
              'static inline struct tm *localtime(const time_t *t) { (void)t; static struct tm z; return &z; }\n'
              'static inline size_t strftime(char *b, size_t m, const char *f, const struct tm *tm) { (void)f; (void)tm; if (m) { b[0] = 0; } return 0; }\n#endif\n',
    "stdio.h": '#ifndef SHIM_STDIO_H\n#define SHIM_STDIO_H\n#include "libc.h"\n#include <stdarg.h>\n'
               'int sprintf(char *buf, const char *fmt, ...);\n'
               'int fputc(int c, FILE *stream);\nint putc(int c, FILE *stream);\n#endif\n',
    "unistd.h": '#ifndef SHIM_UNISTD_H\n#define SHIM_UNISTD_H\n#include <sys/types.h>\n'
                '#define STDIN_FILENO 0\n#define STDOUT_FILENO 1\n#define STDERR_FILENO 2\n'
                '#define SEEK_SET 0\n#define SEEK_CUR 1\n#define SEEK_END 2\n'
                'char *getcwd(char *buf, size_t size);\n'
                'int chdir(const char *path);\n'
                'ssize_t readlink(const char *path, char *buf, size_t len);\n'
                'int isatty(int fd);\n#endif\n',
}

NATIVE_EXTRA_HEADERS = {
    "dirent.h": '#ifndef SHIM_DIRENT_H\n#define SHIM_DIRENT_H\n#include <stdint.h>\n'
                '#define DT_UNKNOWN 0\n#define DT_DIR 4\n#define DT_REG 8\n#define DT_LNK 10\n'
                'struct dirent { uint64_t d_ino; unsigned char d_type; char d_name[256]; };\n'
                'typedef struct uos_dir DIR;\n'
                'DIR *opendir(const char *path);\nstruct dirent *readdir(DIR *dir);\nint closedir(DIR *dir);\n#endif\n',
    "sys/types.h": '#ifndef SHIM_TYPES_H\n#define SHIM_TYPES_H\n#include <stddef.h>\n#include <stdint.h>\n'
                   'typedef long ssize_t;\ntypedef int64_t off_t;\ntypedef uint32_t mode_t;\n'
                   'typedef uint32_t uid_t;\ntypedef uint32_t gid_t;\ntypedef uint64_t dev_t;\n'
                   'typedef uint64_t ino_t;\ntypedef unsigned long u_long;\ntypedef unsigned short u_short;\ntypedef unsigned int u_int;\n#endif\n',
    "sys/stat.h": '#ifndef SHIM_STAT_H\n#define SHIM_STAT_H\n#include <sys/types.h>\n#include <time.h>\n'
                  'struct stat { mode_t st_mode; off_t st_size; uint64_t st_ino, st_nlink, st_ctime, st_mtime; uint32_t st_uid, st_gid; dev_t st_dev; time_t st_atime; };\n'
                  '#define S_IFMT 0170000\n#define S_IFREG 0100000\n#define S_IFDIR 0040000\n#define S_IFLNK 0120000\n'
                  '#define S_IFCHR 0020000\n#define S_IFBLK 0060000\n#define S_IFSOCK 0140000\n#define S_IFIFO 0010000\n'
                  '#define S_ISREG(m) (((m)&S_IFMT)==S_IFREG)\n#define S_ISDIR(m) (((m)&S_IFMT)==S_IFDIR)\n'
                  '#define S_ISLNK(m) (((m)&S_IFMT)==S_IFLNK)\n#define S_ISCHR(m) (((m)&S_IFMT)==S_IFCHR)\n'
                  '#define S_ISBLK(m) (((m)&S_IFMT)==S_IFBLK)\n#define S_ISSOCK(m) (((m)&S_IFMT)==S_IFSOCK)\n'
                  '#define S_ISFIFO(m) (((m)&S_IFMT)==S_IFIFO)\n'
                  '#define S_IXUSR 0100\n#define S_IXGRP 0010\n#define S_IXOTH 0001\n'
                  '#define S_ISUID 04000\n#define S_ISGID 02000\n#define S_ISVTX 01000\n'
                  '#define S_IRUSR 0400\n#define S_IWUSR 0200\n#define S_IRGRP 0040\n#define S_IWGRP 0020\n#define S_IROTH 0004\n#define S_IWOTH 0002\n'
                  'int stat(const char *path, struct stat *st);\nint lstat(const char *path, struct stat *st);\n#endif\n',
    "ctype.h": '#include "libc.h"\n',
    "string.h": '#include "libc.h"\nint strcoll(const char *a, const char *b);\n',
    "stdlib.h": '#include "libc.h"\n',
    "time.h": TARGET_SHIM_HEADERS["time.h"],
}

TARGET_COMPAT_ARM_H = r'''
#ifndef TREE_COMPAT_ARM_H
#define TREE_COMPAT_ARM_H
#include "libc.h"
#include <dirent.h>
#include <stdarg.h>
#include <stdint.h>
#include <sys/types.h>
#define stat posix_stat_raw
#define lstat posix_lstat_raw
#include <sys/stat.h>
#undef stat
#undef lstat
#include <time.h>
static inline struct tm *localtime(const time_t *t) { (void)t; static struct tm z; return &z; }
static inline int isatty(int fd) { (void)fd; return 0; }
typedef uint64_t dev_t;
typedef uint64_t ino_t;
typedef unsigned long u_long;
typedef unsigned short u_short;
typedef unsigned int u_int;
struct tree_stat {
    mode_t st_mode;
    off_t st_size;
    uint64_t st_ino, st_nlink, st_ctime, st_mtime;
    uint32_t st_uid, st_gid;
    dev_t st_dev;
    int64_t st_atime;
};
int tree_stat(const char *path, struct tree_stat *st);
int tree_lstat(const char *path, struct tree_stat *st);
#define stat tree_stat
#define lstat tree_lstat
#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif
#undef bool
#define bool tree_bool
#ifndef S_IFSOCK
#define S_IFSOCK 0140000
#endif
#ifndef S_IFIFO
#define S_IFIFO 0010000
#endif
#ifndef S_ISSOCK
#define S_ISSOCK(m) (((m)&S_IFMT)==S_IFSOCK)
#endif
#ifndef S_ISFIFO
#define S_ISFIFO(m) (((m)&S_IFMT)==S_IFIFO)
#endif
#ifndef S_IXUSR
#define S_IXUSR 0100
#define S_IXGRP 0010
#define S_IXOTH 0001
#define S_ISUID 04000
#define S_ISGID 02000
#define S_ISVTX 01000
#define S_IRUSR 0400
#define S_IWUSR 0200
#define S_IRGRP 0040
#define S_IWGRP 0020
#define S_IROTH 0004
#define S_IWOTH 0002
#endif
int sprintf(char *buf, const char *fmt, ...);
int fputc(int c, FILE *stream);
int putc(int c, FILE *stream);
int strcoll(const char *a, const char *b);
int strcasecmp(const char *a, const char *b);
char *getcwd(char *buf, size_t size);
int chdir(const char *path);
#endif
'''

TARGET_SUPPORT_C = r'''
#include "user.h"
#include "libc.h"
#include <dirent.h>
#include <stdarg.h>
#ifdef OUROS_POSIX_TARGET
#include <sys/stat.h>
#include <unistd.h>
struct tree_stat {
    mode_t st_mode;
    off_t st_size;
    uint64_t st_ino, st_nlink, st_ctime, st_mtime;
    uint32_t st_uid, st_gid;
    uint64_t st_dev;
    int64_t st_atime;
};
static int tree_stat_fill(const char *path, struct tree_stat *out, int follow)
{
    struct stat st;
    int rc = follow ? stat(path, &st) : lstat(path, &st);
    if (rc < 0) { return rc; }
    memset(out, 0, sizeof(*out));
    out->st_mode = st.st_mode;
    out->st_size = st.st_size;
    out->st_ino = st.st_ino;
    out->st_nlink = st.st_nlink;
    out->st_ctime = st.st_ctime;
    out->st_mtime = st.st_mtime;
    out->st_uid = st.st_uid;
    out->st_gid = st.st_gid;
    out->st_dev = 1;
    out->st_atime = (int64_t)st.st_mtime;
    return 0;
}
int tree_stat(const char *path, struct tree_stat *out) { return tree_stat_fill(path, out, 1); }
int tree_lstat(const char *path, struct tree_stat *out) { return tree_stat_fill(path, out, 0); }
#else
#include <sys/stat.h>
int isatty(int fd) { (void)fd; return 0; }
#endif

int strcasecmp(const char *a, const char *b)
{
    while (*a && *b) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) { return ca - cb; }
        ++a; ++b;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

int strcoll(const char *a, const char *b) { return strcmp(a, b); }

size_t mbstowcs(void *dst, const char *src, size_t n)
{
    int *out = dst;
    size_t i = 0;
    for (; src[i] && (!out || i < n); ++i) {
        if (out) { out[i] = (unsigned char)src[i]; }
    }
    if (out && i < n) { out[i] = 0; }
    return i;
}

int sprintf(char *buf, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, 4096, fmt, args);
    va_end(args);
    return n;
}

int fputc(int c, FILE *stream)
{
    unsigned char ch = (unsigned char)c;
    if (stream == stdout) { return putchar(ch); }
    return fwrite(&ch, 1, 1, stream) == 1 ? ch : EOF;
}

int putc(int c, FILE *stream) { return fputc(c, stream); }

char *getcwd(char *buf, size_t size)
{
    if (!buf || !size || uos_getcwd(buf, size) < 0) { return NULL; }
    return buf;
}

int chdir(const char *path)
{
    return path && uos_chdir(path) >= 0 ? 0 : -1;
}

#ifndef OUROS_POSIX_TARGET
ssize_t readlink(const char *path, char *buf, size_t len) { (void)path; (void)buf; (void)len; return -1; }
int stat(const char *path, struct stat *st)
{
    struct uos_entry entry;
    if (!path || !st || uos_stat(path, &entry) < 0) { return -1; }
    memset(st, 0, sizeof(*st));
    st->st_mode = entry.type == UOS_DIRECTORY ? S_IFDIR | 0755 : S_IFREG | 0644;
    st->st_size = (off_t)entry.bytes;
    return 0;
}
int lstat(const char *path, struct stat *st) { return stat(path, st); }

struct uos_dir {
    char path[256];
    unsigned index;
    struct dirent current;
};
DIR *opendir(const char *path)
{
    struct uos_entry info;
    if (!path || uos_stat(path, &info) < 0 || info.type != UOS_DIRECTORY) { return NULL; }
    size_t len = strlen(path);
    if (!len || len >= 256) { return NULL; }
    DIR *dir = calloc(1, sizeof(*dir));
    if (!dir) { return NULL; }
    memcpy(dir->path, path, len + 1);
    while (len > 1 && dir->path[len - 1] == '/') { dir->path[--len] = 0; }
    return dir;
}
struct dirent *readdir(DIR *dir)
{
    if (!dir) { return NULL; }
    struct uos_entry entry;
    int64_t status = uos_readdir(dir->path, dir->index, &entry);
    if (status <= 0) { return NULL; }
    ++dir->index;
    dir->current.d_ino = dir->index;
    dir->current.d_type = entry.type == UOS_DIRECTORY ? DT_DIR : entry.type == UOS_FILE ? DT_REG : DT_UNKNOWN;
    size_t n = strnlen(entry.name, sizeof(dir->current.d_name) - 1);
    memcpy(dir->current.d_name, entry.name, n);
    dir->current.d_name[n] = 0;
    return &dir->current;
}
int closedir(DIR *dir) { free(dir); return 0; }

extern int tree_upstream_main(int argc, char **argv);
int app_main(void)
{
    static char storage[8][128];
    static char *argv[9];
    int64_t argc = uos_argc();
    if (argc < 0) { argc = 0; }
    if (argc > 8) { argc = 8; }
    for (int i = 0; i < argc; ++i) {
        if (uos_arg((unsigned)i, storage[i], sizeof(storage[i])) < 0) { storage[i][0] = 0; }
        argv[i] = storage[i];
    }
    argv[argc] = NULL;
    return tree_upstream_main((int)argc, argv);
}
#endif
'''


def obtain_upstream(cache, out_dir):
    if not cache.exists():
        if os.environ.get("OUROS_OFFLINE") == "1":
            raise ValueError(f"Offline tree dependency missing: {cache}")
        cache.parent.mkdir(parents=True, exist_ok=True)
        with urllib.request.urlopen(UPSTREAM_URL, timeout=45) as resp:
            data = resp.read(256 * 1024)
        if hashlib.sha256(data).hexdigest() != UPSTREAM_SHA256:
            raise ValueError("Upstream tree archive checksum mismatch")
        cache.write_bytes(data)
    if hashlib.sha256(cache.read_bytes()).hexdigest() != UPSTREAM_SHA256:
        raise ValueError("Cached tree archive checksum mismatch")
    out_dir.mkdir(parents=True, exist_ok=True)
    with tarfile.open(cache, "r:gz") as archive:
        for name in (*CORE_SOURCES, "tree.h", "LICENSE"):
            member = archive.getmember(f"tree-{VERSION}/{name}")
            if not member.isfile():
                raise ValueError(f"Expected regular file in tree archive: {name}")
            with archive.extractfile(member) as stream:
                (out_dir / name).write_bytes(stream.read())
    return out_dir


def build_host(src_dir, work, host_cc):
    shim = work / "host-shim"
    shim.mkdir(parents=True, exist_ok=True)
    for name, body in HOST_SHIM_HEADERS.items():
        (shim / name).write_text(body, encoding="ascii")
    compat = shim / "host_compat.h"
    compat.write_text(HOST_COMPAT_H, encoding="ascii")
    adapter = work / "host-adapter.c"
    adapter.write_text(HOST_ADAPTER_C, encoding="ascii")
    stubs = work / "stubs.c"
    stubs.write_text(STUBS_C, encoding="ascii")
    exe = work / "tree-host.exe"
    cmd = [str(host_cc), "-std=c11", "-O2", "-include", str(compat),
           "-I", str(src_dir), "-I", str(shim), "-D_FILE_OFFSET_BITS=64",
           *(str(src_dir / name) for name in CORE_SOURCES),
           str(stubs), str(adapter), "-o", str(exe)]
    subprocess.run(cmd, check=True)
    return exe


def build_target(sdk, arch, cc, src_dir, work, output_elf):
    is_arm = arch == "aarch64"
    shim = work / f"shim-{arch}"
    shim.mkdir(parents=True, exist_ok=True)
    headers = dict(TARGET_SHIM_HEADERS)
    if not is_arm:
        headers.update(NATIVE_EXTRA_HEADERS)
    for name, body in headers.items():
        dest = shim / name
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_text(body, encoding="ascii")
    stubs = work / "stubs.c"
    stubs.write_text(STUBS_C, encoding="ascii")
    support = work / f"support-{arch}.c"
    support.write_text(TARGET_SUPPORT_C, encoding="ascii")
    sources = [*(src_dir / name for name in CORE_SOURCES), stubs]
    if is_arm:
        (shim / "tree_compat_arm.h").write_text(TARGET_COMPAT_ARM_H, encoding="ascii")
        wrapped = []
        for src_file in sources:
            wrapper = work / f"arm_wrap_{src_file.name}"
            wrapper.write_text(f'#include "tree_compat_arm.h"\n#include "{src_file.name}"\n', encoding="ascii")
            wrapped.append(wrapper)
        sources = wrapped
    else:
        wrapped = []
        for src_file in sources:
            wrapper = work / f"{arch}_wrap_{src_file.name}"
            wrapper.write_text(f'#include "libc.h"\n#ifndef TRUE\n#define TRUE 1\n#define FALSE 0\n#endif\n#undef bool\n#define bool tree_bool\n#include "{src_file.name}"\n', encoding="ascii")
            wrapped.append(wrapper)
        sources = wrapped
    argv = [sys.executable, str(sdk / "build.py"), "--target", arch, "--cc", str(cc), "--size"]
    if is_arm:
        argv.append("--posix")
    else:
        argv += ["-D", "main=tree_upstream_main"]
    argv += ["-I", str(src_dir), "-I", str(shim),
             "-D", "NO_STRERROR", "-D", "OUROS_POSIX_TARGET=1" if is_arm else "OUROS_NATIVE_TARGET=1",
             "-o", str(output_elf),
             *(str(s) for s in sources),
             str(support)]
    subprocess.run(argv, check=True)
    return output_elf


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk", type=Path, required=True)
    parser.add_argument("--arm-gcc", type=Path, required=True)
    parser.add_argument("--clang", type=Path, required=True)
    parser.add_argument("--host-cc", type=Path, required=True)
    parser.add_argument("--cache", type=Path, default=ROOT / "tests/fixtures/tree/tree-1.8.0.tar.gz")
    parser.add_argument("--output", type=Path, default=ROOT / "build/tree-port")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output) as raw:
        work = Path(raw)
        src = obtain_upstream(args.cache, work / "src")
        host_exe = build_host(src, work, args.host_cc.resolve())
        print(f"Built host reference: {host_exe.stat().st_size} bytes")
        for arch in ("aarch64", "riscv64", "x86_64"):
            cc = args.arm_gcc.resolve() if arch == "aarch64" else args.clang.resolve()
            out = args.output / f"TREE-{arch}.ELF"
            build_target(args.sdk.resolve(), arch, cc, src, work, out)
            print(f"Built {arch}: {out} ({out.stat().st_size} bytes)")


if __name__ == "__main__":
    main()
