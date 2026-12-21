#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "tests/mock_wp5.h"
#include "wp5ops.h"

static bool approx_eq(float a, float b, float eps) {
    float d = a - b;
    return (d < 0.0f ? -d : d) <= eps;
}

static void make_lock_path(char *buf, size_t size) {
    snprintf(buf, size, "/tmp/wp5ops_lock_XXXXXX");
    int fd = mkstemp(buf);
    assert(fd >= 0);
    close(fd);
}

static void test_status_snapshot(const char *lock_path) {
    MockWp5 m;
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    mock_wp5_set_model(&m, FW_ID_WITTYPI_5);
    mock_wp5_set_fw_version(&m, 1, 8);
    mock_wp5_set_temperature_c(&m, 26.25f);
    mock_wp5_set_adc(&m, I2C_VUSB_MV_MSB, 5025);
    mock_wp5_set_adc(&m, I2C_VIN_MV_MSB, 12100);
    mock_wp5_set_adc(&m, I2C_VOUT_MV_MSB, 5100);
    mock_wp5_set_adc(&m, I2C_IOUT_MA_MSB, 980);
    m.regs[I2C_POWER_MODE] = POWER_VIA_VIN;
    m.regs[I2C_RPI_STATE] = 2;
    m.regs[I2C_ACTION_REASON] = (ACTION_REASON_BUTTON_CLICK << 4) | ACTION_REASON_ALARM2;
    m.regs[I2C_MISC] = 0x01;
    struct tm t = {.tm_year = 2026 - 1900, .tm_mon = 6, .tm_mday = 15,
                   .tm_hour = 10, .tm_min = 20, .tm_sec = 30, .tm_wday = 3};
    mock_wp5_set_rtc_from_tm(&m, &t);
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);

    assert(set_startup_time(16, 8, 0, 0));
    assert(set_shutdown_time(15, 22, 30, 0));

    Wp5StatusSnapshot snap;
    assert(wp5_read_status(-1, &snap) == 0);
    assert(snap.model == MODEL_WITTYPI_5);
    assert(snap.has_fw_version && snap.fw_major == 1 && snap.fw_minor == 8);
    assert(approx_eq(snap.temperature_c, 26.25f, 0.001f));
    assert(approx_eq(snap.vusb_v, 5.025f, 0.001f));
    assert(approx_eq(snap.vin_v, 12.100f, 0.001f));
    assert(approx_eq(snap.vout_v, 5.100f, 0.001f));
    assert(approx_eq(snap.iout_a, 0.980f, 0.001f));
    assert(snap.power_mode == POWER_VIA_VIN);
    assert(snap.rpi_state == 2);
    assert(snap.startup_reason == ACTION_REASON_BUTTON_CLICK);
    assert(snap.shutdown_reason == ACTION_REASON_ALARM2);
    assert(snap.script_in_use);
    assert(snap.has_rtc_time && snap.rtc_valid && snap.rtc_time.wday == 3);
    assert(snap.has_dst);
    assert(snap.startup_alarm.valid && snap.startup_alarm.day == 16 && snap.startup_alarm.hour == 8);
    assert(snap.shutdown_alarm.valid && snap.shutdown_alarm.day == 15 && snap.shutdown_alarm.minute == 30);

    assert(wp5_read_status(-1, NULL) == -EINVAL);

    /* Extended telemetry populated on extended fw */
    m.ext_status_flags = WP5_EXT_FLAG_RPI_3V3 | WP5_EXT_FLAG_HW_WDT_REBOOT | WP5_EXT_FLAG_USB_MSC_MOUNTED;
    m.ext_failover_count = 3;
    m.ext_watchdog_resets = 2;
    assert(wp5_read_status(-1, &snap) == 0);
    assert(snap.ext_caps == (WP5_CAP_LOG_EXT | WP5_CAP_TRANSFER_EXT | WP5_CAP_TELEMETRY_EXT | WP5_CAP_OTA_EXT));
    assert(snap.ext_telemetry_valid);
    assert(snap.rpi_3v3_present && snap.hw_watchdog_reboot && !snap.vin_recoverable && snap.usb_msc_mounted);
    assert(snap.failover_count == 3 && snap.watchdog_resets == 2);

    /* Stock v1.8 leaves ext_telemetry_valid false and fields zeroed */
    mock_wp5_set_stock_v18(&m);
    assert(wp5_read_status(-1, &snap) == 0);
    assert(snap.ext_caps == 0 && !snap.ext_telemetry_valid);
    assert(!snap.rpi_3v3_present && !snap.hw_watchdog_reboot && !snap.vin_recoverable && !snap.usb_msc_mounted);
    assert(snap.failover_count == 0 && snap.watchdog_resets == 0);

    mock_wp5_uninstall();
}

static void test_config_ops(const char *lock_path) {
    MockWp5 m;
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);

    Wp5ConfigValue val = {.type = WP5_CFG_INT, .int_val = 42};
    assert(wp5_config_set_key(-1, "power_cut_delay", &val) == 0);
    Wp5ConfigValue got = {0};
    assert(wp5_config_get_key(-1, "power_cut_delay", &got) == 0);
    assert(got.type == WP5_CFG_INT && got.int_val == 42);

    /* Signed key */
    val = (Wp5ConfigValue){.type = WP5_CFG_INT, .int_val = -15};
    assert(wp5_config_set_key(-1, "adj_iout", &val) == 0);
    assert(wp5_config_get_key(-1, "adj_iout", &got) == 0 && got.int_val == -15);

    /* Float voltage threshold */
    val = (Wp5ConfigValue){.type = WP5_CFG_FLOAT, .float_val = 11.4f};
    assert(wp5_config_set_key(-1, "low_voltage_threshold", &val) == 0);
    assert(wp5_config_get_key(-1, "low_voltage_threshold", &got) == 0);
    assert(got.type == WP5_CFG_FLOAT && approx_eq(got.float_val, 11.4f, 0.05f));

    /* Invalid range and unknown key */
    val = (Wp5ConfigValue){.type = WP5_CFG_FLOAT, .float_val = 1.5f};
    assert(wp5_config_set_key(-1, "low_voltage_threshold", &val) == -EINVAL);
    val = (Wp5ConfigValue){.type = WP5_CFG_INT, .int_val = 6};
    assert(wp5_config_set_key(-1, "voltage_confirm_count", &val) == -EINVAL);
    assert(wp5_config_get_key(-1, "no_such_key", &got) == -ENOENT);

    /* get_all returns all 22 keys on HAT+ extended fw */
    Wp5ConfigEntry entries[32];
    size_t count = 0;
    assert(wp5_config_key_count() == 22);
    assert(wp5_config_get_all(-1, entries, 32, &count) == 0);
    assert(count == wp5_config_key_count());

    /* Extended power config keys: low_voltage_debounce (0..60) & early_power_cut (0..1) */
    val = (Wp5ConfigValue){.type = WP5_CFG_INT, .int_val = 5};
    assert(wp5_config_set_key(-1, "low_voltage_debounce", &val) == 0);
    assert(wp5_config_get_key(-1, "low_voltage_debounce", &got) == 0 && got.int_val == 5);
    val.int_val = 60;
    assert(wp5_config_set_key(-1, "low_voltage_debounce", &val) == 0);
    val.int_val = 0;
    assert(wp5_config_set_key(-1, "low_voltage_debounce", &val) == 0);
    val.int_val = -1;
    assert(wp5_config_set_key(-1, "low_voltage_debounce", &val) == -EINVAL);
    val.int_val = 61;
    assert(wp5_config_set_key(-1, "low_voltage_debounce", &val) == -EINVAL);

    val = (Wp5ConfigValue){.type = WP5_CFG_INT, .int_val = 1};
    assert(wp5_config_set_key(-1, "early_power_cut", &val) == 0);
    assert(wp5_config_get_key(-1, "early_power_cut", &got) == 0 && got.int_val == 1);
    val.int_val = 0;
    assert(wp5_config_set_key(-1, "early_power_cut", &val) == 0);
    val.int_val = 2;
    assert(wp5_config_set_key(-1, "early_power_cut", &val) == -EINVAL);

    /* Stock v1.8 omits both extended keys from get_all and returns -ENOTSUP individually */
    mock_wp5_set_stock_v18(&m);
    assert(wp5_config_get_key(-1, "low_voltage_debounce", &got) == -ENOTSUP);
    assert(wp5_config_get_key(-1, "early_power_cut", &got) == -ENOTSUP);
    assert(wp5_config_set_key(-1, "low_voltage_debounce", &val) == -ENOTSUP);
    assert(wp5_config_set_key(-1, "early_power_cut", &val) == -ENOTSUP);
    assert(wp5_config_get_all(-1, entries, 32, &count) == 0);
    assert(count == wp5_config_key_count() - 2);
    for (size_t i = 0; i < count; ++i) {
        assert(strcmp(entries[i].key, "low_voltage_debounce") != 0);
        assert(strcmp(entries[i].key, "early_power_cut") != 0);
    }
    m.ext_magic = WP5_EXT_MAGIC;
    m.ext_caps = WP5_CAP_LOG_EXT | WP5_CAP_TRANSFER_EXT | WP5_CAP_TELEMETRY_EXT;
    m.ext_burst_max = WP5_UPLOAD_BURST_MAX;

    /* Mini model disables vin_hot_standby */
    mock_wp5_set_model(&m, FW_ID_WITTYPI_5_MINI);
    assert(wp5_config_get_key(-1, "vin_hot_standby", &got) == -ENOSYS);
    assert(wp5_config_get_all(-1, entries, 32, &count) == 0);
    assert(count == wp5_config_key_count() - 1);

    /* L3V7 voltage range */
    mock_wp5_set_model(&m, FW_ID_WITTYPI_5_L3V7);
    val = (Wp5ConfigValue){.type = WP5_CFG_FLOAT, .float_val = 3.5f};
    assert(wp5_config_set_key(-1, "low_voltage_threshold", &val) == 0);
    val = (Wp5ConfigValue){.type = WP5_CFG_FLOAT, .float_val = 5.0f};
    assert(wp5_config_set_key(-1, "low_voltage_threshold", &val) == -EINVAL);

    /* Old fw 1.4 disables vin_hot_standby and voltage_confirm_count */
    mock_wp5_set_model(&m, FW_ID_WITTYPI_5);
    mock_wp5_set_fw_version(&m, 1, 4);
    assert(wp5_config_get_key(-1, "vin_hot_standby", &got) == -ENOSYS);
    assert(wp5_config_get_key(-1, "voltage_confirm_count", &got) == -ENOSYS);

    mock_wp5_uninstall();
}

static void test_file_and_admin_ops(const char *lock_path) {
    MockWp5 m;
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    m.download_chunk_size = 16;
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);

    const char *script = "BEGIN 2026-01-01 00:00:00\nON M5\nOFF M10\n";
    uint8_t status = 0xFF;

    /* Reject bad filename & reserved chars */
    assert(wp5_upload_schedule_buffer(-1, "../bad.wpi", (const uint8_t *)script, strlen(script), &status) == -EINVAL);
    assert(wp5_upload_schedule_buffer(-1, "bad.txt", (const uint8_t *)script, strlen(script), &status) == -EINVAL);
    assert(wp5_upload_schedule_buffer(-1, "bad.wpi", (const uint8_t *)"A|B", 3, &status) == -EINVAL);

    /* Upload -> list -> activate -> download -> delete(busy) -> purge -> delete(ok) */
    assert(wp5_upload_schedule_buffer(-1, "test1.wpi", (const uint8_t *)script, strlen(script), &status) == 0);
    assert(status == ADMIN_STATUS_OK);

    char **names = NULL;
    size_t ncount = 0;
    assert(wp5_list_remote_files(-1, DIRECTORY_SCHEDULE, &names, &ncount) == 0);
    assert(ncount == 1 && strcmp(names[0], "test1.wpi") == 0);
    wp5_free_string_list(names, ncount);

    assert(wp5_activate_schedule(-1, "test1.wpi", &status) == 0);
    assert(is_script_in_use());

    uint8_t *dl = NULL;
    size_t dl_len = 0;
    assert(wp5_download_remote_buffer(-1, DIRECTORY_SCHEDULE, "test1.wpi", &dl, &dl_len, 1024, &status) == 0);
    assert(dl_len == strlen(script) && memcmp(dl, script, dl_len) == 0);
    free(dl);

    /* max_bytes enforcement */
    assert(wp5_download_remote_buffer(-1, DIRECTORY_SCHEDULE, "test1.wpi", &dl, &dl_len, 8, &status) == -EMSGSIZE);

    /* Active delete returns -EBUSY */
    assert(wp5_delete_schedule(-1, "test1.wpi", &status) == -EBUSY);

    /* Purge then delete */
    assert(wp5_exec_admin_op(-1, "purge_script", &status) == 0);
    assert(!is_script_in_use());
    assert(wp5_delete_schedule(-1, "test1.wpi", &status) == 0);

    /* Unknown admin op */
    assert(wp5_exec_admin_op(-1, "does_not_exist", &status) == -ENOENT);
    assert(wp5_exec_admin_op(-1, "sync_conf", &status) == 0);

    /* Log download from DIRECTORY_LOG */
    const char *log_data = "[2026-12-20] Boot OK\n[2026-12-20] Line 2 with more text\n";
    assert(mock_wp5_add_file_in_dir(&m, DIRECTORY_LOG, "WittyPi5.log",
                                    (const uint8_t *)log_data, strlen(log_data), false));
    assert(wp5_download_remote_buffer(-1, DIRECTORY_LOG, "WittyPi5.log", &dl, &dl_len, 4096, &status) == 0);
    assert(dl_len == strlen(log_data) && memcmp(dl, log_data, dl_len) == 0);
    free(dl);

    /* Persistent mid-stream download corruption must fail with -EIO after retries and reset status away from OK */
    m.glitch_read_reg = I2C_ADMIN_DOWNLOAD;
    m.glitch_read_count = 100;
    m.glitch_read_value = 0xFF;
    status = ADMIN_STATUS_OK;
    assert(wp5_download_remote_buffer(-1, DIRECTORY_LOG, "WittyPi5.log", &dl, &dl_len, 4096, &status) == -EIO);
    assert(status == ADMIN_STATUS_UNKNOWN);
    m.glitch_read_count = 0;

    mock_wp5_uninstall();
}

static void test_log_ext_ops(const char *lock_path) {
    MockWp5 m;
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    m.download_chunk_size = 4000;
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);

    /* Multi-chunk RAM log (> 4000 B) */
    m.ram_log_len = 4500;
    for (size_t i = 0; i < m.ram_log_len; ++i) {
        m.ram_log[i] = (uint8_t)('A' + (i % 26));
    }
    uint8_t *dl = NULL;
    size_t dl_len = 0;
    uint8_t status = ADMIN_STATUS_UNKNOWN;
    m.regs[I2C_ADMIN_DIR] = DIRECTORY_SCHEDULE;
    assert(wp5_download_ram_log(-1, &dl, &dl_len, &status) == 0);
    assert(status == ADMIN_STATUS_OK);
    assert(m.regs[I2C_ADMIN_DIR] == DIRECTORY_SCHEDULE); /* dir unchanged */
    assert(dl_len == m.ram_log_len && memcmp(dl, m.ram_log, dl_len) == 0);
    free(dl);

    /* Flash log tail (default 8 KiB and explicit 1 KiB) */
    uint8_t *big_log = (uint8_t *)malloc(12000);
    assert(big_log != NULL);
    for (size_t i = 0; i < 12000; ++i) {
        big_log[i] = (uint8_t)('a' + (i % 26));
    }
    assert(mock_wp5_add_ext_file_in_dir(&m, DIRECTORY_LOG, "WittyPi5.log", big_log, 12000, false));
    assert(mock_wp5_add_file_in_dir(&m, DIRECTORY_LOG, "WittyPi5.log.1", (const uint8_t *)"old", 3, false));

    assert(wp5_download_log_tail(-1, 0, &dl, &dl_len, &status) == 0);
    assert(dl_len == 8192 && memcmp(dl, big_log + (12000 - 8192), 8192) == 0);
    free(dl);

    assert(wp5_download_log_tail(-1, 1, &dl, &dl_len, &status) == 0);
    assert(dl_len == 1024 && memcmp(dl, big_log + (12000 - 1024), 1024) == 0);
    free(dl);

    /* Truncate clears WittyPi5.log and removes .1 */
    assert(wp5_truncate_log(-1, &status) == 0);
    assert(status == ADMIN_STATUS_OK);
    const MockWp5File *lf = mock_wp5_find_file_in_dir(&m, DIRECTORY_LOG, "WittyPi5.log");
    assert(lf != NULL && lf->size == 0);
    assert(mock_wp5_find_file_in_dir(&m, DIRECTORY_LOG, "WittyPi5.log.1") == NULL);

    /* Stock v1.8 returns -ENOTSUP for all 3 */
    mock_wp5_set_stock_v18(&m);
    assert(wp5_download_ram_log(-1, &dl, &dl_len, &status) == -ENOTSUP);
    assert(wp5_download_log_tail(-1, 8, &dl, &dl_len, &status) == -ENOTSUP);
    assert(wp5_truncate_log(-1, &status) == -ENOTSUP);

    free(big_log);
    mock_wp5_uninstall();
}

static void test_resend_and_burst_upload_with_stock_fallback(const char *lock_path) {
    MockWp5 m;
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    m.download_chunk_size = 16;
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);

    const char *script = "BEGIN 2026-01-01 00:00:00\nON M5\nOFF M10\nON M15\nOFF M20\n";
    size_t slen = strlen(script);
    uint8_t status = ADMIN_STATUS_UNKNOWN;

    /* Extended firmware: upload uses 0x4F bursts, zero legacy 0x43 writes */
    m.burst_writes = 0;
    m.reg_writes[I2C_ADMIN_UPLOAD] = 0;
    assert(wp5_upload_schedule_buffer(-1, "burst.wpi", (const uint8_t *)script, slen, &status) == 0);
    assert(m.burst_writes > 0);
    assert(m.reg_writes[I2C_ADMIN_UPLOAD] == 0);
    const MockWp5File *bf = mock_wp5_find_file(&m, "burst.wpi");
    assert(bf != NULL && bf->size == slen && memcmp(bf->data, script, slen) == 0);

    /* Extended firmware: 2 transient CRC faults on chunk 1 recover transparently via 0xA964 */
    uint8_t *dl = NULL; size_t dl_len = 0;
    m.download_resend_count = 0;
    m.fault_dl_chunk_index = 1;
    m.fault_dl_remaining = 2;
    m.fault_dl_nack = false;
    assert(wp5_download_remote_buffer(-1, DIRECTORY_SCHEDULE, "burst.wpi", &dl, &dl_len, 4096, &status) == 0);
    assert(m.download_resend_count == 2);
    assert(dl_len == slen && memcmp(dl, script, slen) == 0);
    free(dl);

    /* Extended firmware: 1 transient NACK fault on chunk 0 recovers via 0xA964 */
    m.download_resend_count = 0;
    m.fault_dl_chunk_index = 0;
    m.fault_dl_remaining = 1;
    m.fault_dl_nack = true;
    assert(wp5_download_remote_buffer(-1, DIRECTORY_SCHEDULE, "burst.wpi", &dl, &dl_len, 4096, &status) == 0);
    assert(m.download_resend_count == 1);
    assert(dl_len == slen && memcmp(dl, script, slen) == 0);
    free(dl);

    /* Extended firmware: 4 consecutive faults exceed max retries (3) -> -EIO */
    m.download_resend_count = 0;
    m.fault_dl_chunk_index = 0;
    m.fault_dl_remaining = 4;
    m.fault_dl_nack = false;
    assert(wp5_download_remote_buffer(-1, DIRECTORY_SCHEDULE, "burst.wpi", &dl, &dl_len, 4096, &status) == -EIO);
    assert(m.download_resend_count == 3);

    /* Stock v1.8: upload falls back to legacy 0x43, zero bursts */
    mock_wp5_set_stock_v18(&m);
    m.burst_writes = 0;
    m.reg_writes[I2C_ADMIN_UPLOAD] = 0;
    assert(wp5_upload_schedule_buffer(-1, "legacy.wpi", (const uint8_t *)script, slen, &status) == 0);
    assert(m.burst_writes == 0);
    assert(m.reg_writes[I2C_ADMIN_UPLOAD] > 0);
    const MockWp5File *lf = mock_wp5_find_file(&m, "legacy.wpi");
    assert(lf != NULL && lf->size == slen && memcmp(lf->data, script, slen) == 0);

    /* Stock v1.8: 1 chunk fault fails immediately without sending 0xA964 */
    m.download_resend_count = 0;
    m.fault_dl_chunk_index = 0;
    m.fault_dl_remaining = 1;
    m.fault_dl_nack = false;
    assert(wp5_download_remote_buffer(-1, DIRECTORY_SCHEDULE, "legacy.wpi", &dl, &dl_len, 4096, &status) == -EIO);
    assert(m.download_resend_count == 0);

    mock_wp5_uninstall();
}

static void build_test_ota_image(uint8_t *buf, size_t size, bool tbyb, uint8_t out_sha[WP5_SHA256_DIGEST_SIZE]) {
    for (size_t i = 0; i < size; ++i) {
        buf[i] = (uint8_t)((i * 19u + 0x3Cu) & 0xFFu);
    }
    /* Initial SP and reset vector */
    buf[0] = 0x00; buf[1] = 0x20; buf[2] = 0x08; buf[3] = 0x20;
    buf[4] = 0x5D; buf[5] = 0x01; buf[6] = 0x00; buf[7] = 0x10;
    uint16_t bits = tbyb ? 0x9021u : 0x1021u;
    uint32_t words[5] = {
        WP5_PICOBIN_BLOCK_MARKER_START,
        ((uint32_t)bits << 16) | (1u << 8) | WP5_PICOBIN_ITEM_1BS_IMAGE_TYPE,
        (1u << 8) | WP5_PICOBIN_ITEM_2BS_LAST,
        0x0002B514u,
        WP5_PICOBIN_BLOCK_MARKER_END,
    };
    memcpy(buf + 0x138u, words, sizeof(words));
    wp5_sha256_bytes(buf, size, out_sha);
}

static void test_ota_lifecycle_and_fallbacks(const char *lock_path) {
    MockWp5 m;
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    m.download_chunk_size = 32;
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);

    Wp5OtaInfo info;
    uint8_t status = ADMIN_STATUS_UNKNOWN;
    assert(wp5_ota_get_info(-1, &info, &status) == 0);
    assert(info.partitioned && info.active_slot == 0 && info.target_slot == 1);
    assert(!info.tbyb_pending && info.slot_size == WP5_OTA_MAX_IMAGE_SIZE);
    assert(info.product_id == FW_ID_WITTYPI_5 && strcmp(info.ota_state, "idle") == 0);

    const size_t img_size = WP5_OTA_PAGE_SIZE + 1024u;
    uint8_t img[2 * WP5_OTA_PAGE_SIZE];
    uint8_t sha[WP5_SHA256_DIGEST_SIZE];
    build_test_ota_image(img, img_size, true, sha);

    /* Wrong product ID rejected */
    assert(wp5_ota_begin(-1, FW_ID_WITTYPI_5_MINI, (uint32_t)img_size, sha, true, &status) == -EINVAL);
    assert(status == ADMIN_STATUS_INVALID_PACKET);

    /* Full lifecycle with injected CRC fault on page 1 (recovers transparently via retry) */
    assert(wp5_ota_begin(-1, FW_ID_WITTYPI_5, (uint32_t)img_size, sha, true, &status) == 0);
    assert(wp5_ota_write_page(-1, 0u, img, WP5_OTA_PAGE_SIZE, &status) == 0);

    m.fault_ota_page_index = 1;
    m.fault_ota_page_remaining = 2;
    m.ota_page_faults_triggered = 0;
    assert(wp5_ota_write_page(-1, 1u, img + WP5_OTA_PAGE_SIZE, 1024u, &status) == 0);
    assert(m.ota_page_faults_triggered == 2);

    assert(wp5_ota_verify(-1, &status) == 0);
    assert(wp5_ota_apply(-1, &status) == 0);

    /* Slot flipped and TBYB pending */
    assert(wp5_ota_get_info(-1, &info, &status) == 0);
    assert(info.active_slot == 1 && info.target_slot == 0 && info.tbyb_pending);

    /* Commit clears TBYB pending */
    assert(wp5_ota_commit(-1, &status) == 0);
    assert(wp5_ota_get_info(-1, &info, &status) == 0);
    assert(info.active_slot == 1 && !info.tbyb_pending);

    /* Abort resets receiving state */
    assert(wp5_ota_begin(-1, FW_ID_WITTYPI_5, (uint32_t)img_size, sha, true, &status) == 0);
    assert(wp5_ota_abort(-1, &status) == 0);
    assert(wp5_ota_get_info(-1, &info, &status) == 0);
    assert(strcmp(info.ota_state, "idle") == 0);

    /* Pre-OTA firmware (ext_caps=0x07) and stock v1.8 return -ENOTSUP for all 7 ops */
    const uint8_t legacy_caps[] = {
        WP5_CAP_LOG_EXT | WP5_CAP_TRANSFER_EXT | WP5_CAP_TELEMETRY_EXT,
        0x00u,
    };
    for (size_t i = 0; i < 2; ++i) {
        if (legacy_caps[i] == 0x00u) {
            mock_wp5_set_stock_v18(&m);
        } else {
            m.ext_caps = legacy_caps[i];
        }
        assert(wp5_ota_get_info(-1, &info, &status) == -ENOTSUP);
        assert(wp5_ota_begin(-1, FW_ID_WITTYPI_5, (uint32_t)img_size, sha, true, &status) == -ENOTSUP);
        assert(wp5_ota_write_page(-1, 0u, img, 128u, &status) == -ENOTSUP);
        assert(wp5_ota_verify(-1, &status) == -ENOTSUP);
        assert(wp5_ota_apply(-1, &status) == -ENOTSUP);
        assert(wp5_ota_commit(-1, &status) == -ENOTSUP);
        assert(wp5_ota_abort(-1, &status) == -ENOTSUP);
    }

    mock_wp5_uninstall();
}

int main(void) {
    char lock_path[64];
    make_lock_path(lock_path, sizeof(lock_path));

    test_status_snapshot(lock_path);
    test_config_ops(lock_path);
    test_file_and_admin_ops(lock_path);
    test_log_ext_ops(lock_path);
    test_resend_and_burst_upload_with_stock_fallback(lock_path);
    test_ota_lifecycle_and_fallbacks(lock_path);

    unlink(lock_path);
    puts("All wp5ops unit tests passed");
    return 0;
}
