#include "md_block.h"

static enum block_result member_read(struct md_block *md, unsigned member, uint64_t lba, void *data)
{
    enum block_result result = block_read(&md->members[member], lba, data);
    if (result != BLOCK_OK) { md->online &= ~(1u << member); }
    return result;
}

static uint64_t stripe(const struct md_block *md, uint64_t lba, unsigned *member)
{
    uint64_t chunk = lba / md->stripe_sectors;
    *member = (unsigned)(chunk % 2);
    return (chunk / 2) * md->stripe_sectors + lba % md->stripe_sectors;
}

static enum block_result read(void *context, uint64_t lba, unsigned char *data)
{
    struct md_block *md = context;
    if (md->layout == MD_STRIPE) {
        unsigned member;
        lba = stripe(md, lba, &member);
        return md->online == 3 ? member_read(md, member, lba, data) : BLOCK_NOT_READY;
    }
    enum block_result result = BLOCK_NOT_READY;
    for (unsigned i = 0; i < 2; ++i) {
        if (!(md->online & (1u << i))) { continue; }
        result = member_read(md, i, lba, data);
        if (result == BLOCK_OK) { break; }
    }
    return result;
}

static enum block_result member_write(struct md_block *md, unsigned member, uint64_t lba, const void *data)
{
    enum block_result result = block_write(&md->members[member], lba, data);
    if (result != BLOCK_OK) { md->online &= ~(1u << member); }
    return result;
}

static enum block_result write(void *context, uint64_t lba, const unsigned char *data)
{
    struct md_block *md = context;
    if (md->layout == MD_STRIPE) {
        unsigned member;
        lba = stripe(md, lba, &member);
        return md->online == 3 ? member_write(md, member, lba, data) : BLOCK_NOT_READY;
    }
    unsigned old = md->online;
    for (unsigned i = 0; i < 2; ++i) {
        if (old & (1u << i)) { (void)member_write(md, i, lba, data); }
    }
    return md->online ? BLOCK_OK : (old ? BLOCK_IO : BLOCK_NOT_READY);
}

static enum block_result flush(void *context)
{
    struct md_block *md = context;
    unsigned old = md->online;
    if (!old || (md->layout == MD_STRIPE && old != 3)) { return BLOCK_NOT_READY; }
    for (unsigned i = 0; i < 2; ++i) {
        if ((old & (1u << i)) && block_flush(&md->members[i]) != BLOCK_OK) { md->online &= ~(1u << i); }
    }
    return (md->layout == MD_MIRROR ? md->online != 0 : md->online == 3) ? BLOCK_OK : BLOCK_IO;
}

bool md_block_init(
    struct md_block *md, enum md_layout layout, const struct block_device *a, const struct block_device *b,
    unsigned chunk)
{
    if (!md || !a || !b || (layout != MD_STRIPE && layout != MD_MIRROR) || !a->read || !b->read || !a->write ||
        !b->write || !a->flush || !b->flush || !a->capacity_known || !b->capacity_known ||
        (a->read == b->read && a->context == b->context)) {
        return false;
    }
    uint64_t sectors = a->sectors < b->sectors ? a->sectors : b->sectors;
    if (layout == MD_STRIPE) {
        if (!chunk || (chunk & (chunk - 1))) { return false; }
        sectors -= sectors % chunk;
        if (sectors > UINT64_MAX / 2) { return false; }
        sectors *= 2;
    }
    if (!sectors) { return false; }
    *md = (struct md_block){
        .members = {*a, *b}, .layout = layout, .online = layout == MD_MIRROR ? 1 : 3, .stripe_sectors = chunk};
    md->device = (struct block_device){
        .name = "md0",
        .sectors = sectors,
        .capacity_known = true,
        .context = md,
        .read = read,
        .write = write,
        .flush = flush};
    return true;
}

enum block_result md_block_rebuild(struct md_block *md, unsigned target)
{
    if (!md || md->layout != MD_MIRROR || target > 1 || md->online != (1u << (target ^ 1))) { return BLOCK_ARGUMENT; }
    unsigned char buffer[512];
    for (uint64_t lba = 0; lba < md->device.sectors; ++lba) {
        enum block_result result = member_read(md, target ^ 1, lba, buffer);
        if (result == BLOCK_OK) { result = member_write(md, target, lba, buffer); }
        if (result != BLOCK_OK) { return result; }
    }
    enum block_result result = block_flush(&md->members[target]);
    if (result == BLOCK_OK) { md->online |= 1u << target; }
    return result;
}
