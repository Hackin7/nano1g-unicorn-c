#ifndef NANO1G_STATE_H
#define NANO1G_STATE_H

#include "nano1g/code_watch.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "nano1g/map.h"
#include "nano1g/unicorn_compat.h"

#define N1G_I2S_TX_DEPTH 32u
#define N1G_AUDIO_RING_HALFWORDS 32768u

typedef enum n1g_core {
    N1G_CORE_CPU = 0,
    N1G_CORE_COP = 1,
    N1G_CORE_COUNT = 2
} n1g_core_t;

typedef enum n1g_profile {
    N1G_PROFILE_ROCKBOX = 0,
    N1G_PROFILE_APPLE = 1
} n1g_profile_t;

typedef enum n1g_boot_mode {
    N1G_BOOT_DIRECT = 0,
    N1G_BOOT_FLASH = 1
} n1g_boot_mode_t;

typedef enum n1g_low0_map {
    N1G_LOW0_NONE = 0,
    N1G_LOW0_RAM = 1,
    N1G_LOW0_FLASH = 2
} n1g_low0_map_t;

typedef struct n1g_opts {
    const char *run_label;
    const char *firmware_path;
    const char *flash_path;
    const char *disk_path;
    const char *disk_out_path;
    const char *pcf_state_path;
    const char *disk_seed_path;
    const char *disk_seed_label;
    const char *ppm_path;
    const char *input_script;
    uint32_t battery_percent;
    bool main_charger_connected;
    bool usb_charger_connected;
    bool hold_switch_engaged;
    n1g_profile_t profile;
    n1g_boot_mode_t boot_mode;
    uint64_t max_insns;
    uint32_t slice_insns;
    uint32_t timer_divider;
    uint32_t rtc_usec_per_tick;
    uint32_t load_addr;
    uint32_t entry;
    uint32_t dump_addr;
    uint32_t dump_count;
    uint16_t web_port;
    const char *web_bind;
    bool entry_set;
    bool dump_set;
    bool firmware_from_disk;
    bool map_flash_zero;
    bool virtual_memmap;
    bool ram_fill_zero;
    bool web_enabled;
    bool web_no_hold;
    bool run_forever;
    bool idle_fast_forward;
    bool trace_pc;
    bool trace_mmio;
    bool apple_diagnostics;
    bool host_profile;
    bool verbose;
    uint32_t probe_pc[16];
    uint32_t probe_pc_count;
} n1g_opts_t;

typedef struct n1g_cpu {
    uc_engine *uc;
    bool running;
    bool halted;
    uint64_t guest_insns;
} n1g_cpu_t;

typedef struct n1g_ram {
    uint8_t *sdram;
    uint8_t *fastram;
} n1g_ram_t;

typedef struct n1g_disk {
    uint8_t *data;
    size_t size;
    uint32_t selected_lba;
    uint32_t transfer_lba;
    uint16_t sectors_remaining;
    uint8_t sector_count;
    uint8_t device;
    uint8_t command;
    uint8_t error;
    uint8_t status;
    uint32_t ide0_cfg;
    uint32_t ide1_cfg;
    bool irq_pending;
    uint8_t device_control;
    uint32_t dma_control;
    uint32_t dma_status;
    uint32_t dma_length;
    uint32_t dma_addr;
    uint32_t dma_unknown;
    bool dma_pending;
    bool pio_data_pending;
    bool pio_ready_irq;
    bool pio_completion_pending;
    bool nondata_pending;
    bool soft_reset_asserted;
    bool soft_reset_pending;
    bool pending_multiple_update;
    uint8_t pending_error;
    uint8_t pending_feature;
    uint8_t pending_multiple_count;
    uint8_t multiple_count;
    uint8_t transfer_kind;
    uint16_t data_index;
    uint8_t identify[512];
} n1g_disk_t;

typedef struct n1g_intc {
    uint32_t cpu_status;
    uint32_t cop_status;
    uint32_t cpu_enable;
    uint32_t cop_enable;
    uint32_t cpu_priority;
    uint32_t cop_priority;
    uint32_t forced_status;
    uint32_t hi_cpu_status;
    uint32_t hi_cop_status;
    uint32_t hi_cpu_enable;
    uint32_t hi_cop_enable;
    uint32_t hi_cpu_priority;
    uint32_t hi_cop_priority;
    uint32_t hi_forced_status;
} n1g_intc_t;

typedef struct n1g_mailbox {
    uint32_t shared_bits;
    uint32_t queue[2];
} n1g_mailbox_t;

typedef struct n1g_timer {
    uint32_t cfg[2];
    uint32_t val[2];
    uint32_t usec;
    uint32_t cfg_tick_phase;
} n1g_timer_t;

typedef struct n1g_cpucon {
    uint32_t ctl[2];
    uint32_t wait_ticks[2];
} n1g_cpucon_t;

typedef struct n1g_devcon {
    uint32_t regs[0x1000 / 4];
} n1g_devcon_t;

typedef struct n1g_cachecon {
    uint32_t regs[0x1000 / 4];
} n1g_cachecon_t;

typedef struct n1g_evp {
    uint32_t regs[8];
} n1g_evp_t;

typedef struct n1g_memcon {
    uint32_t regs[0x10000 / 4];
    uint32_t last_discard_offset;
} n1g_memcon_t;

typedef struct n1g_sysregs {
    uint32_t pp_60003000[N1G_SYSREG_60003000_SIZE / 4];
    uint32_t periph_70003800[N1G_SYSREG_70003800_SIZE / 4];
} n1g_sysregs_t;

typedef struct n1g_dma_channel {
    uint32_t cur_addr;
    uint32_t bytes_left;
    uint32_t programmed_bytes;
    uint32_t burst_bytes;
    uint32_t lcd_block_pixels;
    uint64_t mismatch_block;
    bool active;
    bool eoc;
    uint64_t starts;
    uint64_t completions;
    uint64_t bytes_pushed;
} n1g_dma_channel_t;

typedef struct n1g_dma {
    uint32_t regs[0x2000 / 4];
    uint32_t secondary_regs[0x2000 / 4];
    uint64_t lcd_transfers[4];
    uint64_t lcd_geometry_accepts;
    uint64_t lcd_geometry_mismatches;
    uint64_t lcd_descriptor_pixels;
    uint64_t lcd_block_pixels;
    /* APB DMA at 0x6000a000: four channels, completion IRQ 26. */
    n1g_dma_channel_t ch[4];
    /* AHB DMA at 0x60008000: two channels, polled completion. */
    n1g_dma_channel_t secondary_ch[2];
} n1g_dma_t;

typedef struct n1g_i2s {
    uint32_t config;
    uint32_t clk;
    uint32_t fifo_cfg;
    uint32_t tx_fill;   /* used TX halfword slots, 0..N1G_I2S_TX_DEPTH */
    uint32_t tx_head;
    uint32_t tx_tail;
    int16_t tx_fifo[N1G_I2S_TX_DEPTH];
    uint64_t drain_acc; /* microsecond-scaled drain accumulator */
    bool underrun_active;
    bool frame_valid; /* left half of the current frame came from the FIFO */
    uint64_t tx_halfwords; /* total halfwords accepted (diagnostics) */
    uint64_t tx_drained_halfwords;
    uint64_t tx_overruns;
    int16_t pcm_ring[N1G_AUDIO_RING_HALFWORDS];
    uint64_t pcm_produced_halfwords;
    uint64_t pcm_stream_start_halfword;
    uint64_t pcm_nonzero_halfwords;
    uint64_t pcm_silenced_halfwords;
    uint64_t underruns;
    uint64_t underrun_halfwords;
    uint64_t host_dropped_halfwords;
    uint32_t pcm_peak;
    uint32_t pcm_sample_rate;
    uint32_t pcm_stream_id;
} n1g_i2s_t;

typedef struct n1g_serial_channel {
    uint8_t ier, fcr, lcr, mcr, lsr, msr, spr, dll, dlm;
    uint8_t extended[0x20];
    bool thre_irq_pending;
    uint64_t tx_bytes;
} n1g_serial_channel_t;

typedef struct n1g_serial {
    n1g_serial_channel_t channel[2];
} n1g_serial_t;

typedef struct n1g_gpio {
    uint32_t regs[0xa00 / 4];
    uint32_t frame_sync_usec; /* position within the current LCD frame */
    bool frame_sync_low;
} n1g_gpio_t;

typedef struct n1g_pcf_backup {
    uint8_t regs[0x40];
    uint64_t written;
    bool alarm_match_active;
    bool valid;
} n1g_pcf_backup_t;

typedef enum n1g_pcf_wake_reason {
    N1G_PCF_WAKE_NONE = 0,
    N1G_PCF_WAKE_RTC_ALARM = 1,
    N1G_PCF_WAKE_CHARGER = 2,
    N1G_PCF_WAKE_ONKEY = 3
} n1g_pcf_wake_reason_t;

typedef struct n1g_i2c {
    uint32_t regs[0x100 / 4];
    uint64_t addr_reads[128];
    uint64_t addr_writes[128];
    uint64_t transactions;
    uint16_t wm8975_regs[0x2b];
    uint64_t wm8975_written;
    uint64_t wm8975_resets;
    uint32_t wm8975_sample_rate;
    int32_t wm8975_gain_q15[2];
    bool wm8975_output_enabled;
    bool wm8975_legacy_mode;
    uint8_t data[4];
    uint8_t control;
    uint8_t addr_op;
    uint8_t busy_reads;
    uint8_t last_addr;
    uint8_t last_count;
    bool last_read;
    uint32_t last_data;
    uint8_t pcf_reg;
    uint8_t pcf_regs[0x40];
    uint64_t pcf_written;
    uint64_t pcf_reg_reads[0x40];
    uint64_t pcf_reg_writes[0x40];
    uint64_t pcf_standby_requests;
    uint64_t pcf_standby_transitions;
    uint64_t pcf_wake_requests;
    uint64_t pcf_standby_deadline;
    uint64_t pcf_adc_deadline;
    uint64_t pcf_adc_start_mmio;
    uint64_t pcf_adc_conversions;
    uint64_t pcf_low_battery_deadline;
    uint64_t pcf_low_battery_standby_deadline;
    uint64_t pcf_low_battery_events;
    uint64_t rtc_base_ticks;
    uint64_t rtc_last_second;
    uint64_t rtc_second_interrupts;
    uint64_t rtc_alarm_interrupts;
    uint16_t pcf_adc_result1;
    uint16_t pcf_adc_result2;
    n1g_pcf_wake_reason_t pcf_last_wake;
    bool pcf_adc_ready;
    bool pcf_low_battery;
    bool pcf_standby;
    bool rtc_alarm_match_active;
    bool pcf_reg_set;
} n1g_i2c_t;

typedef struct n1g_opto {
    uint32_t regs[0x100 / 4];
    uint32_t queue[8];
    uint32_t button_bits;
    uint32_t pending_release_bits;
    uint64_t pending_release_tick;
    uint8_t queue_head;
    uint8_t queue_len;
    uint8_t wheel_pos;
    uint64_t input_events;
    uint64_t suppressed_events;
    char last_input[32];
} n1g_opto_t;

typedef struct n1g_usb {
    uint32_t regs[0x1000 / 4];
} n1g_usb_t;

typedef struct n1g_backlight {
    uint32_t pwm_regs[0x40 / 4];
    uint32_t dimmer_regs[0x100 / 4];
    uint64_t generation;
    uint64_t dimmer_pulses;
    uint64_t dimmer_up_pulses;
    uint64_t dimmer_down_pulses;
    uint64_t clicker_writes;
    uint64_t clicker_starts;
    uint64_t clicker_stops;
    uint64_t clicker_start_tick;
    uint64_t clicker_last_duration_ticks;
    uint16_t clicker_period;
    uint8_t clicker_duty;
    uint8_t nano_level;
    uint8_t dimmer_busy_reads;
    bool clicker_enabled;
    bool pwm_seen;
    bool dimmer_seen;
    bool nano_power_seen;
    bool nano_powered;
} n1g_backlight_t;

typedef struct n1g_lcd2 {
    uint32_t regs[0x200 / 4];
    uint16_t pixels[N1G_LCD_W * N1G_LCD_GRAM_H];
    uint32_t cursor;
    uint32_t block_ctrl;
    uint32_t block_config;
    uint32_t block_pixels_remaining;
    uint16_t command;
    uint8_t window_x0;
    uint8_t window_y0;
    uint8_t window_x1;
    uint8_t window_y1;
    uint8_t cursor_x;
    uint8_t cursor_y;
    uint8_t pending_data_hi;
    bool pending_command;
    bool pending_data;
    uint64_t words;
    uint64_t gram_pixels;
    uint64_t block_pixels;
    uint64_t block_starts;
    uint64_t block_overrun_words;
    uint64_t cursor_sets;
    uint64_t window_sets;
    uint8_t last_block_cursor_x;
    uint8_t last_block_cursor_y;
    bool dirty;
} n1g_lcd2_t;

typedef struct n1g_flash {
    uint8_t bytes[N1G_FLASH_SIZE];
    uint8_t saved_window[0x100];
    uint8_t mode;
    uint8_t status;
    bool saved_window_valid;
    bool program_pending;
    bool erase_pending;
} n1g_flash_t;

typedef struct n1g_ppcon {
    uint32_t regs[0x2000 / 4];
} n1g_ppcon_t;

#define N1G_INPUT_MAX_EVENTS 256u

typedef struct n1g_input_event {
    enum {
        N1G_INPUT_EV_WAIT,
        N1G_INPUT_EV_DOWN,
        N1G_INPUT_EV_UP,
        N1G_INPUT_EV_WHEEL,
        N1G_INPUT_EV_FRAME
    } kind;
    char name[16];
    int32_t delta;
    uint64_t ticks;
} n1g_input_event_t;

typedef struct n1g_input_script {
    n1g_input_event_t events[N1G_INPUT_MAX_EVENTS];
    size_t count;
    size_t cursor;
    uint64_t wait_left;
} n1g_input_script_t;

#define N1G_HOST_MMIO_PROFILE_SLOTS 4096u

typedef struct n1g_host_mmio_profile_entry {
    uint32_t addr;
    uint64_t reads;
    uint64_t writes;
} n1g_host_mmio_profile_entry_t;

typedef struct n1g_counters {
    uint64_t guest_insns;
    uint64_t scheduled_insns;
    uint64_t active_slices;
    uint64_t cpu_slice_calls;
    uint64_t cop_slice_calls;
    uint64_t halted_ticks;
    uint64_t fast_forwarded_ticks;
    uint64_t timing_boundaries;
    uint64_t device_ticks;
    uint64_t mmio_callbacks;
    uint64_t mmio_reads;
    uint64_t mmio_writes;
    uint64_t unrouted_mmio_reads;
    uint64_t unrouted_mmio_writes;
    uint64_t lcd_words;
    uint64_t disk_reads;
    uint64_t disk_writes;
    uint64_t irq_count;
    uint64_t apple_pc_hits[10];
    uint64_t apple_ui_hits[16];
    uint64_t apple_lcd_task_hits[18];
    uint64_t apple_lcd_path_hits[12];
    uint32_t apple_lcd_path_last[12][6];
    uint64_t apple_lcd_producer_hits[12];
    uint32_t apple_lcd_producer_last[12][8];
    uint64_t apple_input_hits[12];
    uint32_t apple_input_last[12][8];
    uint64_t apple_input_task_hits[16];
    uint32_t apple_input_task_last[16][8];
    uint64_t apple_key_gate_writes;
    uint32_t apple_key_gate_last[8];
    uint32_t apple_key_gate_bytes;
    uint64_t apple_ui_ready_hits[8];
    uint32_t apple_ui_ready_last[8][8];
    uint32_t apple_ui_ready_bytes68;
    uint32_t apple_ui_ready_bytes6c;
    uint64_t apple_work_pool_hits[8];
    uint32_t apple_work_pool_last[8][8];
    uint32_t apple_work_pool_head;
    uint32_t apple_work_pool_words[4];
    uint64_t apple_ui_branch_hits[8];
    uint32_t apple_ui_branch_last[8][8];
    uint32_t apple_ui_branch_words[8][4];
    uint64_t apple_ui_dispatch_hits[8];
    uint32_t apple_ui_dispatch_last[8][8];
    uint32_t apple_ui_dispatch_words[8][8];
    uint64_t apple_preferences_hits[9];
    uint32_t apple_preferences_last[9][8];
    uint64_t apple_preferences_disk_writes[9];
    uint64_t apple_power_hits[34];
    uint32_t apple_power_last[34][8];
    uint32_t apple_handoff_pc;
    uint32_t apple_handoff_slot;
    uint32_t apple_handoff_tag;
    uint32_t apple_handoff_sysinfo;
    uint32_t apple_handoff_sysinfo_e0;
    uint32_t apple_handoff_sysinfo_e4;
    bool apple_handoff_seen;
    bool apple_handoff_sysinfo_ram;
} n1g_counters_t;

typedef struct n1g_state {
    n1g_opts_t opts;
    n1g_cpu_t cpu[N1G_CORE_COUNT];
    n1g_ram_t ram;
    n1g_disk_t disk;
    n1g_intc_t intc;
    n1g_mailbox_t mailbox;
    n1g_timer_t timer;
    n1g_cpucon_t cpucon;
    n1g_devcon_t devcon;
    n1g_cachecon_t cachecon;
    n1g_evp_t evp;
    n1g_memcon_t memcon;
    n1g_sysregs_t sysregs;
    n1g_dma_t dma;
    n1g_gpio_t gpio;
    n1g_i2c_t i2c;
    n1g_i2s_t i2s;
    n1g_serial_t serial;
    n1g_opto_t opto;
    n1g_usb_t usb;
    n1g_backlight_t backlight;
    n1g_lcd2_t lcd2;
    n1g_flash_t flash;
    n1g_ppcon_t ppcon;
    n1g_counters_t counters;
    n1g_host_mmio_profile_entry_t host_mmio_profile[N1G_HOST_MMIO_PROFILE_SLOTS];
    uint64_t host_mmio_profile_overflow;
    FILE *trace;
    void *mmio_contexts[32];
    size_t mmio_context_count;
    uint32_t open_bus_pages;
    bool cop_released_by_loader;
    n1g_low0_map_t low0_map;
    bool flash_alias_mapped;
    bool tb_flush_pending;
    n1g_code_watch_t sdram_code;
    n1g_code_watch_t fastram_code;
    bool flash_code_stale;
    n1g_input_script_t input_script_state;
} n1g_state_t;

#endif
