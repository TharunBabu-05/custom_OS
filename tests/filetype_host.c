/* file identification and strings (task 664), in file(1) and GNU strings style. */
#include "filetype.h"
#include <stdio.h>
#include <string.h>

static unsigned failed, total;
static void identify(const char *name, const void *data, size_t bytes, const char *want)
{
    char got[128];
    ft_identify(data, bytes, got, sizeof(got));
    ++total;
    if (strcmp(got, want)) {
        printf("FAIL %s: expected [%s], got [%s]\n", name, want, got);
        ++failed;
    }
}

static char output[256];
static size_t used;
static bool collect(void *context, const char *data, size_t bytes)
{
    (void)context;
    if (bytes > sizeof(output) - 1 - used) { return false; }
    memcpy(output + used, data, bytes);
    used += bytes;
    output[used] = 0;
    return true;
}

int main(void)
{
    unsigned char b[600];
    memset(b, 0, sizeof(b));
    memcpy(b, "\177ELF\2\1\1", 7);
    b[16] = 2;
    b[18] = 0xb7;
    identify("elf64", b, 64, "ELF 64-bit LSB executable, ARM aarch64");
    memset(b, 0, sizeof(b));
    memcpy(b, "\177ELF\1\2\1", 7);
    b[17] = 1;
    b[19] = 0xf3;
    identify("elf32 msb", b, 52, "ELF 32-bit MSB relocatable, UCB RISC-V");
    memset(b, 0, sizeof(b));
    memcpy(b, "\211PNG\r\n\032\n\0\0\0\rIHDR\0\0\2\200\0\0\1\340", 24);
    identify("png", b, 33, "PNG image data, 640 x 480");
    identify("jpeg", "\377\330\377\340", 4, "JPEG image data");
    identify("gif", "GIF89a\012\0\024\0", 10, "GIF image data, version 89a, 10 x 20");
    memset(b, 0, sizeof(b));
    memcpy(b, "BM", 2);
    b[14] = 40;
    b[18] = 3;
    b[22] = 2;
    b[28] = 24;
    identify("bmp", b, 54, "PC bitmap, 3 x 2 x 24");
    identify("gzip", "\037\213\010\0", 4, "gzip compressed data");
    identify("zip", "PK\003\004\024", 5, "Zip archive data");
    memset(b, 0, sizeof(b));
    memcpy(b + 257, "ustar", 5);
    identify("tar", b, 512, "POSIX tar archive");
    identify("pdf", "%PDF-1.7\n", 9, "PDF document, version 1.7");
    identify("wav", "RIFF\044\0\0\0WAVEfmt ", 16, "RIFF (little-endian) data, WAVE audio");
    identify("xz", "\3757zXZ\0\0", 7, "XZ compressed data");
    identify("bzip2", "BZh91AY", 7, "bzip2 compressed data, block size = 900k");
    identify("zstd", "\050\265\057\375\0", 5, "Zstandard compressed data");
    identify("7z", "7z\274\257\047\034\0", 7, "7-zip archive data");
    identify("wasm", "\0asm\1\0\0\0", 8, "WebAssembly (wasm) binary module");
    identify("ar", "!<arch>\nx", 9, "current ar archive");
    identify("cpio", "07070100000001", 14, "ASCII cpio archive (SVR4 with no CRC)");
    identify("dtb", "\320\015\376\355\0\0", 6, "Device Tree Blob");
    identify("sqlite", "SQLite format 3\0\020\0", 18, "SQLite 3.x database");
    identify("package", "OUROSRP2....", 12, "OurOS package, format 2");
    identify("index", "OUROSIX2", 8, "OurOS package index");
    identify("mz", "MZ\220\0", 4, "MS-DOS executable");
    identify("utf16", "\377\376h\0i\0", 6, "Unicode text, UTF-16, little-endian");
    memset(b, 0xf6, 512);
    b[510] = 0x55;
    b[511] = 0xaa;
    identify("mbr", b, 512, "DOS/MBR boot sector");
    identify("ascii", "hello\n", 6, "ASCII text");
    identify("utf8", "h\303\251llo\n", 7, "UTF-8 Unicode text");
    identify("crlf", "a\r\nb\r\n", 6, "ASCII text, with CRLF line terminators");
    identify("script", "#!/bin/sh\necho hi\n", 18, "a /bin/sh script, ASCII text");
    identify("data", "\001\002\003", 3, "data");
    identify("bad utf8", "ab\300\200", 4, "data");
    identify("empty", "", 0, "empty");

    static const unsigned char text[] = "ab\0hello\0xy\0world!!\n";
    struct ft_strings s;
    ft_strings_init(&s, 4, 0);
    bool ok = ft_strings_feed(&s, text, 6, collect, NULL) &&
        ft_strings_feed(&s, text + 6, sizeof(text) - 7, collect, NULL) && ft_strings_end(&s, collect, NULL);
    ++total;
    if (!ok || strcmp(output, "hello\nworld!!\n")) { printf("FAIL strings: [%s]\n", output), ++failed; }
    used = 0;
    ft_strings_init(&s, 4, 'd');
    ok = ft_strings_feed(&s, text, sizeof(text) - 1, collect, NULL) && ft_strings_end(&s, collect, NULL);
    ++total;
    if (!ok || strcmp(output, "      3 hello\n     12 world!!\n")) {
        printf("FAIL strings -t d: [%s]\n", output), ++failed;
    }
    used = 0;
    ft_strings_init(&s, 4, 'x');
    ok = ft_strings_feed(&s, text, sizeof(text) - 1, collect, NULL) && ft_strings_end(&s, collect, NULL);
    ++total;
    if (!ok || strcmp(output, "      3 hello\n      c world!!\n")) {
        printf("FAIL strings -t x: [%s]\n", output), ++failed;
    }
    if (failed) {
        printf("%u of %u cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u file identification and strings cases.\n", total);
    return 0;
}
