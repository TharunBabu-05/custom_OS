#include "host_assert.h"
#include <stdio.h>
#include <string.h>
#include "usb_bot.h"
struct mock {
    unsigned stage, commands, reads, mode, tur, writes, flushes, modes;
    uint32_t tag, length, lba;
    unsigned char opcode, cdb[16], saved[BLOCK_BATCH_SECTORS * 512];
};
static uint32_t le(const unsigned char *p)
{ return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void putle(unsigned char *p, uint32_t x)
{
    for (unsigned i = 0; i < 4; ++i) { p[i] = (unsigned char)(x >> (i * 8)); }
}
static void putbe(unsigned char *p, uint32_t x)
{
    for (unsigned i = 0; i < 4; ++i) { p[i] = (unsigned char)(x >> (24 - i * 8)); }
}
static enum block_result transport(void *context, bool input, void *buffer, unsigned length, unsigned *actual)
{
    struct mock *m = context;
    unsigned char *p = buffer;
    *actual = length;
    if (!m->stage) {
        assert(!input && length == 31 && le(p) == 0x43425355);
        assert(!p[13] && !(p[14] & 0xe0));
        m->tag = le(p + 4);
        m->length = le(p + 8);
        m->opcode = p[15];
        assert(m->tag == m->commands + 1);
        ++m->commands;
        assert(
            m->opcode == 0 || m->opcode == 3 || m->opcode == 0x12 || m->opcode == 0x1a || m->opcode == 0x5a ||
            m->opcode == 0x25 || m->opcode == 0x28 || m->opcode == 0x2a || m->opcode == 0x35);
        assert(p[12] == (m->length && m->opcode != 0x2a ? 0x80 : 0));
        assert(
            p[14] ==
            ((m->opcode == 0x25 || m->opcode == 0x28 || m->opcode == 0x2a || m->opcode == 0x35 || m->opcode == 0x5a)
                 ? 10
                 : 6));
        if (m->opcode == 0x35) {
            ++m->flushes;
            for (unsigned i = 1; i < 10; ++i) { assert(!p[15 + i]); }
        }
        memcpy(m->cdb, p + 15, p[14]);
        if (m->opcode == 0) { ++m->tur; }
        m->stage = m->length ? 1 : 2;
        if (m->mode == 1 && m->opcode == 0x28) { return BLOCK_TIMEOUT; }
        if (m->mode == 2 && m->opcode == 0x28) { *actual = 30; }
        if ((m->mode == 46 && m->opcode == 0x1a) || (m->mode == 50 && m->opcode == 3)) { return BLOCK_TIMEOUT; }
        return BLOCK_OK;
    }
    if (m->stage == 1 && m->opcode == 0x2a) {
        assert(!input && m->cdb[7] == 0 && m->cdb[8] >= 1 && m->cdb[8] <= BLOCK_BATCH_SECTORS);
        assert(length == 512u * m->cdb[8]);
        ++m->writes;
        memcpy(m->saved, p, length);
        m->stage = 2;
        if (m->mode == 20) { return BLOCK_TIMEOUT; }
        if (m->mode == 21) { *actual = 511; }
        return BLOCK_OK;
    }
    assert(input);
    if (m->stage == 1) {
        assert(length == m->length);
        memset(p, 0, length);
        m->stage = 2;
        switch (m->opcode) {
            case 0x12:
                assert(length == 36 && m->cdb[4] == 36);
                memcpy(p + 8, "VENDOR!\033", 8);
                memcpy(p + 16, "Test USB storage", 16);
                break;
            case 3:
                assert(length == 18);
                p[0] = 0x70;
                p[2] = 6;
                p[7] = 10;
                p[12] = 0x29;
                if (m->mode == 17) { p[12] = 0x28; }
                if (m->mode >= 30) {
                    p[2] = 5;
                    p[12] = m->mode == 48 ? 0x24 : 0x20;
                    if (m->mode == 40) {
                        p[0] = 0x72;
                        p[1] = 5;
                        p[2] = 0x20;
                        p[7] = 0;
                        *actual = 8;
                    }
                    if (m->mode == 41) { p[0] = 0; }
                    if (m->mode == 42) { p[2] = 3; }
                    if (m->mode == 43) { p[12] = 0x21; }
                    if (m->mode == 44) { p[13] = 1; }
                    if (m->mode == 51) { p[7] = 0; }
                    if (m->mode == 55) { p[0] = 0x71; }
                }
                break;
            case 0x1a:
            case 0x5a: {
                bool ten = m->opcode == 0x5a;
                unsigned header = ten ? 8 : 4;
                assert(
                    (length == 64 || length == 192) && (m->cdb[1] == 0 || m->cdb[1] == 8) &&
                    (m->cdb[2] == 8 || m->cdb[2] == 0x3f) && m->cdb[3] == 0 && m->cdb[ten ? 8 : 4] == length);
                ++m->modes;
                unsigned at = header + (m->mode == 38 ? 8 : 0);
                p[ten ? 1 : 0] = (unsigned char)(at + 20 - (ten ? 2 : 1));
                p[ten ? 7 : 3] = (unsigned char)(at - header);
                p[at] = 8;
                p[at + 1] = 18;
                if (m->mode == 31 || (m->mode == 47 && m->modes > 1)) { p[at + 2] = 4; }
                if (m->mode == 32) { p[ten ? 1 : 0] = (unsigned char)(header - (ten ? 2 : 1)); }
                if (m->mode == 33) { p[0] = 22; }
                if (m->mode == 34) { p[2] = 0x80; }
                if (m->mode == 35) { p[at] = 0x0a; }
                if (m->mode == 36) { p[at] |= 0x40; }
                if (m->mode == 37) { p[at + 1] = 64; }
                if (m->mode == 39) { p[3] = 1; }
                if (m->mode == 49) { *actual = 3; }
                if (m->mode == 52) { *actual = 24; }
                if (m->mode == 53) { p[0] = 64; }
                if (m->mode == 54) { p[at] |= 0x80; }
                break;
            }
            case 0x25:
                assert(length == 8);
                putbe(p, m->mode == 10 ? UINT32_MAX : 1023);
                putbe(p + 4, m->mode == 11 ? 4096 : 512);
                break;
            case 0x28:
                assert(
                    m->cdb[7] == 0 && m->cdb[8] > 0 && m->cdb[8] <= BLOCK_BATCH_SECTORS && length == m->cdb[8] * 512u);
                m->lba = (uint32_t)m->cdb[2] << 24 | (uint32_t)m->cdb[3] << 16 | (uint32_t)m->cdb[4] << 8 | m->cdb[5];
                assert(m->lba + m->cdb[8] <= 1024);
                ++m->reads;
                for (unsigned i = 0; i < length; ++i) { p[i] = (unsigned char)(m->lba + i / 512 + i % 512); }
                if (m->writes) { memcpy(p, m->saved, 512); }
                if (m->mode == 3 || m->mode == 4) { *actual = 256; }
                if ((m->mode == 15 && m->reads == 1) || m->mode == 16 || m->mode == 17) { *actual = 0; }
                break;
            default: assert(0);
        }
        return BLOCK_OK;
    }
    assert(m->stage == 2 && length == 13);
    m->stage = 0;
    memset(p, 0, length);
    putle(p, 0x53425355);
    putle(p + 4, m->tag);
    if (m->mode == 12 && m->opcode == 0 && m->tur == 1) { p[12] = 1; }
    if (m->opcode == 0x28) {
        if (m->mode == 3) { putle(p + 8, 256); }
        if (m->mode == 5) { p[0] ^= 1; }
        if (m->mode == 6) { putle(p + 4, m->tag + 1); }
        if (m->mode == 7) { putle(p + 8, 513); }
        if (m->mode == 8) { p[12] = 2; }
        if (m->mode == 9) { p[12] = 1; }
        if (m->mode == 13) { *actual = 12; }
        if (m->mode == 14) { p[12] = 3; }
        if ((m->mode == 15 && m->reads == 1) || m->mode == 16 || m->mode == 17) {
            putle(p + 8, m->length);
            p[12] = 1;
        }
    }
    if (m->opcode == 0x2a) {
        if (m->mode == 22) { p[0] ^= 1; }
        if (m->mode == 23) { putle(p + 4, m->tag + 1); }
        if (m->mode == 24) { putle(p + 8, 1); }
        if (m->mode == 25) { p[12] = 1; }
        if (m->mode == 26) { p[12] = 2; }
    }
    if (m->opcode == 0x35 && m->mode == 27) { p[12] = 1; }
    if (m->opcode == 0x35 && ((m->mode == 18 && m->flushes == 1) || m->mode == 28)) { p[12] = 1; }
    if (m->opcode == 0x35 && m->mode >= 30) { p[12] = 1; }
    if (m->opcode == 3 && m->mode == 40) { putle(p + 8, 10); }
    if (m->opcode == 0x1a || m->opcode == 0x5a) {
        if (m->mode == 45) { p[12] = 1; }
        if (m->mode == 49) { putle(p + 8, 61); }
        if (m->mode == 52) { putle(p + 8, 40); }
    }
    return BLOCK_OK;
}
int main(void)
{
    static _Alignas(
        BLOCK_CACHE_PAGE_BYTES) unsigned char block_arena[BLOCK_CACHE_BACKING_PAGES * BLOCK_CACHE_PAGE_BYTES];
    assert(
        !block_cache_init(block_arena + 1, sizeof(block_arena)) && block_cache_init(block_arena, sizeof(block_arena)));
    struct usb_bot bot;
    struct block_device device;
    unsigned char sector[512];
    assert(!usb_bot_attach(NULL, NULL, NULL));
    for (unsigned mode = 15; mode <= 17; ++mode) {
        struct mock m = {.mode = mode};
        struct usb_bot_io io = {.transfer = transport, .context = &m};
        assert(usb_bot_attach(&bot, &io, &device));
        assert(usb_bot_read(&bot, 12, sector) == (mode == 15 ? BLOCK_OK : BLOCK_IO));
        assert(m.reads == (mode == 17 ? 1u : 2u) && bot.ready == (mode == 15));
        if (mode == 15) { assert(sector[0] == 12 && sector[511] == 11); }
    }
    for (unsigned mode = 0; mode < 3; ++mode) {
        struct mock m = {.mode = mode == 2 ? 28u : 18u};
        struct usb_bot_io io = {.transfer = transport, .context = &m};
        assert(usb_bot_attach(&bot, &io, &device));
        if (mode == 1) { assert(usb_bot_write(&bot, 12, sector) == BLOCK_OK); }
        assert(usb_bot_flush(&bot) == (mode == 0 ? BLOCK_OK : BLOCK_IO));
        assert(m.flushes == (mode == 1 ? 1u : 2u) && bot.ready == (mode == 0));
    }
    for (unsigned mode = 0; mode <= 14; ++mode) {
        struct mock m = {.mode = mode};
        struct usb_bot_io io = {.transfer = transport, .context = &m};
        bool ok = usb_bot_attach(&bot, &io, &device);
        if (mode == 10 || mode == 11) {
            assert(!ok && !bot.ready && bot.error == BLOCK_UNSUPPORTED);
            continue;
        }
        assert(ok && bot.ready && device.capacity_known && device.sectors == 1024);
        assert(!strcmp(bot.vendor, "VENDOR!.") && !strcmp(bot.product, "Test USB storage"));
        if (mode == 12) { assert(m.tur == 2 && bot.sense_key == 6 && bot.asc == 0x29); }
        unsigned before = m.commands;
        assert(block_read(&device, 1024, sector) == BLOCK_RANGE);
        assert(block_read(&device, 0, NULL) == BLOCK_ARGUMENT && m.commands == before);
        enum block_result r = block_read(&device, 1023, sector);
        if (mode == 0 || mode == 12) {
            assert(r == BLOCK_OK && m.lba == 1023 && bot.ready);
            for (unsigned i = 0; i < 512; ++i) { assert(sector[i] == (unsigned char)(1023 + i)); }
            for (unsigned i = 0; i < 600; ++i) { assert(block_read(&device, i, sector) == BLOCK_OK); }
            assert(m.reads == 601);
        } else {
            assert(r == (mode == 1 ? BLOCK_TIMEOUT : BLOCK_IO) && !bot.ready);
            before = m.commands;
            assert(block_read(&device, 0, sector) == BLOCK_NOT_READY && m.commands == before);
        }
    }
    puts(
        "PASS: BOT read framing/opcode allowlist, SCSI identity/capacity/sense retry, read bounds, 601 reads, malformed/short CSW, tag/residue/status failures and no reuse after I/O errors");
    {
        struct mock m = {0};
        struct usb_bot_io io = {.transfer = transport, .context = &m};
        assert(usb_bot_attach(&bot, &io, &device));
        device.cached = true;
        block_cache_reset();
        assert(block_read_window(&device, 100, sector, 3) == BLOCK_OK && m.reads == 1 && sector[0] == 100);
        assert(block_read(&device, 101, sector) == BLOCK_OK && m.reads == 1 && sector[0] == 101);
        assert(block_read(&device, 102, sector) == BLOCK_OK && m.reads == 1 && sector[0] == 102);
        struct block_cache_stats stats = block_cache_stats();
        assert(stats.read_ahead_batches == 1 && stats.read_ahead_sectors == 2 && stats.pages == 1 && stats.valid == 3);
        assert(block_read_window(&device, 1023, sector, 3) == BLOCK_OK && m.reads == 2 && m.cdb[8] == 1);
        assert(usb_bot_read_batch(&bot, 1023, sector, 2) == BLOCK_RANGE && bot.ready && m.reads == 2);
        block_cache_invalidate(&device, 101, 2);
        assert(block_cache_stats().valid == 2 && block_cache_stats().pages == 2);
        assert(block_read(&device, 100, sector) == BLOCK_OK && m.reads == 2);
        assert(block_read(&device, 101, sector) == BLOCK_OK && m.reads == 3);
        block_cache_reset();
        m.mode = 3;
        assert(block_read_window(&device, 100, sector, 3) == BLOCK_IO && !block_cache_stats().valid);
        puts("PASS: bounded three-sector BOT read-ahead, cache hits, end-of-disk clamp and failed batch isolation");
    }
    {
        struct mock m = {.mode = 19};
        struct usb_bot_io io = {.transfer = transport, .context = &m};
        assert(usb_bot_attach(&bot, &io, &device));
        struct block_device reader = device;
        reader.cached = true;
        block_cache_reset();
        assert(block_read(&reader, 7, sector) == BLOCK_OK && m.reads == 1 && block_cache_stats().valid == 1);
        memset(sector, 0x3d, 512);
        assert(block_write(&device, 7, sector) == BLOCK_OK && block_cache_stats().valid == 0);
        assert(block_flush(&device) == BLOCK_OK);
        assert(block_read(&device, 7, sector) == BLOCK_OK && m.reads == 2 && !block_cache_stats().valid);
        assert(block_read(&reader, 7, sector) == BLOCK_OK && m.reads == 3 && sector[0] == 0x3d);
        assert(block_read(&reader, 7, sector) == BLOCK_OK && m.reads == 3);
    }
    {
        struct mock m = {0};
        struct usb_bot_io io = {.transfer = transport, .context = &m};
        assert(usb_bot_attach(&bot, &io, &device));
        block_cache_reset();
        assert(device.write_batch(&bot, 1023, sector, 2) == BLOCK_RANGE && !m.writes && bot.ready);
        struct block_cache_stats before = block_cache_stats();
        for (unsigned i = 0; i < 3; ++i) {
            memset(sector, (int)i + 1, 512);
            assert(block_stage_write(&device, 16 + i, sector) == BLOCK_OK && !m.writes);
        }
        memset(sector, 9, 512);
        assert(block_stage_write(&device, 17, sector) == BLOCK_OK && !m.writes);
        struct block_device reader = device;
        reader.cached = true;
        assert(block_read(&reader, 17, sector) == BLOCK_OK && block_cache_stats().valid);
        assert(block_flush(&device) == BLOCK_OK && m.writes == 1 && m.flushes == 1 && !block_cache_stats().valid);
        assert(m.saved[0] == 1 && m.saved[512] == 9 && m.saved[1024] == 3);
        struct block_cache_stats after = block_cache_stats();
        assert(after.write_batches == before.write_batches + 1 && after.write_sectors == before.write_sectors + 3);
        memset(sector, 23, 512);
        assert(block_stage_write(&device, 23, sector) == BLOCK_OK);
        memset(sector, 24, 512);
        assert(block_stage_write(&device, 24, sector) == BLOCK_OK);
        memset(sector, 25, 512);
        assert(block_stage_write(&device, 25, sector) == BLOCK_OK && m.writes == 1 && m.flushes == 1);
        after = block_cache_stats();
        assert(after.dirty_pages == 2 && after.dirty_sectors == 3);
        assert(block_flush(&reader) == BLOCK_NOT_READY && m.writes == 1 && m.flushes == 1);
        assert(block_flush(&device) == BLOCK_OK && m.writes == 2 && m.flushes == 2);
        assert(m.saved[0] == 23 && m.saved[512] == 24 && m.saved[1024] == 25);

        for (unsigned i = 0; i < BLOCK_WRITE_CACHE_PAGES; ++i) {
            memset(sector, 40 + (int)i, 512);
            assert(block_stage_write(&device, 40 + 16 * i, sector) == BLOCK_OK && m.writes == 2);
        }
        after = block_cache_stats();
        assert(after.dirty_pages == BLOCK_WRITE_CACHE_PAGES && after.peak_dirty_pages == BLOCK_WRITE_CACHE_PAGES);
        assert(block_stage_write(&device, 112, sector) == BLOCK_OK && m.writes == 3 && m.flushes == 2);
        assert(m.saved[0] == 40 && block_cache_stats().dirty_pages == BLOCK_WRITE_CACHE_PAGES);
        block_discard_staged(&reader);
        assert(block_cache_stats().dirty_pages == BLOCK_WRITE_CACHE_PAGES);
        block_discard_staged(&device);
        assert(block_flush(&device) == BLOCK_OK && m.writes == 3 && m.flushes == 3 && !block_cache_stats().dirty_pages);
        assert(block_stage_write(&device, 25, sector) == BLOCK_OK);
        assert(block_stage_write(&device, 48, sector) == BLOCK_OK);
        m.mode = 20;
        assert(
            block_flush(&device) == BLOCK_TIMEOUT && m.writes == 4 && m.flushes == 3 &&
            block_cache_stats().dirty_pages == 2);
        block_discard_staged(&device);
        assert(!block_cache_stats().dirty_pages && !block_cache_stats().dirty_sectors);
        puts(
            "PASS: dirty-page queue, cross-page USB batching, ordered eviction, ownership, cache invalidation and discard.");
    }
    for (unsigned mode = 19; mode <= 27; ++mode) {
        struct mock m = {.mode = mode};
        struct usb_bot_io io = {.transfer = transport, .context = &m};
        assert(usb_bot_attach(&bot, &io, &device));
        unsigned before = m.commands;
        assert(
            block_write(&device, 1024, sector) == BLOCK_RANGE && block_write(&device, 0, NULL) == BLOCK_ARGUMENT &&
            m.commands == before);
        for (unsigned i = 0; i < 512; ++i) { sector[i] = (unsigned char)(i ^ 0xa5); }
        enum block_result r = block_write(&device, 7, sector);
        if (mode == 19 || mode == 27) {
            assert(r == BLOCK_OK && m.writes == 1 && !memcmp(m.saved, sector, 512));
            unsigned char readback[512];
            assert(block_read(&device, 7, readback) == BLOCK_OK && !memcmp(readback, sector, 512));
            r = block_flush(&device);
            assert(r == (mode == 27 ? BLOCK_IO : BLOCK_OK) && m.flushes == 1);
        } else {
            assert(r == (mode == 20 ? BLOCK_TIMEOUT : BLOCK_IO));
        }
        if (mode != 19) {
            before = m.commands;
            assert(
                !bot.ready && block_write(&device, 7, sector) == BLOCK_NOT_READY &&
                block_flush(&device) == BLOCK_NOT_READY && m.commands == before);
        }
    }
    struct block_device read_only = device;
    read_only.write = NULL;
    unsigned before = bot.tag;
    assert(
        block_write(&read_only, 0, sector) == BLOCK_UNSUPPORTED && block_flush(&read_only) == BLOCK_UNSUPPORTED &&
        bot.tag == before);
    puts(
        "PASS: exact WRITE10 bulk-OUT direction/data, READ10 readback, synchronous CACHE10 with IMMED clear, bounds/readonly, short/tag/residue/check/phase errors and failed flush latch");
    for (unsigned mode = 30; mode <= 55; ++mode) {
        struct mock m = {.mode = mode};
        struct usb_bot_io io = {.transfer = transport, .context = &m};
        assert(usb_bot_attach(&bot, &io, &device));
        enum block_result r = block_flush(&device);
        bool accepted = mode == 30 || mode == 38 || mode == 40 || mode == 47 || mode == 48 || mode == 52 || mode == 54;
        assert(
            (r == BLOCK_OK) == accepted && bot.ready == accepted && bot.write_through == accepted && !m.writes &&
            m.flushes == 1);
        if (accepted) {
            assert(bot.trace.opcode == 0x1a && bot.trace.stage == 4 && m.modes == 1);
            assert(block_write(&device, 7, sector) == BLOCK_OK && m.writes == 1);
            r = block_flush(&device);
            assert((r == BLOCK_OK) == (mode != 47) && m.modes == 2 && m.flushes == 1);
            if (mode == 47) { assert(!bot.ready && !bot.write_through); }
        } else {
            unsigned before = m.commands;
            assert(block_write(&device, 7, sector) == BLOCK_NOT_READY && m.commands == before);
            if (mode == 41 || mode == 42 || mode == 43 || mode == 44 || mode == 50 || mode == 51 || mode == 55) {
                assert(!m.modes && bot.trace.opcode == 0x35 && bot.trace.status == 1);
            }
        }
    }
    puts(
        "PASS: rejected flush accepts only explicit CURRENT WCE=0; 26 cache/sense cases cover descriptors, short replies, malformed/missing/WCE=1/protected pages, deferred sense, transport failures and policy changes; no blind flush bypass");
    return 0;
}
