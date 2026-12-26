#include "nano1g/code_watch.h"

#include <stdlib.h>
#include <string.h>

bool n1g_code_watch_init(n1g_code_watch_t *w, const uint8_t *ram, uint32_t ram_size) {
    memset(w, 0, sizeof(*w));
    w->ram = ram;
    w->ram_size = ram_size;
    w->copy = (uint8_t *)calloc(ram_size, 1u);
    w->copied = (uint8_t *)calloc(ram_size / 2u, 1u);
    w->block_size = (uint16_t *)calloc(ram_size / 2u, sizeof(*w->block_size));
    if (!w->copy || !w->copied || !w->block_size) {
        n1g_code_watch_destroy(w);
        return false;
    }
    return true;
}

void n1g_code_watch_destroy(n1g_code_watch_t *w) {
    free(w->copy);
    free(w->copied);
    free(w->block_size);
    free(w->ranges);
    memset(w, 0, sizeof(*w));
}

static bool add_range(n1g_code_watch_t *w, uint32_t offset, uint32_t size) {
    if (w->range_count == w->range_capacity) {
        size_t capacity = w->range_capacity ? w->range_capacity * 2u : 4096u;
        n1g_code_range_t *ranges =
            (n1g_code_range_t *)realloc(w->ranges, capacity * sizeof(*ranges));
        if (!ranges) {
            return false;
        }
        w->ranges = ranges;
        w->range_capacity = capacity;
    }
    w->ranges[w->range_count].offset = offset;
    w->ranges[w->range_count].size = size;
    w->range_count++;
    return true;
}

void n1g_code_watch_block(n1g_code_watch_t *w, uint32_t offset, uint32_t size) {
    if (offset < w->ram_size && size <= w->block_size[offset / 2u]) {
        /* The same code can run again through another address alias, or after
         * the guest rewrote it, with a translation of different bytes. */
        if (memcmp(w->copy + offset, w->ram + offset, size) != 0) {
            w->stale = true;
        }
        return;
    }
    if (offset >= w->ram_size || size > w->ram_size - offset || size > UINT16_MAX ||
        !add_range(w, offset, size)) {
        w->stale = true;
        return;
    }
    w->block_size[offset / 2u] = (uint16_t)size;
    for (uint32_t at = offset; at < offset + size; at += 2u) {
        if (!w->copied[at / 2u]) {
            w->copied[at / 2u] = 1u;
            memcpy(w->copy + at, w->ram + at, 2u);
        } else if (memcmp(w->copy + at, w->ram + at, 2u) != 0) {
            /* Overlaps a block that was translated from different bytes. */
            w->stale = true;
        }
    }
}

bool n1g_code_watch_changed(const n1g_code_watch_t *w) {
    if (w->stale) {
        return true;
    }
    for (size_t i = 0; i < w->range_count; i++) {
        const n1g_code_range_t *r = &w->ranges[i];
        if (memcmp(w->copy + r->offset, w->ram + r->offset, r->size) != 0) {
            return true;
        }
    }
    return false;
}

void n1g_code_watch_reset(n1g_code_watch_t *w) {
    for (size_t i = 0; i < w->range_count; i++) {
        const n1g_code_range_t *r = &w->ranges[i];
        w->block_size[r->offset / 2u] = 0u;
        memset(w->copied + r->offset / 2u, 0, (r->size + 1u) / 2u);
    }
    w->range_count = 0;
    w->stale = false;
}
