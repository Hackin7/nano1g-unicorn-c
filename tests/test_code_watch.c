#include "nano1g/code_watch.h"

#include <stdio.h>
#include <string.h>

static int expect(bool condition, const char *message) {
    if (!condition) {
        fprintf(stderr, "%s\n", message);
        return 1;
    }
    return 0;
}

int main(void) {
    static uint8_t ram[4096];
    n1g_code_watch_t w;
    int failed = 0;
    if (!n1g_code_watch_init(&w, ram, sizeof(ram))) {
        return 1;
    }

    n1g_code_watch_block(&w, 0x100u, 16u);
    failed |= expect(!n1g_code_watch_changed(&w), "unchanged code reported as changed");
    ram[0x110] = 1u;
    failed |= expect(!n1g_code_watch_changed(&w), "data after a block counted as code");
    ram[0x10f] = 1u;
    failed |= expect(n1g_code_watch_changed(&w), "changed code not reported");

    n1g_code_watch_reset(&w);
    failed |= expect(!n1g_code_watch_changed(&w), "reset kept old code");
    n1g_code_watch_block(&w, 0x100u, 16u);
    failed |= expect(!n1g_code_watch_changed(&w), "block not recorded afresh after reset");

    n1g_code_watch_block(&w, 0x100u, 32u);
    ram[0x11f] = 1u;
    failed |= expect(n1g_code_watch_changed(&w), "longer block from the same start ignored");

    /* A second block translated after the bytes changed, which then change
     * back, leaves a stale translation that a plain compare cannot see. */
    n1g_code_watch_reset(&w);
    n1g_code_watch_block(&w, 0x200u, 8u);
    ram[0x204] = 1u;
    n1g_code_watch_block(&w, 0x204u, 4u);
    ram[0x204] = 0u;
    failed |= expect(n1g_code_watch_changed(&w), "overlapping block from other bytes ignored");

    n1g_code_watch_reset(&w);
    n1g_code_watch_block(&w, 0x300u, 8u);
    ram[0x300] = 1u;
    n1g_code_watch_block(&w, 0x300u, 8u);
    ram[0x300] = 0u;
    failed |= expect(n1g_code_watch_changed(&w), "same block run from other bytes ignored");

    n1g_code_watch_reset(&w);
    n1g_code_watch_block(&w, sizeof(ram) - 4u, 8u);
    failed |= expect(n1g_code_watch_changed(&w), "untrackable block must force a flush");

    n1g_code_watch_destroy(&w);
    if (!failed) {
        puts("code watch unit ok");
    }
    return failed;
}
