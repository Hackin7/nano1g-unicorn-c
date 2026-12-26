#ifndef NANO1G_CODE_WATCH_H
#define NANO1G_CODE_WATCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Remembers the RAM bytes behind every block the guest has executed, so a guest
 * icache discard only drops Unicorn's translations when that code changed. */

typedef struct n1g_code_range {
    uint32_t offset;
    uint32_t size;
} n1g_code_range_t;

typedef struct n1g_code_watch {
    const uint8_t *ram;
    uint32_t ram_size;
    uint8_t *copy;
    uint8_t *copied;       /* per halfword: copy[] holds these bytes */
    uint16_t *block_size;  /* per halfword: longest block recorded from here */
    n1g_code_range_t *ranges;
    size_t range_count;
    size_t range_capacity;
    bool stale;
} n1g_code_watch_t;

bool n1g_code_watch_init(n1g_code_watch_t *w, const uint8_t *ram, uint32_t ram_size);
void n1g_code_watch_destroy(n1g_code_watch_t *w);
void n1g_code_watch_block(n1g_code_watch_t *w, uint32_t offset, uint32_t size);
bool n1g_code_watch_changed(const n1g_code_watch_t *w);
void n1g_code_watch_reset(n1g_code_watch_t *w);

#endif
