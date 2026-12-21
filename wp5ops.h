#ifndef WP5OPS_H
#define WP5OPS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wp5dst.h"
#include "wp5lib.h"
#include "wp5ota.h"

#define WP5_OPS_MAX_FILENAME        64
#define WP5_OPS_MAX_UPLOAD_BYTES    4000
#define WP5_OPS_MAX_DOWNLOAD_BYTES  (2 * 1024 * 1024)

typedef struct {
    bool valid;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
} Wp5AlarmState;

typedef struct {
    int model;
    bool has_fw_version;
    int fw_major;
    int fw_minor;
    float temperature_c;
    int power_mode;
    float vusb_v;
    float vin_v;
    float vout_v;
    float iout_a;
    int rpi_state;
    int startup_reason;
    int shutdown_reason;
    bool script_in_use;
    bool has_rtc_time;
    bool rtc_valid;
    DateTime rtc_time;
    bool has_dst;
    Wp5DstRule dst_rule;
    bool dst_applied;
    Wp5AlarmState startup_alarm;
    Wp5AlarmState shutdown_alarm;
    uint8_t ext_caps;
    bool ext_telemetry_valid;
    bool rpi_3v3_present;
    bool hw_watchdog_reboot;
    bool vin_recoverable;
    bool usb_msc_mounted;
    uint8_t failover_count;
    uint8_t watchdog_resets;
} Wp5StatusSnapshot;

typedef enum {
    WP5_CFG_INT = 0,
    WP5_CFG_FLOAT = 1,
} Wp5ConfigValueType;

typedef struct {
    Wp5ConfigValueType type;
    int int_val;
    float float_val;
} Wp5ConfigValue;

typedef struct {
    const char *key;
    uint8_t reg;
    Wp5ConfigValueType type;
    bool is_signed;
    int min_fw_major;
    int min_fw_minor;
    bool disallow_mini;
    int min_int;
    int max_int;
    uint8_t required_ext_cap;
} Wp5ConfigKeySpec;

typedef struct {
    const char *key;
    Wp5ConfigValue value;
} Wp5ConfigEntry;

const char *wp5_admin_status_str(uint8_t status);

int wp5_read_status(int dev, Wp5StatusSnapshot *out);

size_t wp5_config_key_count(void);
const Wp5ConfigKeySpec *wp5_config_key_at(size_t idx);
const Wp5ConfigKeySpec *wp5_config_find_key(const char *key);
int wp5_config_get_key(int dev, const char *key, Wp5ConfigValue *out);
int wp5_config_set_key(int dev, const char *key, const Wp5ConfigValue *val);
int wp5_config_get_all(int dev, Wp5ConfigEntry *entries, size_t max_entries, size_t *count_out);

bool wp5_is_valid_schedule_filename(const char *filename);
int wp5_list_remote_files(int dev, uint8_t dir, char ***names_out, size_t *count_out);
void wp5_free_string_list(char **names, size_t count);

int wp5_upload_schedule_buffer(int dev, const char *filename,
                               const uint8_t *data, size_t len,
                               uint8_t *admin_status_out);
int wp5_activate_schedule(int dev, const char *filename,
                          uint8_t *admin_status_out);
int wp5_download_remote_buffer(int dev, uint8_t dir, const char *filename,
                               uint8_t **data_out, size_t *len_out,
                               size_t max_bytes, uint8_t *admin_status_out);
int wp5_download_ram_log(int dev, uint8_t **data_out, size_t *len_out,
                         uint8_t *admin_status_out);
int wp5_download_log_tail(int dev, uint8_t tail_kb, uint8_t **data_out,
                          size_t *len_out, uint8_t *admin_status_out);
int wp5_truncate_log(int dev, uint8_t *admin_status_out);
int wp5_delete_schedule(int dev, const char *filename,
                        uint8_t *admin_status_out);
int wp5_exec_admin_op(int dev, const char *op_name,
                      uint8_t *admin_status_out);

/* Live A/B I2C OTA operations (require WP5_CAP_OTA_EXT; return -ENOTSUP otherwise) */
typedef struct {
    bool partitioned;
    int active_slot;
    int target_slot;
    bool tbyb_pending;
    uint32_t slot_size;
    uint8_t product_id;
    char ota_state[16];
    uint16_t written_pages;
    uint16_t total_pages;
    uint8_t ext_caps;
} Wp5OtaInfo;

int wp5_ota_get_info(int i2c_dev, Wp5OtaInfo *out, uint8_t *admin_status);
int wp5_ota_begin(int i2c_dev, uint8_t product_id, uint32_t image_size,
                  const uint8_t sha256[WP5_SHA256_DIGEST_SIZE], bool require_tbyb,
                  uint8_t *admin_status);
int wp5_ota_write_page(int i2c_dev, uint16_t page_index,
                       const uint8_t *data, uint16_t len, uint8_t *admin_status);
int wp5_ota_verify(int i2c_dev, uint8_t *admin_status);
int wp5_ota_apply(int i2c_dev, uint8_t *admin_status);
int wp5_ota_commit(int i2c_dev, uint8_t *admin_status);
int wp5_ota_abort(int i2c_dev, uint8_t *admin_status);

#endif /* WP5OPS_H */
