#ifndef WP5_MOCK_WP5_H
#define WP5_MOCK_WP5_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "wp5lib.h"

#define MOCK_WP5_REG_COUNT      0x68
#define MOCK_WP5_MAX_FILES      8
#define MOCK_WP5_MAX_FILE_SIZE  4000
#define MOCK_WP5_MAX_NAME_LEN   64
#define MOCK_WP5_BUF_SIZE       4128
#define MOCK_WP5_OTA_SLOT_CAP   32768u

typedef struct {
    bool used;
    bool active;
    uint8_t dir;
    char name[MOCK_WP5_MAX_NAME_LEN];
    uint8_t data[MOCK_WP5_MAX_FILE_SIZE];
    const uint8_t *ext_data;
    size_t size;
} MockWp5File;

typedef struct {
    /* Register bank 0x00..0x67 */
    uint8_t regs[MOCK_WP5_REG_COUNT];

    /* Latched LSB cache for ADC (0x03..0x0A) and TMP112 (0x60..0x67) */
    uint8_t adc_latched_lsb[4];
    uint8_t tmp112_latched_lsb[4];
    bool mutate_lsb_on_next_read;
    uint8_t mutated_lsb_value;

    /* Lock file override (optional) */
    const char *lock_file_path;

    /* Virtual monotonic & wall clocks */
    uint64_t now_monotonic_us;
    time_t wall_time_sec;
    bool set_clock_called;
    time_t set_clock_value;
    bool set_clock_should_fail;

    /* Transaction counters */
    unsigned int total_reads;
    unsigned int total_writes;
    unsigned int reg_reads[MOCK_WP5_REG_COUNT];
    unsigned int reg_writes[MOCK_WP5_REG_COUNT];

    /* Fault injection: countdown NACKs */
    unsigned int read_nack_count;
    int read_nack_errno;
    unsigned int write_nack_count;
    int write_nack_errno;

    /* Fault injection: time-window NACK (simulates ~20 ms RP2350 flash pause) */
    uint64_t nack_until_us;
    int nack_window_errno;

    /* Fault injection: fail writes to a specific register after N successes */
    int fail_write_reg;
    unsigned int fail_write_after_n;
    unsigned int fail_write_seen;
    int fail_write_errno;

    /* Fault injection: transient corrupted readback */
    int glitch_read_reg;
    unsigned int glitch_read_count;
    uint8_t glitch_read_value;

    /* Fault injection: flip DST_APPLIED (0x35) once when RTC year (0x56) is read */
    bool flip_dst_applied_on_rtc_read;

    /* Fault injection: advance RTC by 1 second once when RTC MIN (0x51) is read */
    bool rollover_rtc_on_min_read;

    /* Optional observer callbacks (e.g., for probing flock() cohesion) */
    void *hook_ctx;
    void (*on_sleep_hook)(void *ctx, unsigned int usec);
    void (*on_io_hook)(void *ctx, bool is_write, uint8_t reg);

    /* Admin command & stream emulation */
    uint8_t upload_buf[MOCK_WP5_BUF_SIZE];
    size_t upload_len;
    uint8_t download_buf[MOCK_WP5_BUF_SIZE];
    size_t download_len;
    size_t download_pos;
    unsigned int admin_busy_polls_remaining;
    uint8_t admin_final_status;
    bool admin_override_status_enabled;
    uint8_t admin_override_status;
    size_t download_chunk_size;
    int active_dl_file_idx;
    size_t active_dl_offset;
    bool active_dl_eof_sent;
    bool active_dl_is_ram;
    size_t active_dl_chunk_start_offset;
    bool active_dl_has_staged_chunk;
    int active_dl_chunk_num;
    MockWp5File files[MOCK_WP5_MAX_FILES];

    /* Extended protocol emulation (0x48..0x4F, 0xA661..0xA964) */
    uint8_t ext_magic;
    uint8_t ext_caps;
    uint8_t ext_burst_max;
    uint8_t ext_param;
    uint8_t ext_status_flags;
    uint8_t ext_failover_count;
    uint8_t ext_watchdog_resets;
    uint8_t ram_log[8192];
    size_t ram_log_len;
    unsigned int burst_writes;
    unsigned int download_resend_count;
    int fault_dl_chunk_index;
    unsigned int fault_dl_remaining;
    bool fault_dl_nack;

    /* Live A/B I2C OTA emulation (0xB065..0xB66B) */
    bool upload_raw_mode;
    bool active_dl_is_ota_info;
    char ota_info_json[256];
    size_t ota_info_json_len;
    bool ota_partitioned;
    int ota_active_slot;
    bool ota_tbyb_pending;
    uint32_t ota_slot_size;
    int ota_state; /* 0=idle, 1=receiving, 2=verified */
    uint16_t ota_flags;
    uint32_t ota_image_size;
    uint16_t ota_total_pages;
    uint8_t ota_expected_sha256[32];
    uint8_t ota_page_bitmap[32];
    uint8_t ota_slot_buf[MOCK_WP5_OTA_SLOT_CAP];
    int fault_ota_page_index;
    unsigned int fault_ota_page_remaining;
    bool fault_ota_page_nack;
    unsigned int ota_page_faults_triggered;
} MockWp5;

void mock_wp5_init(MockWp5 *m);
void mock_wp5_set_stock_v18(MockWp5 *m);
void mock_wp5_set_model(MockWp5 *m, uint8_t fw_id);
void mock_wp5_set_fw_version(MockWp5 *m, uint8_t major, uint8_t minor);
void mock_wp5_set_adc(MockWp5 *m, uint8_t msb_reg, uint16_t raw_mv_or_ma);
void mock_wp5_set_temperature_c(MockWp5 *m, float celsius);
void mock_wp5_set_rtc_from_tm(MockWp5 *m, const struct tm *local);
bool mock_wp5_add_file(MockWp5 *m, const char *name, const uint8_t *data, size_t size, bool active);
bool mock_wp5_add_file_in_dir(MockWp5 *m, uint8_t dir, const char *name, const uint8_t *data, size_t size, bool active);
bool mock_wp5_add_ext_file_in_dir(MockWp5 *m, uint8_t dir, const char *name, const uint8_t *data, size_t size, bool active);
const MockWp5File *mock_wp5_find_file(const MockWp5 *m, const char *name);
const MockWp5File *mock_wp5_find_file_in_dir(const MockWp5 *m, uint8_t dir, const char *name);

void mock_wp5_ota_simulate_tbyb_rollback(MockWp5 *m);

void mock_wp5_install(MockWp5 *m);
void mock_wp5_uninstall(void);

#endif /* WP5_MOCK_WP5_H */
