#include "dma_mapping.h"
#include <string.h>

static bool power_of_two(size_t n) { return n && !(n & (n - 1)); }

static bool valid(const struct dma_buffer *b)
{
    return b && b->cpu && b->bytes && b->bytes <= UINTPTR_MAX - (uintptr_t)b->cpu &&
        b->bytes <= UINT64_MAX - b->physical;
}

static bool overlap(uint64_t a, size_t a_bytes, uint64_t b, size_t b_bytes)
{ return a < b + b_bytes && b < a + a_bytes; }

bool dma_map_sg(
    struct dma_mapping *mapping, const struct dma_policy *policy, const struct dma_buffer *sg, size_t count,
    const struct dma_buffer *bounce, enum dma_direction direction)
{
    if (!mapping || mapping->count || !policy || !policy->barrier || !sg || !count || count > DMA_MAX_SEGMENTS ||
        (unsigned)direction > DMA_BIDIRECTIONAL || !power_of_two(policy->alignment) ||
        (policy->address_mask & (policy->address_mask + 1)) ||
        (!policy->coherent && !power_of_two(policy->cache_line)) || (bounce && !valid(bounce))) {
        return false;
    }
    struct dma_mapping next = {.policy = *policy, .direction = direction, .count = count};
    size_t used = 0, total = 0;
    for (size_t i = 0; i < count; ++i) {
        const struct dma_buffer *source = &sg[i];
        if (!valid(source) || source->bytes > SIZE_MAX - total ||
            (bounce &&
             (overlap(source->physical, source->bytes, bounce->physical, bounce->bytes) ||
              overlap((uintptr_t)source->cpu, source->bytes, (uintptr_t)bounce->cpu, bounce->bytes)))) {
            return false;
        }
        total += source->bytes;
        for (size_t j = 0; j < i; ++j) {
            if (overlap(source->physical, source->bytes, sg[j].physical, sg[j].bytes) ||
                overlap((uintptr_t)source->cpu, source->bytes, (uintptr_t)sg[j].cpu, sg[j].bytes)) {
                return false;
            }
        }
        struct dma_segment *part = &next.segment[i];
        part->source = *source;
        bool direct = policy->coherent ||
            (policy->cache_sync &&
             !(((uintptr_t)source->cpu | source->physical | source->bytes) & (policy->cache_line - 1)));
        if (direct &&
            dma_bus_address(
                &policy->window, source->physical, source->bytes, policy->address_mask, policy->alignment,
                &part->bus)) {
            continue;
        }
        if (!bounce || used >= bounce->bytes ||
            !dma_bus_address(&policy->window, bounce->physical + used, 1, policy->address_mask, 1, &part->bus)) {
            return false;
        }
        size_t skip = (-part->bus) & (policy->alignment - 1);
        if (skip > bounce->bytes - used || source->bytes > bounce->bytes - used - skip ||
            !dma_bus_address(
                &policy->window, bounce->physical + used + skip, source->bytes, policy->address_mask, policy->alignment,
                &part->bus)) {
            return false;
        }
        part->bounce = (unsigned char *)bounce->cpu + used + skip;
        used += skip + source->bytes;
    }
    for (size_t i = 0; i < count; ++i) {
        struct dma_segment *part = &next.segment[i];
        if (part->bounce) {
            if (direction != DMA_FROM_DEVICE) {
                memcpy(part->bounce, part->source.cpu, part->source.bytes);
            } else {
                memset(part->bounce, 0, part->source.bytes);
            }
        } else if (!policy->coherent) {
            policy->cache_sync(policy->context, part->source.cpu, part->source.bytes, direction, false);
        }
    }
    policy->barrier(policy->context);
    *mapping = next;
    return true;
}

bool dma_unmap_sg(struct dma_mapping *mapping, bool quiesced, size_t completed)
{
    if (!mapping || !mapping->count || !quiesced) { return false; }
    size_t total = 0;
    for (size_t i = 0; i < mapping->count; ++i) { total += mapping->segment[i].source.bytes; }
    if (completed > total) { return false; }
    const struct dma_policy *policy = &mapping->policy;
    policy->barrier(policy->context);
    for (size_t i = 0; i < mapping->count; ++i) {
        struct dma_segment *part = &mapping->segment[i];
        size_t bytes = part->source.bytes < completed ? part->source.bytes : completed;
        if (mapping->direction != DMA_TO_DEVICE) {
            if (part->bounce && bytes) {
                memcpy(part->source.cpu, part->bounce, bytes);
            } else if (!part->bounce && !policy->coherent) {
                policy->cache_sync(policy->context, part->source.cpu, part->source.bytes, mapping->direction, true);
            }
        }
        completed -= bytes;
    }
    *mapping = (struct dma_mapping){0};
    return true;
}
