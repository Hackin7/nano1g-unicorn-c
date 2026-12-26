#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "nano1g/cpu_unicorn.h"
#include "nano1g/bus.h"
#include "nano1g/devices.h"
#include "nano1g/disk_ata.h"
#include "nano1g/boot_reset.h"
#include "nano1g/firmware.h"
#include "nano1g/input_script.h"
#include "nano1g/ram.h"
#include "nano1g/trace.h"
#include "nano1g/web_frontend.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

static volatile sig_atomic_t stop_requested;
static volatile sig_atomic_t pause_requested;

typedef struct n1g_host_profile {
    uint64_t started_ns;
    uint64_t cpu_ns;
    uint64_t cop_ns;
    uint64_t bus_ns;
    uint64_t input_ns;
    uint64_t web_ns;
    uint64_t slices;
    uint64_t cpu_calls;
    uint64_t cop_calls;
    uint64_t web_polls;
} n1g_host_profile_t;

static uint64_t host_profile_now_ns(void) {
#if defined(_WIN32)
    static LARGE_INTEGER frequency;
    LARGE_INTEGER counter;
    if (frequency.QuadPart == 0 && !QueryPerformanceFrequency(&frequency)) {
        return 0;
    }
    if (!QueryPerformanceCounter(&counter)) {
        return 0;
    }
    uint64_t whole = (uint64_t)(counter.QuadPart / frequency.QuadPart);
    uint64_t remainder = (uint64_t)(counter.QuadPart % frequency.QuadPart);
    return whole * 1000000000ull +
           remainder * 1000000000ull / (uint64_t)frequency.QuadPart;
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

static void host_profile_add(uint64_t *total_ns, uint64_t started_ns) {
    uint64_t finished_ns = host_profile_now_ns();
    if (finished_ns >= started_ns) {
        *total_ns += finished_ns - started_ns;
    }
}

typedef struct {
    uint64_t start_ns;
    uint64_t start_ticks;
} n1g_pacer_t;

/* Sleeping guest cores cost almost no host time, so an interactive run would
 * otherwise race ahead of the wall clock. Sleep off the lead; if the host fell
 * behind, start again from now instead of fast-forwarding to catch up. */
static void pace_to_wall_clock(const n1g_state_t *s, n1g_pacer_t *pacer) {
    uint64_t now_ns = host_profile_now_ns();
    uint64_t guest_ns = (s->counters.device_ticks - pacer->start_ticks) *
                        s->opts.rtc_usec_per_tick * 1000ull;
    uint64_t target_ns = pacer->start_ns + guest_ns;
    if (pacer->start_ns == 0u || now_ns < pacer->start_ns ||
        now_ns > target_ns + 50000000ull || target_ns > now_ns + 1000000000ull) {
        pacer->start_ns = now_ns;
        pacer->start_ticks = s->counters.device_ticks;
        return;
    }
    if (target_ns > now_ns + 2000000ull) {
        n1g_web_sleep_ms((uint32_t)((target_ns - now_ns) / 1000000ull));
    }
}

static void host_profile_report(n1g_state_t *s, const n1g_host_profile_t *profile) {
    uint64_t finished_ns = host_profile_now_ns();
    uint64_t total_ns = finished_ns >= profile->started_ns
                            ? finished_ns - profile->started_ns
                            : 0;
    uint64_t accounted_ns = profile->cpu_ns + profile->cop_ns + profile->bus_ns +
                            profile->input_ns + profile->web_ns;
    uint64_t loop_ns = total_ns >= accounted_ns ? total_ns - accounted_ns : 0;
    n1g_info(s,
             "host_profile total_ns=%llu cpu_ns=%llu cop_ns=%llu bus_ns=%llu input_ns=%llu web_ns=%llu loop_ns=%llu slices=%llu cpu_calls=%llu cop_calls=%llu web_polls=%llu scheduled_insns=%llu active_slices=%llu halted_ticks=%llu fast_forwarded_ticks=%llu mmio_callbacks=%llu timing_boundaries=%llu",
             (unsigned long long)total_ns,
             (unsigned long long)profile->cpu_ns,
             (unsigned long long)profile->cop_ns,
             (unsigned long long)profile->bus_ns,
             (unsigned long long)profile->input_ns,
             (unsigned long long)profile->web_ns,
             (unsigned long long)loop_ns,
             (unsigned long long)profile->slices,
             (unsigned long long)profile->cpu_calls,
             (unsigned long long)profile->cop_calls,
             (unsigned long long)profile->web_polls,
             (unsigned long long)s->counters.scheduled_insns,
             (unsigned long long)s->counters.active_slices,
             (unsigned long long)s->counters.halted_ticks,
             (unsigned long long)s->counters.fast_forwarded_ticks,
             (unsigned long long)s->counters.mmio_callbacks,
             (unsigned long long)s->counters.timing_boundaries);
    n1g_bus_host_profile_report(s);
}

static void handle_stop_signal(int sig) {
    (void)sig;
    stop_requested = 1;
}

#ifdef SIGTSTP
static void handle_pause_signal(int sig) {
    pause_requested = sig == SIGTSTP;
}
#endif

static const char apple_stage0_label[] = "Apple stage0 canary";
static const char apple_direct_label[] = "Apple OS direct diagnostic";
static const char apple_flash_label[] = "Apple official boot";
static const char ipodlinux_label[] = "iPod Linux (experimental)";
static const char rockbox_label[] = "Rockbox";

static const char apple_stage0_fw[] = "tmp/stage0-sysinfo-osos-probe.bin";
static const char apple_direct_fw[] = "../artifacts/firmware/apple_nano_14.5.3.1_fw.bin";
static const char apple_default_flash_rom[] = "../artifacts/firmware/apple_nano_1g_bootrom.bin";
static const char apple_disk[] = "../artifacts/images/ipodhd-apple-nano-sysinfo-preferences-probe.img";
static const char ipodlinux_fw[] = "../artifacts/ipodlinux/kernel.bin";
static const char ipodlinux_disk[] = "../artifacts/ipodlinux/userland.img";
static const char rockbox_fw[] = "../artifacts/firmware/rockbox.ipod";
static const char rockbox_fw_fetched[] = "fixtures/rockbox/firmware/rockbox.ipod";
static const char rockbox_disk[] = "tmp/ipodhd-rockbox-nano-content-gpt.img";
static const char rockbox_disk_fetched[] = "fixtures/rockbox/images/ipodhd-rockbox-nano-gpt.img";

static bool file_readable(const char *path) {
    FILE *file = fopen(path, "rb");
    if (!file) {
        return false;
    }
    fclose(file);
    return true;
}

/* An explicit environment variable always wins. Otherwise prefer the historical
 * path when that file exists, then an alternate (the fetched Rockbox tree). */
static const char *resolve_path(const char *env_name, const char *primary, const char *alternate) {
    const char *env = env_name ? getenv(env_name) : NULL;
    if (env && env[0]) {
        return env;
    }
    if (primary && file_readable(primary)) {
        return primary;
    }
    if (alternate && file_readable(alternate)) {
        return alternate;
    }
    return primary;
}

static const char *apple_flash_rom_path(void) {
    return resolve_path("NANO1G_APPLE_BOOTROM", apple_default_flash_rom, NULL);
}

static void apply_run_preset(n1g_opts_t *opts, const char *preset);

static void usage(void) {
    puts("nano1g [--run rockbox|ipodlinux|apple-stage0|apple-direct|apple-official|apple-flash]");
    puts("       [--profile apple|rockbox] [--firmware PATH] [--flash-rom PATH] [--disk PATH] [--disk-out PATH]");
    puts("       [--pcf-state PATH] [--ppm PATH]");
    puts("       [--max-insns N] [--slice-insns N] [--timer-divider N] [--rtc-usec-per-tick N]");
    puts("       [--load-addr ADDR] [--entry ADDR]");
    puts("       [--dump32 ADDR] [--dump-count N]");
    puts("       [--boot-mode direct|flash] [--firmware-from-disk] [--map-flash-zero] [--virtual-memmap] [--ram-fill-zero] [--input SCRIPT]");
    puts("       [--battery-percent N] [--main-charger] [--usb-charger] [--hold-switch]");
    puts("       [--web PORT] [--web-bind ADDR] [--web-no-hold] [--run-forever] [--no-idle-fast-forward]");
    puts("       [--trace-pc] [--trace-mmio] [--apple-diagnostics] [--host-profile] [--verbose]");
}

static bool parse_profile(const char *v, n1g_profile_t *out) {
    if (strcmp(v, "apple") == 0) {
        *out = N1G_PROFILE_APPLE;
        return true;
    }
    if (strcmp(v, "rockbox") == 0) {
        *out = N1G_PROFILE_ROCKBOX;
        return true;
    }
    return false;
}

static bool parse_boot_mode(const char *v, n1g_boot_mode_t *out) {
    if (strcmp(v, "direct") == 0) {
        *out = N1G_BOOT_DIRECT;
        return true;
    }
    if (strcmp(v, "flash") == 0) {
        *out = N1G_BOOT_FLASH;
        return true;
    }
    return false;
}

static n1g_opts_t parse_args(int argc, char **argv) {
    n1g_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.profile = N1G_PROFILE_ROCKBOX;
    opts.boot_mode = N1G_BOOT_DIRECT;
    opts.max_insns = 20000000u;
    opts.slice_insns = 1;
    opts.timer_divider = 20;
    opts.rtc_usec_per_tick = 1;
    opts.load_addr = N1G_SDRAM_BASE;
    opts.dump_count = 1;
    opts.battery_percent = 100u;
    opts.idle_fast_forward = true;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            usage();
            exit(0);
        } else if (strcmp(a, "--run") == 0 && i + 1 < argc) {
            apply_run_preset(&opts, argv[++i]);
        } else if (strcmp(a, "--profile") == 0 && i + 1 < argc) {
            if (!parse_profile(argv[++i], &opts.profile)) {
                n1g_die("invalid profile: %s", argv[i]);
            }
        } else if (strcmp(a, "--firmware") == 0 && i + 1 < argc) {
            opts.firmware_path = argv[++i];
        } else if (strcmp(a, "--flash-rom") == 0 && i + 1 < argc) {
            opts.flash_path = argv[++i];
        } else if (strcmp(a, "--disk") == 0 && i + 1 < argc) {
            opts.disk_path = argv[++i];
        } else if (strcmp(a, "--disk-out") == 0 && i + 1 < argc) {
            opts.disk_out_path = argv[++i];
        } else if (strcmp(a, "--pcf-state") == 0 && i + 1 < argc) {
            opts.pcf_state_path = argv[++i];
        } else if (strcmp(a, "--ppm") == 0 && i + 1 < argc) {
            opts.ppm_path = argv[++i];
        } else if (strcmp(a, "--max-insns") == 0 && i + 1 < argc) {
            opts.max_insns = n1g_parse_u64(argv[++i], "max-insns");
        } else if (strcmp(a, "--slice-insns") == 0 && i + 1 < argc) {
            opts.slice_insns = n1g_parse_u32(argv[++i], "slice-insns");
            if (opts.slice_insns == 0) {
                n1g_die("--slice-insns must be nonzero");
            }
        } else if (strcmp(a, "--timer-divider") == 0 && i + 1 < argc) {
            opts.timer_divider = n1g_parse_u32(argv[++i], "timer-divider");
            if (opts.timer_divider == 0) {
                n1g_die("--timer-divider must be nonzero");
            }
        } else if (strcmp(a, "--rtc-usec-per-tick") == 0 && i + 1 < argc) {
            opts.rtc_usec_per_tick = n1g_parse_u32(argv[++i], "rtc-usec-per-tick");
            if (opts.rtc_usec_per_tick == 0) {
                n1g_die("--rtc-usec-per-tick must be nonzero");
            }
        } else if (strcmp(a, "--load-addr") == 0 && i + 1 < argc) {
            opts.load_addr = n1g_parse_u32(argv[++i], "load-addr");
        } else if (strcmp(a, "--entry") == 0 && i + 1 < argc) {
            opts.entry = n1g_parse_u32(argv[++i], "entry");
            opts.entry_set = true;
        } else if (strcmp(a, "--probe-pc") == 0 && i + 1 < argc) {
            if (opts.probe_pc_count >= 16u) {
                n1g_die("--probe-pc supports at most 16 addresses");
            }
            opts.probe_pc[opts.probe_pc_count++] = n1g_parse_u32(argv[++i], "probe-pc");
        } else if (strcmp(a, "--dump32") == 0 && i + 1 < argc) {
            opts.dump_addr = n1g_parse_u32(argv[++i], "dump32");
            opts.dump_set = true;
        } else if (strcmp(a, "--dump-count") == 0 && i + 1 < argc) {
            opts.dump_count = n1g_parse_u32(argv[++i], "dump-count");
            if (opts.dump_count == 0 || opts.dump_count > 32) {
                n1g_die("--dump-count must be between 1 and 32");
            }
        } else if (strcmp(a, "--boot-mode") == 0 && i + 1 < argc) {
            if (!parse_boot_mode(argv[++i], &opts.boot_mode)) {
                n1g_die("invalid boot mode: %s", argv[i]);
            }
        } else if (strcmp(a, "--firmware-from-disk") == 0) {
            opts.firmware_from_disk = true;
        } else if (strcmp(a, "--map-flash-zero") == 0) {
            opts.map_flash_zero = true;
        } else if (strcmp(a, "--virtual-memmap") == 0) {
            opts.virtual_memmap = true;
        } else if (strcmp(a, "--ram-fill-zero") == 0) {
            opts.ram_fill_zero = true;
        } else if (strcmp(a, "--input") == 0 && i + 1 < argc) {
            opts.input_script = argv[++i];
        } else if (strcmp(a, "--battery-percent") == 0 && i + 1 < argc) {
            opts.battery_percent = n1g_parse_u32(argv[++i], "battery-percent");
            if (opts.battery_percent > 100u) {
                n1g_die("--battery-percent must be between 0 and 100");
            }
        } else if (strcmp(a, "--main-charger") == 0) {
            opts.main_charger_connected = true;
        } else if (strcmp(a, "--usb-charger") == 0) {
            opts.usb_charger_connected = true;
        } else if (strcmp(a, "--hold-switch") == 0) {
            opts.hold_switch_engaged = true;
        } else if (strcmp(a, "--web") == 0 && i + 1 < argc) {
            uint32_t port = n1g_parse_u32(argv[++i], "web");
            if (port == 0 || port > 65535u) {
                n1g_die("--web port must be between 1 and 65535");
            }
            opts.web_enabled = true;
            opts.web_port = (uint16_t)port;
        } else if (strcmp(a, "--web-bind") == 0 && i + 1 < argc) {
            const char *host = argv[++i];
            unsigned parts = 0;
            const char *p = host;
            bool ok = host[0] != '\0';
            while (ok && *p) {
                unsigned val = 0;
                unsigned digits = 0;
                if (*p < '0' || *p > '9') ok = false;
                while (ok && *p >= '0' && *p <= '9') {
                    val = val * 10u + (unsigned)(*p - '0');
                    digits++;
                    if (val > 255u || digits > 3u) ok = false;
                    p++;
                }
                parts++;
                if (*p == '.') {
                    if (parts >= 4u) ok = false;
                    p++;
                    if (*p == '\0') ok = false;
                } else if (*p != '\0') {
                    ok = false;
                }
            }
            if (!ok || parts != 4u) n1g_die("--web-bind must be an IPv4 address");
            opts.web_bind = host;
        } else if (strcmp(a, "--web-no-hold") == 0) {
            opts.web_no_hold = true;
        } else if (strcmp(a, "--run-forever") == 0) {
            opts.run_forever = true;
        } else if (strcmp(a, "--no-idle-fast-forward") == 0) {
            opts.idle_fast_forward = false;
        } else if (strcmp(a, "--trace-pc") == 0) {
            opts.trace_pc = true;
        } else if (strcmp(a, "--trace-mmio") == 0) {
            opts.trace_mmio = true;
        } else if (strcmp(a, "--apple-diagnostics") == 0) {
            opts.apple_diagnostics = true;
        } else if (strcmp(a, "--host-profile") == 0) {
            opts.host_profile = true;
        } else if (strcmp(a, "--verbose") == 0) {
            opts.verbose = true;
        } else {
            n1g_die("unknown or incomplete option: %s", a);
        }
    }
    if (opts.boot_mode == N1G_BOOT_DIRECT && !opts.firmware_path && !opts.firmware_from_disk) {
        n1g_die("--firmware or --firmware-from-disk is required in direct boot mode");
    }
    if (opts.firmware_from_disk && !opts.disk_path) {
        n1g_die("--firmware-from-disk requires --disk");
    }
    if (opts.boot_mode == N1G_BOOT_FLASH && !opts.flash_path) {
        n1g_die("--flash-rom is required in flash boot mode");
    }
    if (opts.boot_mode == N1G_BOOT_FLASH && opts.map_flash_zero) {
        n1g_die("--map-flash-zero is only meaningful in direct boot mode");
    }
    if (opts.disk_out_path && !opts.disk_path) {
        n1g_die("--disk-out requires a source disk");
    }
    return opts;
}

static void destroy_state(n1g_state_t *s) {
    n1g_cpu_destroy(s);
    n1g_disk_destroy(s);
    n1g_ram_destroy(s);
}

static void infer_run_label(n1g_opts_t *opts) {
    if (opts->run_label) {
        return;
    }
    if (opts->profile == N1G_PROFILE_APPLE) {
        if (opts->boot_mode == N1G_BOOT_FLASH) {
            opts->run_label = apple_flash_label;
        } else if (opts->firmware_path && strstr(opts->firmware_path, "stage0")) {
            opts->run_label = apple_stage0_label;
        } else {
            opts->run_label = apple_direct_label;
        }
    } else {
        opts->run_label = rockbox_label;
    }
}

static const char *current_preset(const n1g_opts_t *opts) {
    const char *label = opts->run_label ? opts->run_label : "";
    if (strcmp(label, apple_stage0_label) == 0) return "apple-stage0";
    if (strcmp(label, apple_direct_label) == 0) return "apple-direct";
    if (strcmp(label, apple_flash_label) == 0) return "apple-official";
    if (strcmp(label, ipodlinux_label) == 0) return "ipodlinux";
    return "rockbox";
}

static bool disk_output_active(const n1g_opts_t *opts) {
    if (!opts->disk_out_path || !opts->disk_path || !opts->disk_seed_path) {
        return false;
    }
    return strcmp(opts->disk_path, opts->disk_seed_path) == 0 ||
           strcmp(opts->disk_path, opts->disk_out_path) == 0;
}

/* Real cores run in parallel, and firmware on one can rely on the other seeing
 * a shared-memory change within a few dozen instructions. Apple's cross-core
 * call queue runs a request twice, then deadlocks, if the caller is late. */
#define DUAL_CORE_TURN_INSNS 32u

static bool save_disk_output(n1g_state_t *s) {
    if (!disk_output_active(&s->opts)) {
        return true;
    }
    if (!n1g_disk_save(s, s->opts.disk_out_path)) {
        n1g_info(s, "failed to save disk %s", s->opts.disk_out_path);
        return false;
    }
    return true;
}

#define N1G_PCF_STATE_SIZE 89u

static void put_u64le(uint8_t *dst, uint64_t value) {
    for (unsigned i = 0; i < 8u; i++) {
        dst[i] = (uint8_t)(value >> (i * 8u));
    }
}

static uint64_t get_u64le(const uint8_t *src) {
    uint64_t value = 0u;
    for (unsigned i = 0; i < 8u; i++) {
        value |= (uint64_t)src[i] << (i * 8u);
    }
    return value;
}

static uint64_t wall_clock_seconds(void) {
    time_t now = time(NULL);
    return now > 0 ? (uint64_t)now : 0u;
}

static bool save_pcf_state(n1g_state_t *s) {
    if (!s->opts.pcf_state_path) {
        return true;
    }

    static const uint8_t magic[8] = {'N', '1', 'G', 'P', 'C', 'F', '1', 0};
    uint8_t data[N1G_PCF_STATE_SIZE];
    n1g_pcf_backup_t backup;
    n1g_dev_i2c_save_pcf(s, &backup);
    memcpy(data, magic, sizeof(magic));
    put_u64le(&data[8], wall_clock_seconds());
    put_u64le(&data[16], backup.written);
    data[24] = backup.alarm_match_active ? 1u : 0u;
    memcpy(&data[25], backup.regs, sizeof(backup.regs));

    size_t path_len = strlen(s->opts.pcf_state_path);
    char *tmp_path = malloc(path_len + 5u);
    if (!tmp_path) {
        n1g_info(s, "failed to allocate PCF state path");
        return false;
    }
    snprintf(tmp_path, path_len + 5u, "%s.tmp", s->opts.pcf_state_path);

    FILE *f = fopen(tmp_path, "wb");
    if (!f) {
        n1g_info(s, "failed to open PCF state output %s", s->opts.pcf_state_path);
        free(tmp_path);
        return false;
    }
    bool ok = fwrite(data, 1u, sizeof(data), f) == sizeof(data);
    if (fclose(f) != 0) {
        ok = false;
    }
    if (ok) {
#if defined(_WIN32)
        ok = MoveFileExA(tmp_path, s->opts.pcf_state_path,
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
        ok = rename(tmp_path, s->opts.pcf_state_path) == 0;
#endif
    }
    if (!ok) {
        (void)remove(tmp_path);
        n1g_info(s, "failed to save PCF state %s", s->opts.pcf_state_path);
    }
    free(tmp_path);
    return ok;
}

static bool load_pcf_state(n1g_state_t *s) {
    if (!s->opts.pcf_state_path) {
        return true;
    }

    FILE *f = fopen(s->opts.pcf_state_path, "rb");
    if (!f) {
        if (errno == ENOENT) {
            return true;
        }
        n1g_info(s, "failed to open PCF state %s", s->opts.pcf_state_path);
        return false;
    }

    static const uint8_t magic[8] = {'N', '1', 'G', 'P', 'C', 'F', '1', 0};
    uint8_t data[N1G_PCF_STATE_SIZE];
    size_t count = fread(data, 1u, sizeof(data), f);
    int trailing = fgetc(f);
    bool close_ok = fclose(f) == 0;
    if (count != sizeof(data) || trailing != EOF || !close_ok ||
        memcmp(data, magic, sizeof(magic)) != 0) {
        n1g_info(s, "invalid PCF state %s", s->opts.pcf_state_path);
        return false;
    }

    n1g_pcf_backup_t backup;
    memset(&backup, 0, sizeof(backup));
    backup.written = get_u64le(&data[16]);
    backup.alarm_match_active = data[24] != 0u;
    memcpy(backup.regs, &data[25], sizeof(backup.regs));
    backup.valid = true;
    n1g_dev_i2c_restore_pcf(s, &backup);

    uint64_t saved = get_u64le(&data[8]);
    uint64_t now = wall_clock_seconds();
    uint64_t elapsed = now > saved ? now - saved : 0u;
    n1g_dev_i2c_advance_rtc(s, elapsed);
    n1g_info(s, "pcf state loaded path=%s elapsed_seconds=%llu",
             s->opts.pcf_state_path, (unsigned long long)elapsed);
    return true;
}

static n1g_opts_t make_restart_opts(const n1g_state_t *s, const char *preset) {
    n1g_opts_t next = s->opts;
    apply_run_preset(&next, preset);
    bool same_seed_path = next.disk_path && next.disk_seed_path &&
                          strcmp(next.disk_path, next.disk_seed_path) == 0;
    bool same_seed_label = next.run_label && next.disk_seed_label &&
                           strcmp(next.run_label, next.disk_seed_label) == 0;
    if (next.disk_out_path && (same_seed_path || same_seed_label)) {
        next.disk_path = next.disk_out_path;
    }
    return next;
}

static void apply_run_preset(n1g_opts_t *opts, const char *preset) {
    const bool web_enabled = opts->web_enabled;
    const uint16_t web_port = opts->web_port;
    const char *web_bind = opts->web_bind;
    const bool web_no_hold = opts->web_no_hold;
    const char *ppm_path = opts->ppm_path;
    const bool run_forever = opts->run_forever;
    const bool idle_fast_forward = opts->idle_fast_forward;
    const char *disk_out_path = opts->disk_out_path;
    const char *pcf_state_path = opts->pcf_state_path;
    const char *disk_seed_path = opts->disk_seed_path;
    const char *disk_seed_label = opts->disk_seed_label;
    const uint32_t battery_percent = opts->battery_percent;
    const bool main_charger_connected = opts->main_charger_connected;
    const bool usb_charger_connected = opts->usb_charger_connected;
    const bool hold_switch_engaged = opts->hold_switch_engaged;

    memset(opts, 0, sizeof(*opts));
    opts->boot_mode = N1G_BOOT_DIRECT;
    opts->dump_count = 1;
    opts->web_enabled = web_enabled;
    opts->web_port = web_port;
    opts->web_bind = web_bind;
    opts->web_no_hold = web_no_hold;
    opts->run_forever = run_forever;
    opts->idle_fast_forward = idle_fast_forward;
    opts->ppm_path = ppm_path;
    opts->disk_out_path = disk_out_path;
    opts->pcf_state_path = pcf_state_path;
    opts->disk_seed_path = disk_seed_path;
    opts->disk_seed_label = disk_seed_label;
    opts->battery_percent = battery_percent;
    opts->main_charger_connected = main_charger_connected;
    opts->usb_charger_connected = usb_charger_connected;
    opts->hold_switch_engaged = hold_switch_engaged;
    opts->rtc_usec_per_tick = 1;
    opts->timer_divider = 20;
    opts->load_addr = N1G_SDRAM_BASE;

    if (strcmp(preset, "apple-native") == 0 || strcmp(preset, "apple-stage0") == 0) {
        opts->run_label = apple_stage0_label;
        opts->profile = N1G_PROFILE_APPLE;
        opts->firmware_path = resolve_path("NANO1G_APPLE_STAGE0", apple_stage0_fw, NULL);
        opts->disk_path = resolve_path("NANO1G_APPLE_DISK", apple_disk, NULL);
        opts->max_insns = 175000000u;
        opts->slice_insns = 512;
        opts->timer_divider = 1;
        opts->rtc_usec_per_tick = 8;
        opts->load_addr = N1G_FASTRAM_BASE;
        opts->entry = N1G_FASTRAM_BASE;
        opts->entry_set = true;
    } else if (strcmp(preset, "apple-direct") == 0) {
        opts->run_label = apple_direct_label;
        opts->profile = N1G_PROFILE_APPLE;
        opts->firmware_path = resolve_path("NANO1G_APPLE_FIRMWARE", apple_direct_fw, NULL);
        opts->disk_path = resolve_path("NANO1G_APPLE_DISK", apple_disk, NULL);
        opts->max_insns = 175000000u;
        opts->slice_insns = 128;
    } else if (strcmp(preset, "apple-official") == 0 || strcmp(preset, "apple-flash") == 0) {
        opts->run_label = apple_flash_label;
        opts->profile = N1G_PROFILE_APPLE;
        opts->boot_mode = N1G_BOOT_FLASH;
        opts->flash_path = apple_flash_rom_path();
        opts->disk_path = resolve_path("NANO1G_APPLE_DISK", apple_disk, NULL);
        opts->max_insns = 175000000u;
        opts->slice_insns = 512;
        opts->timer_divider = 1;
        opts->rtc_usec_per_tick = 8;
        opts->virtual_memmap = true;
    } else if (strcmp(preset, "ipodlinux") == 0) {
        opts->run_label = ipodlinux_label;
        opts->profile = N1G_PROFILE_ROCKBOX;
        opts->firmware_path = resolve_path("NANO1G_IPODLINUX_FIRMWARE", ipodlinux_fw, NULL);
        opts->disk_path = resolve_path("NANO1G_IPODLINUX_DISK", ipodlinux_disk, NULL);
        opts->max_insns = 20000000u;
        opts->slice_insns = 512;
        opts->timer_divider = 1;
        opts->load_addr = N1G_SDRAM_BASE;
        opts->entry = N1G_SDRAM_BASE;
        opts->entry_set = true;
    } else {
        opts->run_label = rockbox_label;
        opts->profile = N1G_PROFILE_ROCKBOX;
        opts->firmware_path = resolve_path("NANO1G_ROCKBOX_FIRMWARE", rockbox_fw, rockbox_fw_fetched);
        opts->disk_path = resolve_path("NANO1G_ROCKBOX_DISK", rockbox_disk, rockbox_disk_fetched);
        opts->max_insns = 20000000u;
        opts->slice_insns = 512;
        opts->timer_divider = 1;
        opts->rtc_usec_per_tick = 8;
    }
}

static bool init_state(n1g_state_t *s, n1g_opts_t opts) {
    memset(s, 0, sizeof(*s));
    infer_run_label(&opts);
    s->opts = opts;
    memset(s->flash.bytes, 0xff, sizeof(s->flash.bytes));

    if (s->opts.input_script) {
        if (!n1g_input_script_load(&s->input_script_state, s->opts.input_script)) {
            n1g_log(s, "invalid --input script: %s", s->opts.input_script);
            return false;
        }
        n1g_info(s, "input script loaded: %s", s->opts.input_script);
    }
    if (!n1g_ram_init(s)) {
        n1g_die("failed to allocate RAM");
    }
    n1g_dev_evp_init(s);
    if (!n1g_disk_load(s, s->opts.disk_path)) {
        destroy_state(s);
        return false;
    }
    if (!n1g_load_flash_rom(s)) {
        destroy_state(s);
        return false;
    }
    if (!n1g_cpu_init(s)) {
        destroy_state(s);
        return false;
    }
    if (!n1g_boot_reset(s)) {
        destroy_state(s);
        return false;
    }
    if (!n1g_cpu_map_memory(s)) {
        destroy_state(s);
        return false;
    }
    return true;
}

enum {
    WEB_RESTART_REJECTED = 0,
    WEB_RESTART_SWITCHED = 1,
    WEB_RESTART_STOP = 2
};

static bool readable_file(const char *path) {
    if (!path || path[0] == '\0') return false;
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    fclose(file);
    return true;
}

static bool restart_images_ready(const n1g_opts_t *opts, char *err, size_t err_len) {
    if (opts->boot_mode == N1G_BOOT_FLASH) {
        if (!readable_file(opts->flash_path)) {
            snprintf(err, err_len, "Firmware image not found%s%s",
                     opts->flash_path ? ": " : "",
                     opts->flash_path ? opts->flash_path : "");
            return false;
        }
    } else if (!opts->firmware_from_disk) {
        if (!readable_file(opts->firmware_path)) {
            snprintf(err, err_len, "Firmware image not found%s%s",
                     opts->firmware_path ? ": " : "",
                     opts->firmware_path ? opts->firmware_path : "");
            return false;
        }
    }
    bool disk_is_pending_output = opts->disk_out_path && opts->disk_path &&
                                  strcmp(opts->disk_path, opts->disk_out_path) == 0;
    if (opts->disk_path && !disk_is_pending_output && !readable_file(opts->disk_path)) {
        snprintf(err, err_len, "Disk image not found: %s", opts->disk_path);
        return false;
    }
    return true;
}

static void pause_until_continued(n1g_state_t *s, uint64_t *saved_writes) {
    if (s->counters.disk_writes != *saved_writes && save_disk_output(s)) {
        *saved_writes = s->counters.disk_writes;
    }
    while (pause_requested && !stop_requested) {
        n1g_web_sleep_ms(50u);
    }
}

static int perform_web_restart(n1g_state_t *s, n1g_web_server_t *web, const char *preset,
                               bool *state_active, int *exit_code) {
    char err[192];
    n1g_opts_t next = make_restart_opts(s, preset);
    if (!restart_images_ready(&next, err, sizeof(err))) {
        n1g_web_note_restart_failure(web, err);
        n1g_info(s, "web restart rejected: %s", err);
        return WEB_RESTART_REJECTED;
    }
    if (!save_disk_output(s) || !save_pcf_state(s)) {
        n1g_web_note_restart_failure(web, "Could not save disk or PMU state");
        *exit_code = 1;
        return WEB_RESTART_STOP;
    }
    n1g_opts_t previous = s->opts;
    if (disk_output_active(&previous)) {
        previous.disk_path = previous.disk_out_path;
    }
    n1g_pcf_backup_t pcf_backup;
    n1g_dev_i2c_save_pcf(s, &pcf_backup);
    destroy_state(s);
    *state_active = false;
    if (!init_state(s, next)) {
        n1g_web_note_restart_failure(web, "Restart failed");
        if (!init_state(s, previous)) {
            *exit_code = 1;
            return WEB_RESTART_STOP;
        }
        n1g_dev_i2c_restore_pcf(s, &pcf_backup);
        *state_active = true;
        n1g_info(s, "web restart failed; restored the previous image");
        return WEB_RESTART_SWITCHED;
    }
    n1g_dev_i2c_restore_pcf(s, &pcf_backup);
    *state_active = true;
    n1g_web_clear_restart_error(web);
    return WEB_RESTART_SWITCHED;
}

static uint32_t read32_or_zero(n1g_state_t *s, uint32_t addr) {
    uint32_t value = 0;
    (void)n1g_ram_read(s, addr, 4, &value);
    return value;
}

static bool apple_sample_lcd_sized_buffer(n1g_state_t *s,
                                          uint32_t src,
                                          uint32_t *nonzero_words,
                                          uint64_t *hash) {
    const uint32_t bytes = N1G_LCD_W * N1G_LCD_H * 2u;
    *nonzero_words = 0;
    *hash = 1469598103934665603ull;
    for (uint32_t offset = 0; offset < bytes; offset += 4u) {
        uint32_t word = 0;
        if (!n1g_ram_read(s, src + offset, 4, &word)) {
            return false;
        }
        *hash ^= word;
        *hash *= 1099511628211ull;
        if (word != 0) {
            (*nonzero_words)++;
        }
    }
    return true;
}

static void apple_log_lcd_buffer_probes(n1g_state_t *s) {
    if (s->opts.profile != N1G_PROFILE_APPLE || !s->opts.verbose) {
        return;
    }

    const uint32_t active = read32_or_zero(s, 0x10705b48u);
    const uint32_t candidates[] = {
        read32_or_zero(s, active),
        read32_or_zero(s, active + 4u),
        read32_or_zero(s, 0x10705b38u),
        read32_or_zero(s, 0x10705b40u),
        read32_or_zero(s, 0x10705b44u),
        read32_or_zero(s, 0x10705b48u),
    };
    n1g_log(s,
            "apple_lcd_globals g5b38=0x%08x,0x%08x,0x%08x,0x%08x g5b48=0x%08x factory=0x%08x display=0x%08x",
            read32_or_zero(s, 0x10705b38u),
            read32_or_zero(s, 0x10705b3cu),
            read32_or_zero(s, 0x10705b40u),
            read32_or_zero(s, 0x10705b44u),
            active,
            read32_or_zero(s, 0x10705ba0u),
            read32_or_zero(s, 0x10707698u));

    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        uint32_t nz = 0;
        uint64_t hash = 0;
        if (candidates[i] == 0) {
            continue;
        }
        n1g_log(s,
                "apple_lcd_descriptor_candidate[%u] desc=0x%08x words=0x%08x,0x%08x,0x%08x,0x%08x,0x%08x,0x%08x",
                (unsigned)i,
                candidates[i],
                read32_or_zero(s, candidates[i]),
                read32_or_zero(s, candidates[i] + 4u),
                read32_or_zero(s, candidates[i] + 8u),
                read32_or_zero(s, candidates[i] + 12u),
                read32_or_zero(s, candidates[i] + 16u),
                read32_or_zero(s, candidates[i] + 20u));
        if (apple_sample_lcd_sized_buffer(s, candidates[i], &nz, &hash)) {
            n1g_log(s, "apple_lcd_candidate[%u] addr=0x%08x nonzero_words=%u hash=0x%016llx",
                    (unsigned)i, candidates[i], nz, (unsigned long long)hash);
        }
    }

    uint32_t best_addr[4] = {0};
    uint32_t best_nz[4] = {0};
    uint64_t best_hash[4] = {0};
    const uint32_t frame_bytes = N1G_LCD_W * N1G_LCD_H * 2u;
    for (uint32_t addr = 0x11f00000u; addr + frame_bytes <= 0x12000000u; addr += 0x1000u) {
        uint32_t nz = 0;
        uint64_t hash = 0;
        if (!apple_sample_lcd_sized_buffer(s, addr, &nz, &hash)) {
            continue;
        }
        for (size_t slot = 0; slot < 4; slot++) {
            if (nz <= best_nz[slot]) {
                continue;
            }
            for (size_t move = 3; move > slot; move--) {
                best_addr[move] = best_addr[move - 1u];
                best_nz[move] = best_nz[move - 1u];
                best_hash[move] = best_hash[move - 1u];
            }
            best_addr[slot] = addr;
            best_nz[slot] = nz;
            best_hash[slot] = hash;
            break;
        }
    }
    n1g_log(s,
            "apple_lcd_scan_high best=0x%08x/%u/0x%016llx 0x%08x/%u/0x%016llx 0x%08x/%u/0x%016llx 0x%08x/%u/0x%016llx",
            best_addr[0],
            best_nz[0],
            (unsigned long long)best_hash[0],
            best_addr[1],
            best_nz[1],
            (unsigned long long)best_hash[1],
            best_addr[2],
            best_nz[2],
            (unsigned long long)best_hash[2],
            best_addr[3],
            best_nz[3],
            (unsigned long long)best_hash[3]);
}

int main(int argc, char **argv) {
    n1g_state_t s;
    n1g_web_server_t web;
    memset(&s, 0, sizeof(s));
    memset(&web, 0, sizeof(web));
    n1g_opts_t opts = parse_args(argc, argv);
    infer_run_label(&opts);
    if (opts.disk_out_path) {
        opts.disk_seed_path = opts.disk_path;
        opts.disk_seed_label = opts.run_label;
    }
    signal(SIGINT, handle_stop_signal);
#ifdef SIGTERM
    signal(SIGTERM, handle_stop_signal);
#endif
#ifdef SIGPIPE
    /* The log reader may go away first; the final disk save must still run. */
    if (opts.disk_out_path) signal(SIGPIPE, SIG_IGN);
#endif
#ifdef SIGTSTP
    /* A paused process can be killed without warning, so SIGTSTP saves the
     * --disk-out image before idling until SIGCONT. On a terminal, Ctrl-Z
     * keeps its normal meaning. */
    if (opts.disk_out_path && opts.run_forever && !isatty(STDIN_FILENO) && !isatty(STDERR_FILENO)) {
        signal(SIGTSTP, handle_pause_signal);
        signal(SIGCONT, handle_pause_signal);
    }
#endif

    if (!init_state(&s, opts)) {
        return 1;
    }
    if (!load_pcf_state(&s)) {
        destroy_state(&s);
        return 1;
    }
    bool state_active = true;
    if (s.opts.web_enabled && !n1g_web_start(&s, &web, s.opts.web_port)) {
        destroy_state(&s);
        return 1;
    }

    int exit_code = 0;
    bool restart_now = false;
    bool power_wake_restart = false;
    bool web_restart_applied = false;
    char restart_preset[32] = {0};

run_image:
    do {
        restart_now = false;
        power_wake_restart = false;
        web_restart_applied = false;
        restart_preset[0] = '\0';
        n1g_host_profile_t host_profile;
        memset(&host_profile, 0, sizeof(host_profile));
        n1g_pacer_t pacer = {0};
        uint64_t saved_disk_writes = 0;
        if (s.opts.host_profile) {
            host_profile.started_ns = host_profile_now_ns();
        }
        n1g_info(&s, "start image=%s max_insns=%llu slice_insns=%u timer_divider=%u rtc_usec_per_tick=%u run_forever=%u map_flash_zero=%u virtual_memmap=%u",
                 s.opts.run_label ? s.opts.run_label : "custom",
                 (unsigned long long)s.opts.max_insns,
                 s.opts.slice_insns,
                 s.opts.timer_divider,
                 s.opts.rtc_usec_per_tick,
                 s.opts.run_forever ? 1u : 0u,
                 s.opts.map_flash_zero ? 1u : 0u,
                 s.opts.virtual_memmap ? 1u : 0u);
        if (s.opts.apple_diagnostics || s.opts.verbose || s.opts.trace_pc ||
            s.opts.trace_mmio || s.opts.host_profile) {
            n1g_info(&s,
                     "performance diagnostics enabled apple=%u verbose=%u trace_pc=%u trace_mmio=%u host_profile=%u",
                     s.opts.apple_diagnostics ? 1u : 0u,
                     s.opts.verbose ? 1u : 0u,
                     s.opts.trace_pc ? 1u : 0u,
                     s.opts.trace_mmio ? 1u : 0u,
                     s.opts.host_profile ? 1u : 0u);
        }
        uint64_t remaining = s.opts.max_insns;
        uint32_t last_active_cores = 0u;
        while ((s.opts.run_forever || remaining > 0) && !stop_requested) {
            if (pause_requested) {
                pause_until_continued(&s, &saved_disk_writes);
            }
            uint32_t slice = s.opts.slice_insns;
            if (!s.opts.run_forever && remaining < slice) {
                slice = (uint32_t)remaining;
            }
            uint64_t advance_ticks = s.opts.idle_fast_forward
                                         ? n1g_bus_idle_advance_limit(&s)
                                         : 1u;
            if (advance_ticks > 1u) {
                if (s.opts.web_enabled && n1g_web_urgent(&web)) advance_ticks = 1u;
                if (s.opts.input_script) {
                    uint64_t input_limit = s.input_script_state.wait_left;
                    if (input_limit == 0u) {
                        if (!n1g_input_script_done(&s.input_script_state)) {
                            advance_ticks = 1u;
                        }
                    } else if (advance_ticks > input_limit) {
                        advance_ticks = input_limit;
                    }
                }
                if (s.opts.web_enabled) {
                    uint64_t web_limit = 256u - (s.counters.device_ticks & 0xffu);
                    uint64_t before_web_poll = web_limit > 1u ? web_limit - 1u : 1u;
                    if (advance_ticks > before_web_poll) advance_ticks = before_web_poll;
                }
                if (!s.opts.run_forever) {
                    uint64_t remaining_ticks = (remaining + slice - 1u) / slice;
                    if (advance_ticks > remaining_ticks) advance_ticks = remaining_ticks;
                }
            }
            if (advance_ticks > 1u) {
                uint64_t scheduled = advance_ticks * slice;
                s.counters.scheduled_insns += scheduled;
                s.counters.halted_ticks += advance_ticks;
                uint64_t part_started_ns = s.opts.host_profile ? host_profile_now_ns() : 0;
                n1g_bus_advance(&s, advance_ticks);
                s.counters.timing_boundaries++;
                if (s.opts.host_profile) {
                    host_profile_add(&host_profile.bus_ns, part_started_ns);
                    host_profile.slices++;
                }
                if (s.opts.input_script) {
                    n1g_input_script_advance_wait(&s, advance_ticks);
                }
                if (!s.opts.run_forever) {
                    remaining = scheduled >= remaining ? 0u : remaining - scheduled;
                }
                if (s.i2c.pcf_wake_requests != 0u) {
                    restart_now = true;
                    power_wake_restart = true;
                    (void)snprintf(restart_preset, sizeof(restart_preset), "%s",
                                   current_preset(&s.opts));
                    break;
                }
                continue;
            }
            s.counters.scheduled_insns += slice;
            bool cpu_active = s.cpu[N1G_CORE_CPU].running && !s.cpu[N1G_CORE_CPU].halted;
            bool cop_active = s.cpu[N1G_CORE_COP].running && !s.cpu[N1G_CORE_COP].halted;
            if (cpu_active || cop_active) {
                s.counters.active_slices++;
            } else {
                s.counters.halted_ticks++;
            }
            uint64_t part_started_ns = 0;
            bool cores_ok = true;
            bool cores_shared_slice = cpu_active && cop_active;
            uint32_t left = slice;
            while (cores_ok && left > 0u) {
                bool both = s.cpu[N1G_CORE_CPU].running && !s.cpu[N1G_CORE_CPU].halted &&
                            s.cpu[N1G_CORE_COP].running && !s.cpu[N1G_CORE_COP].halted;
                uint32_t turn = both && left > DUAL_CORE_TURN_INSNS ? DUAL_CORE_TURN_INSNS : left;
                left -= turn;
                cores_shared_slice |= both;
                part_started_ns = s.opts.host_profile ? host_profile_now_ns() : 0;
                cores_ok = n1g_cpu_step_slice(&s, N1G_CORE_CPU, turn);
                if (s.opts.host_profile) {
                    host_profile_add(&host_profile.cpu_ns, part_started_ns);
                    host_profile.cpu_calls++;
                }
                if (cores_ok && !s.cpu[N1G_CORE_COP].halted) {
                    part_started_ns = s.opts.host_profile ? host_profile_now_ns() : 0;
                    cores_ok = n1g_cpu_step_slice(&s, N1G_CORE_COP, turn);
                    if (s.opts.host_profile) {
                        host_profile_add(&host_profile.cop_ns, part_started_ns);
                        host_profile.cop_calls++;
                    }
                }
            }
            if (cpu_active) {
                s.counters.cpu_slice_calls++;
            }
            if (cop_active) {
                s.counters.cop_slice_calls++;
            }
            if (!cores_ok) {
                break;
            }
            uint32_t active_cores = (cpu_active ? 1u : 0u) | (cop_active ? 2u : 0u);
            if (cores_shared_slice || active_cores != last_active_cores) {
                n1g_cpu_sync_fastram_code(&s);
            }
            last_active_cores = active_cores;
            part_started_ns = s.opts.host_profile ? host_profile_now_ns() : 0;
            n1g_bus_tick(&s);
            s.counters.timing_boundaries++;
            if (s.opts.host_profile) {
                host_profile_add(&host_profile.bus_ns, part_started_ns);
            }
            if (s.i2c.pcf_wake_requests != 0u) {
                restart_now = true;
                power_wake_restart = true;
                (void)snprintf(restart_preset, sizeof(restart_preset), "%s",
                               current_preset(&s.opts));
                break;
            }
            if (s.opts.input_script) {
                part_started_ns = s.opts.host_profile ? host_profile_now_ns() : 0;
                n1g_input_script_tick(&s);
                if (s.opts.host_profile) {
                    host_profile_add(&host_profile.input_ns, part_started_ns);
                }
            }
            if (s.opts.host_profile) {
                host_profile.slices++;
            }
            if (!s.opts.run_forever) {
                remaining -= slice;
            }
            if (s.opts.web_enabled && s.opts.run_forever &&
                (s.counters.device_ticks & 0xffu) == 0) {
                pace_to_wall_clock(&s, &pacer);
            }
            if (s.opts.web_enabled &&
                (n1g_web_urgent(&web) || (s.counters.device_ticks & 0xffu) == 0)) {
                part_started_ns = s.opts.host_profile ? host_profile_now_ns() : 0;
                n1g_web_poll(&s, &web, true);
                if (n1g_web_take_restart(&web, restart_preset, sizeof(restart_preset))) {
                    int restarted = perform_web_restart(&s, &web, restart_preset, &state_active, &exit_code);
                    if (s.opts.host_profile) {
                        host_profile_add(&host_profile.web_ns, part_started_ns);
                        host_profile.web_polls++;
                    }
                    if (restarted == WEB_RESTART_SWITCHED) {
                        restart_now = true;
                        web_restart_applied = true;
                        break;
                    }
                    if (restarted == WEB_RESTART_STOP) {
                        restart_now = false;
                        break;
                    }
                } else if (s.opts.host_profile) {
                    host_profile_add(&host_profile.web_ns, part_started_ns);
                    host_profile.web_polls++;
                }
            }
        }
        if (!state_active) break;
        if (s.opts.web_enabled) {
            uint64_t part_started_ns = s.opts.host_profile ? host_profile_now_ns() : 0;
            n1g_web_poll(&s, &web, false);
            if (!restart_now && n1g_web_take_restart(&web, restart_preset, sizeof(restart_preset))) {
                int restarted = perform_web_restart(&s, &web, restart_preset, &state_active, &exit_code);
                if (!state_active) break;
                if (restarted == WEB_RESTART_SWITCHED) {
                    restart_now = true;
                    web_restart_applied = true;
                } else if (restarted == WEB_RESTART_STOP) {
                    restart_now = false;
                }
            }
            if (state_active && s.opts.host_profile) {
                host_profile_add(&host_profile.web_ns, part_started_ns);
                host_profile.web_polls++;
            }
        }
        if (!state_active) break;
        if (s.opts.host_profile) {
            host_profile_report(&s, &host_profile);
        }

        if (!restart_now) {
            break;
        }
        if (web_restart_applied) {
            continue;
        }

        n1g_info(&s, "%s restart requested preset=%s",
                 power_wake_restart ? "pcf wake" : "web", restart_preset);
        if (!save_disk_output(&s)) {
            exit_code = 1;
            break;
        }
        if (!save_pcf_state(&s)) {
            exit_code = 1;
            break;
        }
        n1g_opts_t next = power_wake_restart
                              ? s.opts
                              : make_restart_opts(&s, restart_preset);
        n1g_pcf_backup_t pcf_backup;
        n1g_dev_i2c_save_pcf(&s, &pcf_backup);
        destroy_state(&s);
        state_active = false;
        if (!init_state(&s, next)) {
            exit_code = 1;
            break;
        }
        n1g_dev_i2c_restore_pcf(&s, &pcf_backup);
        state_active = true;
    } while (!stop_requested);

    if (!state_active) {
        n1g_web_stop(&web);
        return exit_code;
    }

    apple_log_lcd_buffer_probes(&s);
    n1g_dev_lcd2_write_ppm(&s, s.opts.ppm_path);
    if (s.opts.dump_set) {
        char line[512];
        int n = snprintf(line, sizeof(line), "dump32 addr=0x%08x", s.opts.dump_addr);
        for (uint32_t i = 0; i < s.opts.dump_count && n > 0 && (size_t)n < sizeof(line); i++) {
            uint32_t addr = s.opts.dump_addr + i * 4u;
            uint32_t value = n1g_bus_read(&s, N1G_CORE_CPU, addr, 4);
            n += snprintf(line + n, sizeof(line) - (size_t)n, " 0x%08x", value);
        }
        n1g_info(&s, "%s", line);
    }
    n1g_info(&s,
             "summary guest_insns=%llu scheduled_insns=%llu active_slices=%llu cpu_calls=%llu cop_calls=%llu halted_ticks=%llu fast_forwarded_ticks=%llu timing_boundaries=%llu ticks=%llu timer_usec=%u rtc_seconds=%llu pcf_lowbat=%u pcf_lowbat_events=%llu pcf_standby=%u mmio_callbacks=%llu mmio_r=%llu mmio_w=%llu unrouted_mmio=%llu/%llu lcd_words=%llu lcd_gram=%llu lcd_block=%llu lcd_overruns=%llu dma_lcd_transfers=%llu lcd_dma_accepts=%llu lcd_dma_mismatches=%llu lcd_dma_descriptor_pixels=%llu lcd_dma_block_pixels=%llu disk_reads=%llu disk_writes=%llu irq=%llu pc=0x%08x i2s_tx=%llu i2s_drained=%llu dma_audio_starts=%llu dma_audio_done=%llu dma_audio_bytes=%llu",
             (unsigned long long)s.counters.guest_insns,
             (unsigned long long)s.counters.scheduled_insns,
             (unsigned long long)s.counters.active_slices,
             (unsigned long long)s.counters.cpu_slice_calls,
             (unsigned long long)s.counters.cop_slice_calls,
             (unsigned long long)s.counters.halted_ticks,
             (unsigned long long)s.counters.fast_forwarded_ticks,
             (unsigned long long)s.counters.timing_boundaries,
             (unsigned long long)s.counters.device_ticks,
             s.timer.usec,
             (unsigned long long)s.i2c.rtc_last_second,
             s.i2c.pcf_low_battery ? 1u : 0u,
             (unsigned long long)s.i2c.pcf_low_battery_events,
             s.i2c.pcf_standby ? 1u : 0u,
             (unsigned long long)s.counters.mmio_callbacks,
             (unsigned long long)s.counters.mmio_reads,
             (unsigned long long)s.counters.mmio_writes,
             (unsigned long long)s.counters.unrouted_mmio_reads,
             (unsigned long long)s.counters.unrouted_mmio_writes,
             (unsigned long long)s.counters.lcd_words,
             (unsigned long long)s.lcd2.gram_pixels,
             (unsigned long long)s.lcd2.block_pixels,
             (unsigned long long)s.lcd2.block_overrun_words,
             (unsigned long long)(s.dma.lcd_transfers[0] + s.dma.lcd_transfers[1] +
                                  s.dma.lcd_transfers[2] + s.dma.lcd_transfers[3]),
             (unsigned long long)s.dma.lcd_geometry_accepts,
             (unsigned long long)s.dma.lcd_geometry_mismatches,
             (unsigned long long)s.dma.lcd_descriptor_pixels,
             (unsigned long long)s.dma.lcd_block_pixels,
             (unsigned long long)s.counters.disk_reads,
             (unsigned long long)s.counters.disk_writes,
             (unsigned long long)s.counters.irq_count,
             n1g_cpu_pc(&s, N1G_CORE_CPU),
             (unsigned long long)s.i2s.tx_halfwords,
             (unsigned long long)s.i2s.tx_drained_halfwords,
             (unsigned long long)(s.dma.ch[0].starts + s.dma.ch[1].starts + s.dma.ch[2].starts + s.dma.ch[3].starts),
             (unsigned long long)(s.dma.ch[0].completions + s.dma.ch[1].completions + s.dma.ch[2].completions + s.dma.ch[3].completions),
             (unsigned long long)(s.dma.ch[0].bytes_pushed + s.dma.ch[1].bytes_pushed + s.dma.ch[2].bytes_pushed + s.dma.ch[3].bytes_pushed));
    n1g_info(&s,
             "audio_output enabled=%u rate=%u stream=%u pcm=%llu nonzero=%llu silenced=%llu peak=%u underruns=%llu underrun_samples=%llu overruns=%llu dropped=%llu",
             s.i2c.wm8975_output_enabled ? 1u : 0u,
             s.i2s.pcm_sample_rate != 0u ? s.i2s.pcm_sample_rate : 44100u,
             s.i2s.pcm_stream_id,
             (unsigned long long)s.i2s.pcm_produced_halfwords,
             (unsigned long long)s.i2s.pcm_nonzero_halfwords,
             (unsigned long long)s.i2s.pcm_silenced_halfwords,
             s.i2s.pcm_peak,
             (unsigned long long)s.i2s.underruns,
             (unsigned long long)s.i2s.underrun_halfwords,
             (unsigned long long)s.i2s.tx_overruns,
             (unsigned long long)s.i2s.host_dropped_halfwords);
    n1g_info(&s,
             "backlight mode=%s on=%u level=%u pwm=0x%08x pulses=%llu up=%llu down=%llu gpio_l=0x%08x clicker=0x%08x active=%u period=%u duty=%u writes=%llu starts=%llu stops=%llu last_ticks=%llu",
             n1g_dev_backlight_mode(&s),
             n1g_dev_backlight_powered(&s) ? 1u : 0u,
             n1g_dev_backlight_level(&s),
             s.backlight.pwm_regs[0x10u / 4u],
             (unsigned long long)s.backlight.dimmer_pulses,
             (unsigned long long)s.backlight.dimmer_up_pulses,
             (unsigned long long)s.backlight.dimmer_down_pulses,
             s.gpio.regs[0x12cu / 4u],
             s.backlight.pwm_regs[0],
             s.backlight.clicker_enabled ? 1u : 0u,
             (unsigned)s.backlight.clicker_period,
             (unsigned)s.backlight.clicker_duty,
             (unsigned long long)s.backlight.clicker_writes,
             (unsigned long long)s.backlight.clicker_starts,
             (unsigned long long)s.backlight.clicker_stops,
             (unsigned long long)s.backlight.clicker_last_duration_ticks);
    if (s.i2c.addr_reads[0x08u] != 0u || s.i2c.addr_writes[0x08u] != 0u) {
        n1g_info(&s,
                 "pcf50605_state reads=%llu writes=%llu oocs=0x%02x int=0x%02x/0x%02x/0x%02x masks=0x%02x/0x%02x/0x%02x oocc1=0x%02x oocc1_writes=%llu standby_requests=%llu adc=%llu lowbat=%llu battery=%umV",
                 (unsigned long long)s.i2c.addr_reads[0x08u],
                 (unsigned long long)s.i2c.addr_writes[0x08u],
                 (unsigned)s.i2c.pcf_regs[0x01u],
                 (unsigned)s.i2c.pcf_regs[0x02u],
                 (unsigned)s.i2c.pcf_regs[0x03u],
                 (unsigned)s.i2c.pcf_regs[0x04u],
                 (unsigned)s.i2c.pcf_regs[0x05u],
                 (unsigned)s.i2c.pcf_regs[0x06u],
                 (unsigned)s.i2c.pcf_regs[0x07u],
                 (unsigned)s.i2c.pcf_regs[0x08u],
                 (unsigned long long)s.i2c.pcf_reg_writes[0x08u],
                 (unsigned long long)s.i2c.pcf_standby_requests,
                 (unsigned long long)s.i2c.pcf_adc_conversions,
                 (unsigned long long)s.i2c.pcf_low_battery_events,
                 n1g_dev_i2c_battery_mv(&s));
    }
    if (s.opts.verbose) {
        for (uint32_t addr = 0; addr < 128u; addr++) {
            if (s.i2c.addr_reads[addr] != 0u || s.i2c.addr_writes[addr] != 0u) {
                n1g_info(&s,
                         "i2c_summary addr=0x%02x reads=%llu writes=%llu",
                         addr,
                         (unsigned long long)s.i2c.addr_reads[addr],
                         (unsigned long long)s.i2c.addr_writes[addr]);
            }
        }
        if (s.i2c.addr_writes[0x1au] != 0u) {
            n1g_info(&s,
                     "wm8975_state writes=%llu resets=%llu mode=%s output=%u muted=%u sample_rate=%u interface=0x%03x control_rate=0x%03x power=0x%03x out1=0x%03x/0x%03x",
                     (unsigned long long)s.i2c.addr_writes[0x1au],
                     (unsigned long long)s.i2c.wm8975_resets,
                     s.i2c.wm8975_legacy_mode ? "legacy" : "native",
                     s.i2c.wm8975_output_enabled ? 1u : 0u,
                     (s.i2c.wm8975_regs[0x05u] & (1u << 3u)) != 0u ? 1u : 0u,
                     s.i2c.wm8975_sample_rate,
                     (unsigned)s.i2c.wm8975_regs[0x07u],
                     (unsigned)s.i2c.wm8975_regs[0x08u],
                     (unsigned)s.i2c.wm8975_regs[s.i2c.wm8975_legacy_mode ? 0x06u : 0x1au],
                     (unsigned)s.i2c.wm8975_regs[0x02u],
                     (unsigned)s.i2c.wm8975_regs[0x03u]);
        }
        for (uint32_t reg = 0; reg < 0x40u; reg++) {
            if (s.i2c.pcf_reg_reads[reg] != 0u || s.i2c.pcf_reg_writes[reg] != 0u) {
                n1g_info(&s,
                         "pcf50605_reg reg=0x%02x reads=%llu writes=%llu value=0x%02x",
                         reg,
                         (unsigned long long)s.i2c.pcf_reg_reads[reg],
                         (unsigned long long)s.i2c.pcf_reg_writes[reg],
                         (unsigned)s.i2c.pcf_regs[reg]);
            }
        }
    }
    n1g_info(&s,
             "cores cpu_pc=0x%08x cop_pc=0x%08x cpu_halted=%u cop_halted=%u cpu_ctl=0x%08x cop_ctl=0x%08x cpu_insns=%llu cop_insns=%llu",
             n1g_cpu_pc(&s, N1G_CORE_CPU),
             n1g_cpu_pc(&s, N1G_CORE_COP),
             s.cpu[N1G_CORE_CPU].halted ? 1u : 0u,
             s.cpu[N1G_CORE_COP].halted ? 1u : 0u,
             s.cpucon.ctl[N1G_CORE_CPU],
             s.cpucon.ctl[N1G_CORE_COP],
             (unsigned long long)s.cpu[N1G_CORE_CPU].guest_insns,
             (unsigned long long)s.cpu[N1G_CORE_COP].guest_insns);
    n1g_info(&s,
             "lcd_state window=%u,%u-%u,%u cursor=%u,%u block_starts=%llu last_block_cursor=%u,%u cursor_sets=%llu window_sets=%llu",
             s.lcd2.window_x0,
             s.lcd2.window_y0,
             s.lcd2.window_x1,
             s.lcd2.window_y1,
             s.lcd2.cursor_x,
             s.lcd2.cursor_y,
             (unsigned long long)s.lcd2.block_starts,
             s.lcd2.last_block_cursor_x,
             s.lcd2.last_block_cursor_y,
             (unsigned long long)s.lcd2.cursor_sets,
             (unsigned long long)s.lcd2.window_sets);
    if (s.opts.profile == N1G_PROFILE_APPLE) {
        uint32_t active = read32_or_zero(&s, 0x10705b48u);
        uint32_t queue_slot = read32_or_zero(&s, 0x10743194u);
        n1g_info(&s,
                "apple_pc_hist plateau_24dxx=%llu event_2a=%llu ui_483xx=%llu timers_99dxx=%llu mp3_c8cxx=%llu event_cb_1526xx=%llu task_1bdxx=%llu fs_1c42xx=%llu other_fw=%llu other=%llu",
                (unsigned long long)s.counters.apple_pc_hits[0],
                (unsigned long long)s.counters.apple_pc_hits[1],
                (unsigned long long)s.counters.apple_pc_hits[2],
                (unsigned long long)s.counters.apple_pc_hits[3],
                (unsigned long long)s.counters.apple_pc_hits[4],
                (unsigned long long)s.counters.apple_pc_hits[5],
                (unsigned long long)s.counters.apple_pc_hits[6],
                (unsigned long long)s.counters.apple_pc_hits[7],
                (unsigned long long)s.counters.apple_pc_hits[8],
                (unsigned long long)s.counters.apple_pc_hits[9]);
        n1g_info(&s,
                "apple_ui_hits create_24c48=%llu create_25024=%llu queue_send_32840=%llu msg_post_48060=%llu msg_done_480ac=%llu lang_loop_4ee20=%llu lang_post_4eeb4=%llu view_deliver_5410c=%llu lcd_dirty_53b18=%llu ui_qread_d0bb4=%llu ui_gate_d0c54=%llu subscriber_reg_17d260=%llu post_wait_48098=%llu sched14_1c5188=%llu sched_run_1c5808=%llu dispatch_ret_1c6078=%llu",
                (unsigned long long)s.counters.apple_ui_hits[0],
                (unsigned long long)s.counters.apple_ui_hits[1],
                (unsigned long long)s.counters.apple_ui_hits[2],
                (unsigned long long)s.counters.apple_ui_hits[3],
                (unsigned long long)s.counters.apple_ui_hits[4],
                (unsigned long long)s.counters.apple_ui_hits[5],
                (unsigned long long)s.counters.apple_ui_hits[6],
                (unsigned long long)s.counters.apple_ui_hits[7],
                (unsigned long long)s.counters.apple_ui_hits[8],
                (unsigned long long)s.counters.apple_ui_hits[9],
                (unsigned long long)s.counters.apple_ui_hits[10],
                (unsigned long long)s.counters.apple_ui_hits[11],
                (unsigned long long)s.counters.apple_ui_hits[12],
                (unsigned long long)s.counters.apple_ui_hits[13],
                (unsigned long long)s.counters.apple_ui_hits[14],
                (unsigned long long)s.counters.apple_ui_hits[15]);
        n1g_info(&s,
                "apple_preferences hits dirty=%llu check=%llu wrapper=%llu writer=%llu open=%llu write=%llu clear_pre=%llu clear_post=%llu sync=%llu disk_writes=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu dirty_bytes=%u,%u,%u,%u,%u,%u,%u,%u,%u",
                (unsigned long long)s.counters.apple_preferences_hits[0],
                (unsigned long long)s.counters.apple_preferences_hits[1],
                (unsigned long long)s.counters.apple_preferences_hits[2],
                (unsigned long long)s.counters.apple_preferences_hits[3],
                (unsigned long long)s.counters.apple_preferences_hits[4],
                (unsigned long long)s.counters.apple_preferences_hits[5],
                (unsigned long long)s.counters.apple_preferences_hits[6],
                (unsigned long long)s.counters.apple_preferences_hits[7],
                (unsigned long long)s.counters.apple_preferences_hits[8],
                (unsigned long long)s.counters.apple_preferences_disk_writes[0],
                (unsigned long long)s.counters.apple_preferences_disk_writes[1],
                (unsigned long long)s.counters.apple_preferences_disk_writes[2],
                (unsigned long long)s.counters.apple_preferences_disk_writes[3],
                (unsigned long long)s.counters.apple_preferences_disk_writes[4],
                (unsigned long long)s.counters.apple_preferences_disk_writes[5],
                (unsigned long long)s.counters.apple_preferences_disk_writes[6],
                (unsigned long long)s.counters.apple_preferences_disk_writes[7],
                (unsigned long long)s.counters.apple_preferences_disk_writes[8],
                s.counters.apple_preferences_last[0][7],
                s.counters.apple_preferences_last[1][7],
                s.counters.apple_preferences_last[2][7],
                s.counters.apple_preferences_last[3][7],
                s.counters.apple_preferences_last[4][7],
                s.counters.apple_preferences_last[5][7],
                s.counters.apple_preferences_last[6][7],
                s.counters.apple_preferences_last[7][7],
                s.counters.apple_preferences_last[8][7]);
        n1g_info(&s,
                "apple_power hits handler=%llu gesture=%llu classify=%llu filter=%llu menu_key=%llu idle=%llu power_timeout=%llu transition=%llu ui_shutdown=%llu pwrp_entry=%llu pwrp_handle=%llu display_arm=%llu display_callback=%llu timer_dispatch=%llu display_dispatch=%llu transition7=%llu predicate=%llu media=%llu global=%llu false=%llu true=%llu sm_dispatch=%llu sm_result=%llu prefs_guard=%llu gate_result=%llu checker_call=%llu gate_query=%llu gate_response=%llu gate_release=%llu gate_init=%llu pwrp_post=%llu pwrp_broadcast=%llu pwrp_count=%llu pwrp_callback=%llu guard_values=0x%08x,0x%08x,0x%08x gate_values=%u,%u,%u pwrp_values=0x%08x,0x%08x,0x%08x,%u,0x%08x event_types=%u,%u,%u predicate_values=0x%08x,0x%08x,%u,%u sm_values=%u,0x%08x,0x%08x,%u,0x%08x,0x%08x",
                (unsigned long long)s.counters.apple_power_hits[0],
                (unsigned long long)s.counters.apple_power_hits[1],
                (unsigned long long)s.counters.apple_power_hits[2],
                (unsigned long long)s.counters.apple_power_hits[3],
                (unsigned long long)s.counters.apple_power_hits[4],
                (unsigned long long)s.counters.apple_power_hits[5],
                (unsigned long long)s.counters.apple_power_hits[6],
                (unsigned long long)s.counters.apple_power_hits[7],
                (unsigned long long)s.counters.apple_power_hits[8],
                (unsigned long long)s.counters.apple_power_hits[9],
                (unsigned long long)s.counters.apple_power_hits[10],
                (unsigned long long)s.counters.apple_power_hits[11],
                (unsigned long long)s.counters.apple_power_hits[12],
                (unsigned long long)s.counters.apple_power_hits[13],
                (unsigned long long)s.counters.apple_power_hits[14],
                (unsigned long long)s.counters.apple_power_hits[15],
                (unsigned long long)s.counters.apple_power_hits[16],
                (unsigned long long)s.counters.apple_power_hits[17],
                (unsigned long long)s.counters.apple_power_hits[18],
                (unsigned long long)s.counters.apple_power_hits[19],
                (unsigned long long)s.counters.apple_power_hits[20],
                (unsigned long long)s.counters.apple_power_hits[21],
                (unsigned long long)s.counters.apple_power_hits[22],
                (unsigned long long)s.counters.apple_power_hits[23],
                (unsigned long long)s.counters.apple_power_hits[24],
                (unsigned long long)s.counters.apple_power_hits[25],
                (unsigned long long)s.counters.apple_power_hits[26],
                (unsigned long long)s.counters.apple_power_hits[27],
                (unsigned long long)s.counters.apple_power_hits[28],
                (unsigned long long)s.counters.apple_power_hits[29],
                (unsigned long long)s.counters.apple_power_hits[30],
                (unsigned long long)s.counters.apple_power_hits[31],
                (unsigned long long)s.counters.apple_power_hits[32],
                (unsigned long long)s.counters.apple_power_hits[33],
                s.counters.apple_power_last[23][0],
                s.counters.apple_power_last[24][0],
                s.counters.apple_power_last[25][0],
                s.counters.apple_power_last[27][1],
                s.counters.apple_power_last[28][1],
                s.counters.apple_power_last[29][1],
                s.counters.apple_power_last[30][0],
                s.counters.apple_power_last[31][0],
                s.counters.apple_power_last[32][2],
                s.counters.apple_power_last[32][3],
                s.counters.apple_power_last[33][5],
                s.counters.apple_power_last[0][4],
                s.counters.apple_power_last[1][4],
                s.counters.apple_power_last[2][4],
                s.counters.apple_power_last[16][4],
                s.counters.apple_power_last[16][5],
                s.counters.apple_power_last[17][0],
                s.counters.apple_power_last[18][0],
                s.counters.apple_power_last[21][2],
                s.counters.apple_power_last[21][4],
                s.counters.apple_power_last[21][5],
                s.counters.apple_power_last[22][0],
                s.counters.apple_power_last[22][5],
                s.counters.apple_power_last[22][6]);
        if (s.counters.apple_handoff_seen) {
            const bool handoff_ok =
                s.counters.apple_handoff_tag == 0x53797349u &&
                s.counters.apple_handoff_sysinfo_ram;
            n1g_info(&s,
                    "apple_handoff status=%s pc=0x%08x slot=0x%08x tag=0x%08x sysinfo=0x%08x sysinfo_ram=%u sysinfo_e0=0x%08x sysinfo_e4=0x%08x",
                    handoff_ok ? "ok" : "missing-native-boot-metadata",
                    s.counters.apple_handoff_pc,
                    s.counters.apple_handoff_slot,
                    s.counters.apple_handoff_tag,
                    s.counters.apple_handoff_sysinfo,
                    s.counters.apple_handoff_sysinfo_ram ? 1u : 0u,
                    s.counters.apple_handoff_sysinfo_e0,
                    s.counters.apple_handoff_sysinfo_e4);
        }
        n1g_info(&s,
                "apple_input_hits isr_raw_1c6538=%llu isr_store_1c6574=%llu wake_2a058=%llu evq_post_b3468=%llu evq_got_b3508=%llu ui_qread_d0bb4=%llu lang_loop_4ee20=%llu lang_event_4ee44=%llu lang_scroll_4ee58=%llu lang_accept_4eec8=%llu select_24db4=%llu lang_post_4eeb4=%llu",
                (unsigned long long)s.counters.apple_input_hits[0],
                (unsigned long long)s.counters.apple_input_hits[1],
                (unsigned long long)s.counters.apple_input_hits[2],
                (unsigned long long)s.counters.apple_input_hits[3],
                (unsigned long long)s.counters.apple_input_hits[4],
                (unsigned long long)s.counters.apple_input_hits[5],
                (unsigned long long)s.counters.apple_input_hits[6],
                (unsigned long long)s.counters.apple_input_hits[7],
                (unsigned long long)s.counters.apple_input_hits[8],
                (unsigned long long)s.counters.apple_input_hits[9],
                (unsigned long long)s.counters.apple_input_hits[10],
                (unsigned long long)s.counters.apple_input_hits[11]);
        n1g_info(&s,
                "apple_input_last isr_raw=r0:0x%08x r1:0x%08x raw:0x%08x isr_store=buttons:0x%08x wheel:0x%08x state:0x%08x wake=r0:0x%08x r1:0x%08x lr:0x%08x lang_event=r4:0x%08x kind:0x%08x w28:0x%08x w30:0x%08x accept=r4:0x%08x kind:0x%08x w28:0x%08x w30:0x%08x select=r4:0x%08x kind:0x%08x w28:0x%08x w30:0x%08x",
                s.counters.apple_input_last[0][0],
                s.counters.apple_input_last[0][1],
                s.counters.apple_input_last[0][7],
                s.counters.apple_input_last[1][5],
                s.counters.apple_input_last[1][6],
                s.counters.apple_input_last[1][7],
                s.counters.apple_input_last[2][0],
                s.counters.apple_input_last[2][1],
                s.counters.apple_input_last[2][6],
                s.counters.apple_input_last[7][4],
                s.counters.apple_input_last[7][5],
                s.counters.apple_input_last[7][6],
                s.counters.apple_input_last[7][7],
                s.counters.apple_input_last[9][4],
                s.counters.apple_input_last[9][5],
                s.counters.apple_input_last[9][6],
                s.counters.apple_input_last[9][7],
                s.counters.apple_input_last[10][4],
                s.counters.apple_input_last[10][5],
                s.counters.apple_input_last[10][6],
                s.counters.apple_input_last[10][7]);
        n1g_info(&s,
                "apple_input_task_hits task_entry_1caa50=%llu wait_1caa7c=%llu woke_1caa84=%llu keypost_2fd0c=%llu gate1_2fd60=%llu gate2_2fd70=%llu gate3_2fd84=%llu gate4_2fd9c=%llu keypost_send_2fda8=%llu evq_dispatch_b32b8=%llu evq_handler_b32e4=%llu evq_ret_b32ec=%llu evq_forward_b330c=%llu msg_post_48060=%llu queue_send_32840=%llu ui_dispatch_d0c58=%llu",
                (unsigned long long)s.counters.apple_input_task_hits[0],
                (unsigned long long)s.counters.apple_input_task_hits[1],
                (unsigned long long)s.counters.apple_input_task_hits[2],
                (unsigned long long)s.counters.apple_input_task_hits[3],
                (unsigned long long)s.counters.apple_input_task_hits[4],
                (unsigned long long)s.counters.apple_input_task_hits[5],
                (unsigned long long)s.counters.apple_input_task_hits[6],
                (unsigned long long)s.counters.apple_input_task_hits[7],
                (unsigned long long)s.counters.apple_input_task_hits[8],
                (unsigned long long)s.counters.apple_input_task_hits[9],
                (unsigned long long)s.counters.apple_input_task_hits[10],
                (unsigned long long)s.counters.apple_input_task_hits[11],
                (unsigned long long)s.counters.apple_input_task_hits[12],
                (unsigned long long)s.counters.apple_input_task_hits[13],
                (unsigned long long)s.counters.apple_input_task_hits[14],
                (unsigned long long)s.counters.apple_input_task_hits[15]);
        n1g_info(&s,
                "apple_input_task_last wait=r0:0x%08x id:0x%08x woke=r0:0x%08x id:0x%08x keypost=r0:0x%08x r1:0x%08x send=r0:0x%08x r1:0x%08x queue=0x%08x payload=0x%08x p0=0x%08x p1=0x%08x ui_evt=0x%08x kind=0x%08x code=0x%08x",
                s.counters.apple_input_task_last[1][0],
                s.counters.apple_input_task_last[1][1],
                s.counters.apple_input_task_last[2][0],
                s.counters.apple_input_task_last[2][1],
                s.counters.apple_input_task_last[3][0],
                s.counters.apple_input_task_last[3][1],
                s.counters.apple_input_task_last[8][0],
                s.counters.apple_input_task_last[8][1],
                s.counters.apple_input_task_last[14][0],
                s.counters.apple_input_task_last[14][1],
                s.counters.apple_input_task_last[14][6],
                s.counters.apple_input_task_last[14][7],
                s.counters.apple_input_task_last[15][5],
                s.counters.apple_input_task_last[15][6],
                s.counters.apple_input_task_last[15][7]);
        n1g_info(&s,
                "apple_key_gate writes=%llu last_pc=0x%08x addr=0x%08x size=%u value=0x%08x r0=0x%08x r1=0x%08x lr=0x%08x bytes68=0x%08x bytes6c=0x%08x",
                (unsigned long long)s.counters.apple_key_gate_writes,
                s.counters.apple_key_gate_last[0],
                s.counters.apple_key_gate_last[1],
                s.counters.apple_key_gate_last[2],
                s.counters.apple_key_gate_last[3],
                s.counters.apple_key_gate_last[4],
                s.counters.apple_key_gate_last[5],
                s.counters.apple_key_gate_last[6],
                s.counters.apple_key_gate_last[7],
                s.counters.apple_key_gate_bytes);
        n1g_info(&s,
                "apple_ui_ready hits_483b8=%llu entry_4a404=%llu precall_4a410=%llu store_4a41c=%llu post_4a420=%llu bytes68=0x%08x bytes6c=0x%08x store_lr=0x%08x entry_lr=0x%08x",
                (unsigned long long)s.counters.apple_ui_ready_hits[0],
                (unsigned long long)s.counters.apple_ui_ready_hits[1],
                (unsigned long long)s.counters.apple_ui_ready_hits[2],
                (unsigned long long)s.counters.apple_ui_ready_hits[3],
                (unsigned long long)s.counters.apple_ui_ready_hits[4],
                s.counters.apple_ui_ready_bytes68,
                s.counters.apple_ui_ready_bytes6c,
                s.counters.apple_ui_ready_last[3][7],
                s.counters.apple_ui_ready_last[1][7]);
        n1g_info(&s,
                "apple_work_pool hits_b310c=%llu alloc_835b4=%llu gate_d0c54=%llu dispatch_d0c58=%llu pass_d0c5c=%llu guard_d0c68=%llu handler_load_d0c78=%llu handler_bx_d0c90=%llu head=0x%08x words=0x%08x,0x%08x,0x%08x,0x%08x branch_obj=0x%08x stale_r1=0x%08x dispatch_r4=0x%08x handler=0x%08x dispatch_lr=0x%08x",
                (unsigned long long)s.counters.apple_work_pool_hits[0],
                (unsigned long long)s.counters.apple_work_pool_hits[1],
                (unsigned long long)s.counters.apple_work_pool_hits[2],
                (unsigned long long)s.counters.apple_work_pool_hits[3],
                (unsigned long long)s.counters.apple_work_pool_hits[4],
                (unsigned long long)s.counters.apple_work_pool_hits[5],
                (unsigned long long)s.counters.apple_work_pool_hits[6],
                (unsigned long long)s.counters.apple_work_pool_hits[7],
                s.counters.apple_work_pool_head,
                s.counters.apple_work_pool_words[0],
                s.counters.apple_work_pool_words[1],
                s.counters.apple_work_pool_words[2],
                s.counters.apple_work_pool_words[3],
                s.counters.apple_work_pool_last[3][0],
                s.counters.apple_work_pool_last[3][1],
                s.counters.apple_work_pool_last[3][4],
                s.counters.apple_work_pool_last[7][3],
                s.counters.apple_work_pool_last[3][7]);
        n1g_info(&s,
                "apple_ui_branch hits_4ec94=%llu load_4eca0=%llu dispatch_25398=%llu select_24db4=%llu accept_24e20=%llu tail_24f08=%llu lang_accept_4eec8=%llu lang_event_4ee44=%llu obj=0x%08x obj_words=0x%08x,0x%08x,0x%08x,0x%08x dispatch_r0=0x%08x dispatch_r4=0x%08x select_kind=0x%08x select_w30=0x%08x accept_kind=0x%08x accept_w30=0x%08x",
                (unsigned long long)s.counters.apple_ui_branch_hits[0],
                (unsigned long long)s.counters.apple_ui_branch_hits[1],
                (unsigned long long)s.counters.apple_ui_branch_hits[2],
                (unsigned long long)s.counters.apple_ui_branch_hits[3],
                (unsigned long long)s.counters.apple_ui_branch_hits[4],
                (unsigned long long)s.counters.apple_ui_branch_hits[5],
                (unsigned long long)s.counters.apple_ui_branch_hits[6],
                (unsigned long long)s.counters.apple_ui_branch_hits[7],
                s.counters.apple_ui_branch_last[0][0],
                s.counters.apple_ui_branch_words[0][0],
                s.counters.apple_ui_branch_words[0][1],
                s.counters.apple_ui_branch_words[0][2],
                s.counters.apple_ui_branch_words[0][3],
                s.counters.apple_ui_branch_last[2][0],
                s.counters.apple_ui_branch_last[2][4],
                s.counters.apple_ui_branch_words[3][3],
                s.counters.apple_ui_branch_last[3][3],
                s.counters.apple_ui_branch_words[4][3],
                s.counters.apple_ui_branch_last[4][3]);
        n1g_info(&s,
                "apple_ui_dispatch post_2539c=%llu loaded_253a0=%llu branch_253a4=%llu objtab_2a8b0=%llu cmp_2a8d4=%llu found_2a8ec=%llu clear_2a91c=%llu post_2a944=%llu obj=0x%08x obj_words=0x%08x,0x%08x,0x%08x,0x%08x vt=0x%08x,0x%08x,0x%08x,0x%08x objtab_r0=0x%08x objtab_r1=0x%08x objtab_lr=0x%08x",
                (unsigned long long)s.counters.apple_ui_dispatch_hits[0],
                (unsigned long long)s.counters.apple_ui_dispatch_hits[1],
                (unsigned long long)s.counters.apple_ui_dispatch_hits[2],
                (unsigned long long)s.counters.apple_ui_dispatch_hits[3],
                (unsigned long long)s.counters.apple_ui_dispatch_hits[4],
                (unsigned long long)s.counters.apple_ui_dispatch_hits[5],
                (unsigned long long)s.counters.apple_ui_dispatch_hits[6],
                (unsigned long long)s.counters.apple_ui_dispatch_hits[7],
                s.counters.apple_ui_dispatch_last[2][0],
                s.counters.apple_ui_dispatch_words[2][0],
                s.counters.apple_ui_dispatch_words[2][1],
                s.counters.apple_ui_dispatch_words[2][2],
                s.counters.apple_ui_dispatch_words[2][3],
                s.counters.apple_ui_dispatch_words[2][4],
                s.counters.apple_ui_dispatch_words[2][5],
                s.counters.apple_ui_dispatch_words[2][6],
                s.counters.apple_ui_dispatch_words[2][7],
                s.counters.apple_ui_dispatch_last[3][0],
                s.counters.apple_ui_dispatch_last[3][1],
                s.counters.apple_ui_dispatch_last[3][7]);
        n1g_info(&s,
                "apple_lcd_task_hits entry_53580=%llu e53584=%llu e53588=%llu e53590=%llu e53594=%llu e535a0=%llu e535a4=%llu q_53b04=%llu q_53b08=%llu q_53b0c=%llu q_53b10=%llu q_53b14=%llu dirty_53b18=%llu post_53b20=%llu submit_53b38=%llu wait_53db8=%llu flush_53f28=%llu flush_53f30=%llu",
                (unsigned long long)s.counters.apple_lcd_task_hits[0],
                (unsigned long long)s.counters.apple_lcd_task_hits[1],
                (unsigned long long)s.counters.apple_lcd_task_hits[2],
                (unsigned long long)s.counters.apple_lcd_task_hits[3],
                (unsigned long long)s.counters.apple_lcd_task_hits[4],
                (unsigned long long)s.counters.apple_lcd_task_hits[5],
                (unsigned long long)s.counters.apple_lcd_task_hits[6],
                (unsigned long long)s.counters.apple_lcd_task_hits[7],
                (unsigned long long)s.counters.apple_lcd_task_hits[8],
                (unsigned long long)s.counters.apple_lcd_task_hits[9],
                (unsigned long long)s.counters.apple_lcd_task_hits[10],
                (unsigned long long)s.counters.apple_lcd_task_hits[11],
                (unsigned long long)s.counters.apple_lcd_task_hits[12],
                (unsigned long long)s.counters.apple_lcd_task_hits[13],
                (unsigned long long)s.counters.apple_lcd_task_hits[14],
                (unsigned long long)s.counters.apple_lcd_task_hits[15],
                (unsigned long long)s.counters.apple_lcd_task_hits[16],
                (unsigned long long)s.counters.apple_lcd_task_hits[17]);
        n1g_info(&s,
                "apple_lcd_path_hits q_wait_53b20=%llu q_after_53b28=%llu q_cmp_53b30=%llu q_empty_53b34=%llu submit_53b38=%llu link_255a4=%llu link_after_255b0=%llu link_store_255b4=%llu lookup_25274=%llu dirty_4b74c=%llu wait_45dfc=%llu reset_45e6c=%llu",
                (unsigned long long)s.counters.apple_lcd_path_hits[0],
                (unsigned long long)s.counters.apple_lcd_path_hits[1],
                (unsigned long long)s.counters.apple_lcd_path_hits[2],
                (unsigned long long)s.counters.apple_lcd_path_hits[3],
                (unsigned long long)s.counters.apple_lcd_path_hits[4],
                (unsigned long long)s.counters.apple_lcd_path_hits[5],
                (unsigned long long)s.counters.apple_lcd_path_hits[6],
                (unsigned long long)s.counters.apple_lcd_path_hits[7],
                (unsigned long long)s.counters.apple_lcd_path_hits[8],
                (unsigned long long)s.counters.apple_lcd_path_hits[9],
                (unsigned long long)s.counters.apple_lcd_path_hits[10],
                (unsigned long long)s.counters.apple_lcd_path_hits[11]);
        n1g_info(&s,
                "apple_lcd_path_last q_after_53b28=r0:0x%08x r1:0x%08x r2:0x%08x r3:0x%08x r4:0x%08x lr:0x%08x q_cmp_53b30=r0:0x%08x r1:0x%08x r2:0x%08x r3:0x%08x r4:0x%08x lr:0x%08x link_after_255b0=r0:0x%08x r1:0x%08x r2:0x%08x r3:0x%08x r4:0x%08x lr:0x%08x link_store_255b4=r0:0x%08x r1:0x%08x r2:0x%08x r3:0x%08x r4:0x%08x lr:0x%08x active_plus8=0x%08x",
                s.counters.apple_lcd_path_last[1][0],
                s.counters.apple_lcd_path_last[1][1],
                s.counters.apple_lcd_path_last[1][2],
                s.counters.apple_lcd_path_last[1][3],
                s.counters.apple_lcd_path_last[1][4],
                s.counters.apple_lcd_path_last[1][5],
                s.counters.apple_lcd_path_last[2][0],
                s.counters.apple_lcd_path_last[2][1],
                s.counters.apple_lcd_path_last[2][2],
                s.counters.apple_lcd_path_last[2][3],
                s.counters.apple_lcd_path_last[2][4],
                s.counters.apple_lcd_path_last[2][5],
                s.counters.apple_lcd_path_last[6][0],
                s.counters.apple_lcd_path_last[6][1],
                s.counters.apple_lcd_path_last[6][2],
                s.counters.apple_lcd_path_last[6][3],
                s.counters.apple_lcd_path_last[6][4],
                s.counters.apple_lcd_path_last[6][5],
                s.counters.apple_lcd_path_last[7][0],
                s.counters.apple_lcd_path_last[7][1],
                s.counters.apple_lcd_path_last[7][2],
                s.counters.apple_lcd_path_last[7][3],
                s.counters.apple_lcd_path_last[7][4],
                s.counters.apple_lcd_path_last[7][5],
                read32_or_zero(&s, active + 8u));
        n1g_info(&s,
                "apple_lcd_producer_hits enter_540a0=%llu pre_54104=%llu call_54108=%llu deliver_5410c=%llu enqueue_a_54194=%llu enqueue_b_541ac=%llu branch_541cc=%llu store_541d4=%llu tail_541dc=%llu post_54208=%llu exit_54210=%llu",
                (unsigned long long)s.counters.apple_lcd_producer_hits[0],
                (unsigned long long)s.counters.apple_lcd_producer_hits[1],
                (unsigned long long)s.counters.apple_lcd_producer_hits[2],
                (unsigned long long)s.counters.apple_lcd_producer_hits[3],
                (unsigned long long)s.counters.apple_lcd_producer_hits[4],
                (unsigned long long)s.counters.apple_lcd_producer_hits[5],
                (unsigned long long)s.counters.apple_lcd_producer_hits[6],
                (unsigned long long)s.counters.apple_lcd_producer_hits[7],
                (unsigned long long)s.counters.apple_lcd_producer_hits[8],
                (unsigned long long)s.counters.apple_lcd_producer_hits[9],
                (unsigned long long)s.counters.apple_lcd_producer_hits[10]);
        n1g_info(&s,
                "apple_lcd_producer_last deliver_5410c=r0:0x%08x r1:0x%08x r2:0x%08x r3:0x%08x r4:0x%08x r5:0x%08x sp:0x%08x lr:0x%08x enqueue_a_54194=r0:0x%08x r1:0x%08x r2:0x%08x r3:0x%08x r4:0x%08x r5:0x%08x sp:0x%08x lr:0x%08x tail_541dc=r0:0x%08x r1:0x%08x r2:0x%08x r3:0x%08x r4:0x%08x r5:0x%08x sp:0x%08x lr:0x%08x",
                s.counters.apple_lcd_producer_last[3][0],
                s.counters.apple_lcd_producer_last[3][1],
                s.counters.apple_lcd_producer_last[3][2],
                s.counters.apple_lcd_producer_last[3][3],
                s.counters.apple_lcd_producer_last[3][4],
                s.counters.apple_lcd_producer_last[3][5],
                s.counters.apple_lcd_producer_last[3][6],
                s.counters.apple_lcd_producer_last[3][7],
                s.counters.apple_lcd_producer_last[4][0],
                s.counters.apple_lcd_producer_last[4][1],
                s.counters.apple_lcd_producer_last[4][2],
                s.counters.apple_lcd_producer_last[4][3],
                s.counters.apple_lcd_producer_last[4][4],
                s.counters.apple_lcd_producer_last[4][5],
                s.counters.apple_lcd_producer_last[4][6],
                s.counters.apple_lcd_producer_last[4][7],
                s.counters.apple_lcd_producer_last[8][0],
                s.counters.apple_lcd_producer_last[8][1],
                s.counters.apple_lcd_producer_last[8][2],
                s.counters.apple_lcd_producer_last[8][3],
                s.counters.apple_lcd_producer_last[8][4],
                s.counters.apple_lcd_producer_last[8][5],
                s.counters.apple_lcd_producer_last[8][6],
                s.counters.apple_lcd_producer_last[8][7]);
        n1g_info(&s,
                "apple_exit active=0x%08x active_words=0x%08x,0x%08x,0x%08x,0x%08x,0x%08x,0x%08x queue_slot=0x%08x queue_head=0x%08x timer=0x%08x,0x%08x,0x%08x,0x%08x intc_cpu=0x%08x/0x%08x/0x%08x/0x%08x intc_cop=0x%08x/0x%08x/0x%08x/0x%08x",
                active,
                read32_or_zero(&s, active),
                read32_or_zero(&s, active + 4u),
                read32_or_zero(&s, active + 8u),
                read32_or_zero(&s, active + 12u),
                read32_or_zero(&s, active + 16u),
                read32_or_zero(&s, active + 20u),
                queue_slot,
                read32_or_zero(&s, queue_slot),
                s.timer.cfg[0],
                s.timer.val[0],
                s.timer.cfg[1],
                s.timer.val[1],
                s.intc.cpu_status,
                s.intc.cpu_enable,
                s.intc.hi_cpu_status,
                s.intc.hi_cpu_enable,
                s.intc.cop_status,
                s.intc.cop_enable,
                s.intc.hi_cop_status,
                s.intc.hi_cop_enable);
        n1g_info(&s,
                "apple_objects lang_state=0x%08x,0x%08x,0x%08x,0x%08x lang_view=0x%08x,0x%08x,0x%08x,0x%08x lang_list=0x%08x,0x%08x,0x%08x,0x%08x subscriber=0x%08x,0x%08x,0x%08x,0x%08x view=0x%08x,0x%08x,0x%08x,0x%08x",
                read32_or_zero(&s, 0x1070597cu),
                read32_or_zero(&s, 0x10705980u),
                read32_or_zero(&s, 0x10705984u),
                read32_or_zero(&s, 0x10705988u),
                read32_or_zero(&s, 0x10746ef8u),
                read32_or_zero(&s, 0x10746efcu),
                read32_or_zero(&s, 0x10746f00u),
                read32_or_zero(&s, 0x10746f04u),
                read32_or_zero(&s, 0x10743164u),
                read32_or_zero(&s, 0x10743168u),
                read32_or_zero(&s, 0x1074316cu),
                read32_or_zero(&s, 0x10743170u),
                read32_or_zero(&s, 0x10902fdcu),
                read32_or_zero(&s, 0x10902fe0u),
                read32_or_zero(&s, 0x10902fe4u),
                read32_or_zero(&s, 0x10902fe8u),
                read32_or_zero(&s, 0x11f8fe24u),
                read32_or_zero(&s, 0x11f8fe28u),
                read32_or_zero(&s, 0x11f8fe2cu),
                read32_or_zero(&s, 0x11f8fe30u));
        n1g_info(&s,
                "apple_language_context ctrl=0x%08x,0x%08x,0x%08x,0x%08x ctrl230=0x%08x state04=0x%08x state14=0x%08x subscriber_global=0x%08x,0x%08x,0x%08x,0x%08x",
                read32_or_zero(&s, 0x11f9d560u),
                read32_or_zero(&s, 0x11f9d564u),
                read32_or_zero(&s, 0x11f9d568u),
                read32_or_zero(&s, 0x11f9d56cu),
                read32_or_zero(&s, 0x11f9d790u),
                read32_or_zero(&s, 0x10705980u),
                read32_or_zero(&s, 0x10705990u),
                read32_or_zero(&s, 0x10705a20u),
                read32_or_zero(&s, 0x10705a24u),
                read32_or_zero(&s, 0x10705a28u),
                read32_or_zero(&s, 0x10705a2cu));
    }

    if (s.opts.web_enabled && !s.opts.web_no_hold && !stop_requested) {
        n1g_info(&s, "web frontend holding final frame; press Ctrl+C to exit");
        while (!stop_requested) {
            n1g_web_poll(&s, &web, false);
            if (n1g_web_take_restart(&web, restart_preset, sizeof(restart_preset))) {
                int restarted = perform_web_restart(&s, &web, restart_preset, &state_active, &exit_code);
                n1g_info(&s, "web restart requested preset=%s result=%d", restart_preset, restarted);
                if (restarted == WEB_RESTART_SWITCHED) goto run_image;
                if (restarted == WEB_RESTART_STOP) break;
            }
            n1g_web_sleep_ms(16);
        }
    }
    if (!save_disk_output(&s)) {
        exit_code = 1;
    }
    if (!save_pcf_state(&s)) {
        exit_code = 1;
    }
    n1g_web_stop(&web);
    if (state_active) {
        destroy_state(&s);
    }
    return exit_code;
}
