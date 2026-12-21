#ifndef WP5RPC_H
#define WP5RPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wp5dst.h"
#include "wp5lib.h"
#include "wp5ops.h"
#include "wp5proto.h"

#define WP5RPC_DEFAULT_TIMEOUT_MS      5000
#define WP5RPC_OTA_PAGE_TIMEOUT_MS     10000
#define WP5RPC_OTA_VERIFY_TIMEOUT_MS   15000
#define WP5RPC_LOG_DOWNLOAD_TIMEOUT_MS 180000

typedef struct {
    char code[32];
    char message[256];
    int err_no;
    bool is_transport_error;
} Wp5RpcError;

typedef struct {
    char version[32];
    int64_t pid;
    bool connected;
    char model[64];
    bool has_fw_version;
    char fw_version[32];
    bool ntp_synced;
    bool has_last_rtc_sync;
    int64_t last_rtc_sync_epoch;
    uint8_t ext_caps;
} Wp5PingResult;

bool wp5rpc_parse_ping_json(const char *json, Wp5PingResult *out);
bool wp5rpc_parse_status_ext_json(const char *json, Wp5StatusSnapshot *out);
bool wp5rpc_parse_ota_info_json(const char *json, Wp5OtaInfo *out);

const char *wp5rpc_default_socket_path(void);

/* Low-level call. Caller must free(*result_json_out) on success. */
int wp5rpc_call(const char *socket_path, const char *method,
                const char *params_json, int timeout_ms,
                char **result_json_out, Wp5RpcError *err_out);

/* Typed wrappers for all Phase 3A RPC methods */
int wp5rpc_ping(const char *socket_path, char **result_json_out, Wp5RpcError *err_out);
int wp5rpc_get_status(const char *socket_path, bool fresh, char **result_json_out, Wp5RpcError *err_out);
int wp5rpc_get_rtc(const char *socket_path, DateTime *dt_out, bool *valid_out, Wp5RpcError *err_out);
int wp5rpc_sync_rtc(const char *socket_path, const char *direction, Wp5RpcError *err_out);
int wp5rpc_get_alarms(const char *socket_path, Wp5AlarmState *startup_out, Wp5AlarmState *shutdown_out, Wp5RpcError *err_out);
int wp5rpc_set_alarm(const char *socket_path, const char *which,
                     uint8_t day, uint8_t hour, uint8_t minute, uint8_t second,
                     Wp5RpcError *err_out);
int wp5rpc_clear_alarm(const char *socket_path, const char *which, Wp5RpcError *err_out);
int wp5rpc_get_config(const char *socket_path, const char *key, char **result_json_out, Wp5RpcError *err_out);
int wp5rpc_set_config(const char *socket_path, const char *key, const Wp5ConfigValue *val, Wp5RpcError *err_out);
int wp5rpc_get_dst(const char *socket_path, Wp5DstRule *rule_out, bool *applied_out, Wp5RpcError *err_out);
int wp5rpc_set_dst(const char *socket_path, const char *preset, const Wp5DstRule *rule, Wp5RpcError *err_out);
int wp5rpc_disable_dst(const char *socket_path, Wp5RpcError *err_out);
int wp5rpc_list_schedules(const char *socket_path, char ***names_out, size_t *count_out, Wp5RpcError *err_out);
int wp5rpc_upload_schedule(const char *socket_path, const char *filename,
                           const uint8_t *data, size_t len, Wp5RpcError *err_out);
int wp5rpc_activate_schedule(const char *socket_path, const char *filename, Wp5RpcError *err_out);
int wp5rpc_download_schedule(const char *socket_path, const char *filename,
                             uint8_t **data_out, size_t *len_out, Wp5RpcError *err_out);
int wp5rpc_delete_schedule(const char *socket_path, const char *filename, Wp5RpcError *err_out);
int wp5rpc_purge_schedule(const char *socket_path, Wp5RpcError *err_out);
int wp5rpc_download_log(const char *socket_path, const char *filename,
                        uint8_t **data_out, size_t *len_out, Wp5RpcError *err_out);
int wp5rpc_log_live(const char *socket_path, uint8_t **data_out,
                    size_t *len_out, Wp5RpcError *err_out);
int wp5rpc_log_tail(const char *socket_path, uint8_t tail_kb, uint8_t **data_out,
                    size_t *len_out, Wp5RpcError *err_out);
int wp5rpc_log_truncate(const char *socket_path, Wp5RpcError *err_out);
int wp5rpc_exec_admin(const char *socket_path, const char *op_name, Wp5RpcError *err_out);
int wp5rpc_notify_power(const char *socket_path, const char *action, Wp5RpcError *err_out);

/* Live A/B I2C OTA RPC wrappers */
int wp5rpc_firmware_info(const char *socket_path, Wp5OtaInfo *out,
                         char **raw_json_out, Wp5RpcError *err_out);
int wp5rpc_firmware_ota_begin(const char *socket_path, uint8_t product_id,
                              uint32_t image_size, const char *sha256_hex,
                              bool require_tbyb, Wp5RpcError *err_out);
int wp5rpc_firmware_ota_write_page(const char *socket_path, uint16_t page_index,
                                   const uint8_t *data, size_t len, Wp5RpcError *err_out);
int wp5rpc_firmware_ota_verify(const char *socket_path, Wp5RpcError *err_out);
int wp5rpc_firmware_ota_apply(const char *socket_path, Wp5RpcError *err_out);
int wp5rpc_firmware_ota_commit(const char *socket_path, Wp5OtaInfo *info_out,
                               char **raw_json_out, Wp5RpcError *err_out);
int wp5rpc_firmware_ota_abort(const char *socket_path, Wp5RpcError *err_out);

#endif /* WP5RPC_H */
