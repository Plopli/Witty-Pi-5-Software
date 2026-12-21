#define _GNU_SOURCE
#include "wp5ops.h"
#include "wp5proto.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define OPS_LIST_BUF_SIZE   8192
#define OPS_MAX_LIST_FILES  128
#define OPS_MAX_CHUNK_BYTES 4000
#define WP5_DOWNLOAD_CHUNK_MAX_RETRIES 3

static const Wp5ConfigKeySpec g_config_keys[] = {
    {"default_state",              I2C_CONF_DEFAULT_ON_DELAY,      WP5_CFG_INT,   false, 0, 0, false,    0, 255, 0},
    {"power_cut_delay",            I2C_CONF_POWER_CUT_DELAY,       WP5_CFG_INT,   false, 0, 0, false,    0, 255, 0},
    {"pulse_interval",             I2C_CONF_PULSE_INTERVAL,        WP5_CFG_INT,   false, 0, 0, false,    0, 255, 0},
    {"led_pulse_width",            I2C_CONF_BLINK_LED,             WP5_CFG_INT,   false, 0, 0, false,    0, 255, 0},
    {"dummy_load_width",           I2C_CONF_DUMMY_LOAD,            WP5_CFG_INT,   false, 0, 0, false,    0, 255, 0},
    {"adj_vusb",                   I2C_CONF_ADJ_VUSB,              WP5_CFG_INT,   true,  0, 0, false, -127, 127, 0},
    {"adj_vin",                    I2C_CONF_ADJ_VIN,               WP5_CFG_INT,   true,  0, 0, false, -127, 127, 0},
    {"adj_vout",                   I2C_CONF_ADJ_VOUT,              WP5_CFG_INT,   true,  0, 0, false, -127, 127, 0},
    {"adj_iout",                   I2C_CONF_ADJ_IOUT,              WP5_CFG_INT,   true,  0, 0, false, -127, 127, 0},
    {"ps_priority",                I2C_CONF_PS_PRIORITY,           WP5_CFG_INT,   false, 0, 0, false,    0,   1, 0},
    {"watchdog",                   I2C_CONF_WATCHDOG,              WP5_CFG_INT,   false, 0, 0, false,    0, 255, 0},
    {"log_to_file",                I2C_CONF_LOG_TO_FILE,           WP5_CFG_INT,   false, 0, 0, false,    0,   1, 0},
    {"low_voltage_threshold",      I2C_CONF_LOW_VOLTAGE,           WP5_CFG_FLOAT, false, 0, 0, false,    0, 250, 0},
    {"recovery_voltage_threshold", I2C_CONF_RECOVERY_VOLTAGE,      WP5_CFG_FLOAT, false, 0, 0, false,    0, 250, 0},
    {"over_temp_action",           I2C_CONF_OVER_TEMP_ACTION,      WP5_CFG_INT,   false, 0, 0, false,    0,   2, 0},
    {"over_temp_point",            I2C_CONF_OVER_TEMP_POINT,       WP5_CFG_INT,   true,  0, 0, false,  -30,  80, 0},
    {"below_temp_action",          I2C_CONF_BELOW_TEMP_ACTION,     WP5_CFG_INT,   false, 0, 0, false,    0,   2, 0},
    {"below_temp_point",           I2C_CONF_BELOW_TEMP_POINT,      WP5_CFG_INT,   true,  0, 0, false,  -30,  80, 0},
    {"vin_hot_standby",            I2C_CONF_VIN_HOT_STANDBY,       WP5_CFG_INT,   false, 1, 5, true,     0,   1, 0},
    {"voltage_confirm_count",      I2C_CONF_VOLTAGE_CONFIRM_COUNT, WP5_CFG_INT,   false, 1, 8, false,    0,   5, 0},
    {"low_voltage_debounce",       I2C_CONF_LOW_VOLTAGE_DEBOUNCE,  WP5_CFG_INT,   false, 0, 0, false,    0,  60, WP5_CAP_TELEMETRY_EXT},
    {"early_power_cut",            I2C_CONF_EARLY_POWER_CUT,       WP5_CFG_INT,   false, 0, 0, false,    0,   1, WP5_CAP_TELEMETRY_EXT},
};

static const size_t g_config_key_count = sizeof(g_config_keys) / sizeof(g_config_keys[0]);

static int open_if_needed(int dev, bool *need_close) {
    if (dev >= 0) {
        *need_close = false;
        return dev;
    }
    int opened = open_i2c_device();
    if (opened < 0) {
        *need_close = false;
        return -1;
    }
    *need_close = true;
    return opened;
}

static int fw_id_to_model(int fw_id) {
    switch (fw_id) {
        case FW_ID_WITTYPI_5:      return MODEL_WITTYPI_5;
        case FW_ID_WITTYPI_5_MINI: return MODEL_WITTYPI_5_MINI;
        case FW_ID_WITTYPI_5_L3V7: return MODEL_WITTYPI_5_L3V7;
        default:                   return MODEL_UNKNOWN;
    }
}

static bool fw_at_least(int major, int minor, int req_major, int req_minor) {
    return major > req_major || (major == req_major && minor >= req_minor);
}

static int map_admin_status_errno(uint8_t status) {
    switch (status) {
        case ADMIN_STATUS_OK:                   return 0;
        case ADMIN_STATUS_FILE_NOT_FOUND:       return -ENOENT;
        case ADMIN_STATUS_CANNOT_DELETE_ACTIVE: return -EBUSY;
        case ADMIN_STATUS_IO_ERROR:             return -EIO;
        case ADMIN_STATUS_INVALID_PACKET:       return -EINVAL;
        case ADMIN_STATUS_FILE_TOO_LARGE:       return -EMSGSIZE;
        case ADMIN_STATUS_INVALID_DIRECTORY:    return -EINVAL;
        case ADMIN_STATUS_BUSY:                 return -ETIMEDOUT;
        default:                                return -EIO;
    }
}

const char *wp5_admin_status_str(uint8_t status) {
    switch (status) {
        case ADMIN_STATUS_OK:                   return "OK";
        case ADMIN_STATUS_FILE_NOT_FOUND:       return "File not found";
        case ADMIN_STATUS_CANNOT_DELETE_ACTIVE: return "Cannot delete active schedule script";
        case ADMIN_STATUS_IO_ERROR:             return "I/O error";
        case ADMIN_STATUS_INVALID_PACKET:       return "Invalid packet";
        case ADMIN_STATUS_FILE_TOO_LARGE:       return "File too large";
        case ADMIN_STATUS_INVALID_DIRECTORY:    return "Invalid directory";
        case ADMIN_STATUS_BUSY:                 return "Device busy";
        default:                                return "Unknown status";
    }
}

static bool read_alarm_regs(int dev, uint8_t sec_reg, Wp5AlarmState *out) {
    memset(out, 0, sizeof(*out));
    int s = i2c_get(dev, sec_reg);
    int m = i2c_get(dev, (uint8_t)(sec_reg + 1));
    int h = i2c_get(dev, (uint8_t)(sec_reg + 2));
    int d = i2c_get(dev, (uint8_t)(sec_reg + 3));
    if (s < 0 || m < 0 || h < 0 || d < 0) {
        return false;
    }
    uint8_t sec = bcd_to_dec((uint8_t)s);
    uint8_t min = bcd_to_dec((uint8_t)m);
    uint8_t hour = bcd_to_dec((uint8_t)h);
    uint8_t day = bcd_to_dec((uint8_t)d);
    if (sec > 59 || min > 59 || hour > 23 || day == 0 || day > 31) {
        out->valid = false;
        return true;
    }
    out->valid = true;
    out->day = day;
    out->hour = hour;
    out->minute = min;
    out->second = sec;
    return true;
}

int wp5_read_status(int dev, Wp5StatusSnapshot *out) {
    if (!out) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));
    out->model = MODEL_UNKNOWN;
    out->power_mode = -1;
    out->rpi_state = -1;

    bool need_close = false;
    int fd = open_if_needed(dev, &need_close);
    if (fd < 0) {
        return -EIO;
    }

    int lock_fd = lock_file();
    if (lock_fd < 0) {
        if (need_close) close_i2c_device(fd);
        return -EIO;
    }

    int fw_id = i2c_get(fd, I2C_FW_ID);
    if (fw_id < 0) {
        unlock_file(lock_fd);
        if (need_close) close_i2c_device(fd);
        return -EIO;
    }
    out->model = fw_id_to_model(fw_id);
    if (out->model == MODEL_UNKNOWN) {
        unlock_file(lock_fd);
        if (need_close) close_i2c_device(fd);
        return -EIO;
    }

    int maj = i2c_get(fd, I2C_FW_VERSION_MAJOR);
    int min = i2c_get(fd, I2C_FW_VERSION_MINOR);
    if (maj >= 0 && min >= 0) {
        out->has_fw_version = true;
        out->fw_major = maj;
        out->fw_minor = min;
    }

    out->temperature_c = get_temperature();
    out->power_mode = i2c_get(fd, I2C_POWER_MODE);
    out->vusb_v = get_vusb();
    out->vin_v = get_vin();
    out->vout_v = get_vout();
    out->iout_a = get_iout();
    out->rpi_state = i2c_get(fd, I2C_RPI_STATE);

    int reason_reg = i2c_get(fd, I2C_ACTION_REASON);
    if (reason_reg >= 0) {
        out->startup_reason = (reason_reg & 0xF0) >> 4;
        out->shutdown_reason = reason_reg & 0x0F;
    }
    int misc = i2c_get(fd, I2C_MISC);
    out->script_in_use = (misc >= 0) && ((misc & 0x01) != 0);

    out->has_rtc_time = get_rtc_time(&out->rtc_time);
    out->rtc_valid = out->has_rtc_time && is_time_valid(&out->rtc_time);

    if (out->has_fw_version && fw_at_least(out->fw_major, out->fw_minor, 1, 8)) {
        out->has_dst = wp5_read_dst_settings(&out->dst_rule, &out->dst_applied);
    }

    (void)read_alarm_regs(fd, I2C_CONF_ALARM1_SECOND, &out->startup_alarm);
    (void)read_alarm_regs(fd, I2C_CONF_ALARM2_SECOND, &out->shutdown_alarm);

    uint8_t ext_caps = 0;
    if (wp5_probe_ext_caps(fd, &ext_caps, NULL) == 0) {
        out->ext_caps = ext_caps;
        if ((ext_caps & WP5_CAP_TELEMETRY_EXT) != 0) {
            int flags = i2c_get(fd, I2C_EXT_STATUS_FLAGS);
            int failovers = i2c_get(fd, I2C_EXT_FAILOVER_COUNT);
            int wdt_resets = i2c_get(fd, I2C_EXT_WATCHDOG_RESETS);
            if (flags >= 0 && failovers >= 0 && wdt_resets >= 0) {
                out->ext_telemetry_valid = true;
                out->rpi_3v3_present = (flags & WP5_EXT_FLAG_RPI_3V3) != 0;
                out->hw_watchdog_reboot = (flags & WP5_EXT_FLAG_HW_WDT_REBOOT) != 0;
                out->vin_recoverable = (flags & WP5_EXT_FLAG_VIN_RECOVERABLE) != 0;
                out->usb_msc_mounted = (flags & WP5_EXT_FLAG_USB_MSC_MOUNTED) != 0;
                out->failover_count = (uint8_t)failovers;
                out->watchdog_resets = (uint8_t)wdt_resets;
            }
        }
    }

    unlock_file(lock_fd);
    if (need_close) {
        close_i2c_device(fd);
    }
    return 0;
}

size_t wp5_config_key_count(void) {
    return g_config_key_count;
}

const Wp5ConfigKeySpec *wp5_config_key_at(size_t idx) {
    return idx < g_config_key_count ? &g_config_keys[idx] : NULL;
}

const Wp5ConfigKeySpec *wp5_config_find_key(const char *key) {
    if (!key || !*key) {
        return NULL;
    }
    for (size_t i = 0; i < g_config_key_count; ++i) {
        if (strcmp(g_config_keys[i].key, key) == 0) {
            return &g_config_keys[i];
        }
    }
    return NULL;
}

static int check_key_supported(int fd, const Wp5ConfigKeySpec *spec, int *model_out) {
    int fw_id = i2c_get_impl(fd, I2C_FW_ID, false);
    if (fw_id < 0) {
        return -EIO;
    }
    int model = fw_id_to_model(fw_id);
    if (model_out) {
        *model_out = model;
    }
    if (spec->disallow_mini && model == MODEL_WITTYPI_5_MINI) {
        return -ENOSYS;
    }
    if (spec->min_fw_major > 0 || spec->min_fw_minor > 0) {
        int maj = i2c_get(fd, I2C_FW_VERSION_MAJOR);
        int min = i2c_get(fd, I2C_FW_VERSION_MINOR);
        if (maj < 0 || min < 0) {
            return -EIO;
        }
        if (!fw_at_least(maj, min, spec->min_fw_major, spec->min_fw_minor)) {
            return -ENOSYS;
        }
    }
    if (spec->required_ext_cap != 0) {
        uint8_t caps = 0;
        int rc = wp5_probe_ext_caps(fd, &caps, NULL);
        if (rc < 0) {
            return rc;
        }
        if ((caps & spec->required_ext_cap) == 0) {
            return -ENOTSUP;
        }
    }
    return 0;
}

int wp5_config_get_key(int dev, const char *key, Wp5ConfigValue *out) {
    if (!key || !out) {
        return -EINVAL;
    }
    const Wp5ConfigKeySpec *spec = wp5_config_find_key(key);
    if (!spec) {
        return -ENOENT;
    }

    bool need_close = false;
    int fd = open_if_needed(dev, &need_close);
    if (fd < 0) {
        return -EIO;
    }

    int lock_fd = lock_file();
    if (lock_fd < 0) {
        if (need_close) close_i2c_device(fd);
        return -EIO;
    }

    int rc = check_key_supported(fd, spec, NULL);
    if (rc == 0) {
        int raw = i2c_get(fd, spec->reg);
        if (raw < 0) {
            rc = -EIO;
        } else {
            memset(out, 0, sizeof(*out));
            out->type = spec->type;
            if (spec->type == WP5_CFG_FLOAT) {
                out->float_val = (float)raw / 10.0f;
            } else if (spec->is_signed) {
                out->int_val = (int)(int8_t)(uint8_t)raw;
            } else {
                out->int_val = raw;
            }
        }
    }

    unlock_file(lock_fd);
    if (need_close) {
        close_i2c_device(fd);
    }
    return rc;
}

int wp5_config_set_key(int dev, const char *key, const Wp5ConfigValue *val) {
    if (!key || !val) {
        return -EINVAL;
    }
    const Wp5ConfigKeySpec *spec = wp5_config_find_key(key);
    if (!spec) {
        return -ENOENT;
    }

    bool need_close = false;
    int fd = open_if_needed(dev, &need_close);
    if (fd < 0) {
        return -EIO;
    }

    int lock_fd = lock_file();
    if (lock_fd < 0) {
        if (need_close) close_i2c_device(fd);
        return -EIO;
    }

    int model = MODEL_UNKNOWN;
    int rc = check_key_supported(fd, spec, &model);
    if (rc == 0) {
        uint8_t byte_val = 0;
        if (spec->type == WP5_CFG_FLOAT) {
            float fv = (val->type == WP5_CFG_FLOAT) ? val->float_val : (float)val->int_val;
            bool is_low = (strcmp(key, "low_voltage_threshold") == 0);
            if (fv == 0.0f) {
                byte_val = 0;
            } else if (model == MODEL_WITTYPI_5_L3V7) {
                if (is_low) {
                    if (fv < 3.0f || fv > 4.2f) rc = -EINVAL;
                    else byte_val = (uint8_t)(fv * 10.0f + 0.5f);
                } else {
                    if (fv != 0.1f && fv != 1.0f) rc = -EINVAL;
                    else byte_val = 1;
                }
            } else {
                if (fv < 2.0f || fv > 25.0f) rc = -EINVAL;
                else byte_val = (uint8_t)(fv * 10.0f + 0.5f);
            }
        } else {
            int iv = (val->type == WP5_CFG_INT) ? val->int_val : (int)val->float_val;
            if (iv < spec->min_int || iv > spec->max_int) {
                rc = -EINVAL;
            } else {
                byte_val = (uint8_t)(spec->is_signed ? (int8_t)iv : iv);
            }
        }

        if (rc == 0 && !i2c_set(fd, spec->reg, byte_val)) {
            rc = -EIO;
        }
    }

    unlock_file(lock_fd);
    if (need_close) {
        close_i2c_device(fd);
    }
    return rc;
}

int wp5_config_get_all(int dev, Wp5ConfigEntry *entries, size_t max_entries, size_t *count_out) {
    if (!entries || !count_out) {
        return -EINVAL;
    }
    *count_out = 0;

    bool need_close = false;
    int fd = open_if_needed(dev, &need_close);
    if (fd < 0) {
        return -EIO;
    }

    int lock_fd = lock_file();
    if (lock_fd < 0) {
        if (need_close) close_i2c_device(fd);
        return -EIO;
    }

    size_t count = 0;
    int rc = 0;
    for (size_t i = 0; i < g_config_key_count; ++i) {
        const Wp5ConfigKeySpec *spec = &g_config_keys[i];
        int sup = check_key_supported(fd, spec, NULL);
        if (sup == -ENOSYS || sup == -ENOTSUP) {
            continue;
        }
        if (sup < 0) {
            rc = sup;
            break;
        }
        if (count >= max_entries) {
            rc = -EMSGSIZE;
            break;
        }
        int raw = i2c_get(fd, spec->reg);
        if (raw < 0) {
            rc = -EIO;
            break;
        }
        entries[count].key = spec->key;
        entries[count].value.type = spec->type;
        if (spec->type == WP5_CFG_FLOAT) {
            entries[count].value.int_val = 0;
            entries[count].value.float_val = (float)raw / 10.0f;
        } else if (spec->is_signed) {
            entries[count].value.int_val = (int)(int8_t)(uint8_t)raw;
            entries[count].value.float_val = 0.0f;
        } else {
            entries[count].value.int_val = raw;
            entries[count].value.float_val = 0.0f;
        }
        count++;
    }

    unlock_file(lock_fd);
    if (need_close) {
        close_i2c_device(fd);
    }
    if (rc == 0) {
        *count_out = count;
    }
    return rc;
}

/* --------------------------------------------------------------------------
 * Protocol framing & file/admin helpers
 * -------------------------------------------------------------------------- */

static int parse_hex_nibble(uint8_t ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    return -1;
}

static void append_crc_hex(uint8_t crc, uint8_t out[2]) {
    static const char hex[] = "0123456789ABCDEF";
    out[0] = (uint8_t)hex[(crc >> 4) & 0x0F];
    out[1] = (uint8_t)hex[crc & 0x0F];
}

static bool has_valid_filename_chars(const char *filename) {
    if (!filename || !*filename) {
        return false;
    }
    size_t len = strlen(filename);
    if (len >= WP5_OPS_MAX_FILENAME) {
        return false;
    }
    if (strstr(filename, "..") != NULL) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)filename[i];
        if (c == '/' || c == '\\' || c == PACKET_BEGIN ||
            c == PACKET_DELIMITER || c == PACKET_END || c < 0x20 || c == 0x7F) {
            return false;
        }
    }
    return true;
}

bool wp5_is_valid_schedule_filename(const char *filename) {
    if (!has_valid_filename_chars(filename)) {
        return false;
    }
    const char *dot = strrchr(filename, '.');
    if (!dot) {
        return false;
    }
    return strcasecmp(dot, ".wpi") == 0 ||
           strcasecmp(dot, ".act") == 0 ||
           strcasecmp(dot, ".skd") == 0;
}

static bool pack_filename_pkt(const char *filename, uint8_t *out, size_t out_size, size_t *len_out) {
    if (!has_valid_filename_chars(filename)) {
        return false;
    }
    size_t nlen = strlen(filename);
    if (nlen + 5 > out_size) {
        return false;
    }
    out[0] = PACKET_BEGIN;
    memcpy(out + 1, filename, nlen);
    out[nlen + 1] = PACKET_DELIMITER;
    uint8_t crc = calculate_crc8(out, nlen + 2);
    append_crc_hex(crc, out + nlen + 2);
    out[nlen + 4] = PACKET_END;
    if (len_out) {
        *len_out = nlen + 5;
    }
    return true;
}

static bool pack_upload_pkt(const char *filename, const uint8_t *data, size_t len,
                            uint8_t *out, size_t out_size, size_t *len_out) {
    size_t nlen = strlen(filename);
    size_t needed = 1 + nlen + 1 + len + 1 + 2 + 1;
    if (needed > out_size) {
        return false;
    }
    size_t pos = 0;
    out[pos++] = PACKET_BEGIN;
    memcpy(out + pos, filename, nlen);
    pos += nlen;
    out[pos++] = PACKET_DELIMITER;
    if (len > 0 && data) {
        memcpy(out + pos, data, len);
        pos += len;
    }
    out[pos++] = PACKET_DELIMITER;
    uint8_t crc = calculate_crc8(out, pos);
    append_crc_hex(crc, out + pos);
    pos += 2;
    out[pos++] = PACKET_END;
    if (len_out) {
        *len_out = pos;
    }
    return true;
}

void wp5_free_string_list(char **names, size_t count) {
    if (!names) {
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        free(names[i]);
    }
    free(names);
}

static int cmp_str_ptr(const void *a, const void *b) {
    const char *const *sa = (const char *const *)a;
    const char *const *sb = (const char *const *)b;
    return strcasecmp(*sa, *sb);
}

int wp5_list_remote_files(int dev, uint8_t dir, char ***names_out, size_t *count_out) {
    if (!names_out || !count_out) {
        return -EINVAL;
    }
    *names_out = NULL;
    *count_out = 0;
    if (dir < DIRECTORY_ROOT || dir > DIRECTORY_SCHEDULE) {
        return -EINVAL;
    }

    bool need_close = false;
    int fd = open_if_needed(dev, &need_close);
    if (fd < 0) {
        return -EIO;
    }

    int lock_fd = lock_file();
    if (lock_fd < 0) {
        if (need_close) close_i2c_device(fd);
        return -EIO;
    }

    int rc = 0;
    uint8_t packet[OPS_LIST_BUF_SIZE];
    int plen = 0;
    uint8_t status = ADMIN_STATUS_UNKNOWN;

    if (!i2c_set(fd, I2C_ADMIN_DIR, dir)) {
        rc = -EIO;
        goto done;
    }
    if (!run_admin_command_wait(I2C_ADMIN_PWD_CMD_LIST_FILES, &status)) {
        rc = (status == ADMIN_STATUS_BUSY) ? -ETIMEDOUT : -EIO;
        goto done;
    }
    if (status != ADMIN_STATUS_OK) {
        rc = map_admin_status_errno(status);
        goto done;
    }

    plen = i2c_read_stream_util(fd, I2C_ADMIN_DOWNLOAD, packet, OPS_LIST_BUF_SIZE - 1, PACKET_END);
    if (plen < 4 || packet[0] != PACKET_BEGIN || packet[plen - 1] != PACKET_END) {
        rc = -EIO;
        goto done;
    }

    int last_delim = -1;
    for (int i = 1; i + 1 < plen; ++i) {
        if (packet[i] == PACKET_DELIMITER) {
            last_delim = i;
        }
    }
    if (last_delim < 1 || last_delim + 3 != plen - 1) {
        rc = -EIO;
        goto done;
    }
    int hi = parse_hex_nibble(packet[last_delim + 1]);
    int lo = parse_hex_nibble(packet[last_delim + 2]);
    if (hi < 0 || lo < 0 || (uint8_t)((hi << 4) | lo) != calculate_crc8(packet, (size_t)(last_delim + 1))) {
        rc = -EIO;
        goto done;
    }

    char **list = NULL;
    size_t count = 0;
    size_t start = 1;
    for (int i = 1; i <= last_delim; ++i) {
        if (packet[i] != PACKET_DELIMITER) continue;
        size_t nlen = (size_t)i - start;
        if (nlen > 0 && count < OPS_MAX_LIST_FILES) {
            char *item = (char *)malloc(nlen + 1);
            char **tmp = (char **)realloc(list, (count + 1) * sizeof(char *));
            if (!item || !tmp) {
                free(item);
                wp5_free_string_list(tmp ? tmp : list, count);
                rc = -ENOMEM;
                goto done;
            }
            list = tmp;
            memcpy(item, packet + start, nlen);
            item[nlen] = '\0';
            list[count++] = item;
        }
        start = (size_t)i + 1;
    }

    if (count > 1) {
        qsort(list, count, sizeof(char *), cmp_str_ptr);
    }
    *names_out = list;
    *count_out = count;

done:
    unlock_file(lock_fd);
    if (need_close) {
        close_i2c_device(fd);
    }
    return rc;
}

int wp5_upload_schedule_buffer(int dev, const char *filename,
                               const uint8_t *data, size_t len,
                               uint8_t *admin_status_out) {
    if (admin_status_out) *admin_status_out = ADMIN_STATUS_UNKNOWN;
    if (!wp5_is_valid_schedule_filename(filename) || (len > 0 && !data)) {
        return -EINVAL;
    }
    if (len > WP5_OPS_MAX_UPLOAD_BYTES) {
        return -EMSGSIZE;
    }
    for (size_t i = 0; i < len; ++i) {
        if (data[i] == PACKET_BEGIN || data[i] == PACKET_DELIMITER ||
            data[i] == PACKET_END || data[i] == 0) {
            return -EINVAL;
        }
    }

    uint8_t packet[1 + WP5_OPS_MAX_FILENAME + 1 + WP5_OPS_MAX_UPLOAD_BYTES + 1 + 2 + 1];
    size_t plen = 0;
    if (!pack_upload_pkt(filename, data, len, packet, sizeof(packet), &plen)) {
        return -EINVAL;
    }

    bool need_close = false;
    int fd = open_if_needed(dev, &need_close);
    if (fd < 0) {
        return -EIO;
    }

    int lock_fd = lock_file();
    if (lock_fd < 0) {
        if (need_close) close_i2c_device(fd);
        return -EIO;
    }

    int rc = 0;
    uint8_t status = ADMIN_STATUS_UNKNOWN;
    uint8_t caps = 0;
    uint8_t burst_max = 0;
    if (wp5_probe_ext_caps(fd, &caps, &burst_max) != 0) {
        rc = -EIO;
        goto done;
    }
    if (!i2c_set(fd, I2C_ADMIN_DIR, DIRECTORY_SCHEDULE)) {
        rc = -EIO;
        goto done;
    }
    if ((caps & WP5_CAP_TRANSFER_EXT) != 0 && burst_max > 0) {
        size_t off = 0;
        while (off < plen) {
            size_t rem = plen - off;
            uint8_t chunk = (uint8_t)(rem > burst_max ? burst_max : rem);
            if (i2c_write_upload_burst(fd, packet + off, chunk) != 0) {
                rc = -EIO;
                goto done;
            }
            off += chunk;
        }
    } else {
        if (i2c_write_stream_util(fd, I2C_ADMIN_UPLOAD, packet, (int)plen, PACKET_END) != (int)plen) {
            rc = -EIO;
            goto done;
        }
    }
    if (!run_admin_command_wait(I2C_ADMIN_PWD_CMD_FILE_UPLOAD, &status)) {
        rc = (status == ADMIN_STATUS_BUSY) ? -ETIMEDOUT : -EIO;
    } else {
        rc = map_admin_status_errno(status);
    }
    if (admin_status_out) *admin_status_out = status;

done:
    unlock_file(lock_fd);
    if (need_close) {
        close_i2c_device(fd);
    }
    return rc;
}

int wp5_activate_schedule(int dev, const char *filename, uint8_t *admin_status_out) {
    if (admin_status_out) *admin_status_out = ADMIN_STATUS_UNKNOWN;
    if (!wp5_is_valid_schedule_filename(filename)) {
        return -EINVAL;
    }

    uint8_t packet[WP5_OPS_MAX_FILENAME + 8];
    size_t plen = 0;
    if (!pack_filename_pkt(filename, packet, sizeof(packet), &plen)) {
        return -EINVAL;
    }

    bool need_close = false;
    int fd = open_if_needed(dev, &need_close);
    if (fd < 0) {
        return -EIO;
    }

    int lock_fd = lock_file();
    if (lock_fd < 0) {
        if (need_close) close_i2c_device(fd);
        return -EIO;
    }

    int rc = 0;
    uint8_t status = ADMIN_STATUS_UNKNOWN;
    if (!i2c_set(fd, I2C_ADMIN_DIR, DIRECTORY_SCHEDULE) ||
        i2c_write_stream_util(fd, I2C_ADMIN_UPLOAD, packet, (int)plen, PACKET_END) != (int)plen) {
        rc = -EIO;
        goto done;
    }
    if (!run_admin_command_wait(I2C_ADMIN_PWD_CMD_CHOOSE_SCRIPT, &status)) {
        rc = (status == ADMIN_STATUS_BUSY) ? -ETIMEDOUT : -EIO;
    } else {
        rc = map_admin_status_errno(status);
    }
    if (admin_status_out) *admin_status_out = status;

done:
    unlock_file(lock_fd);
    if (need_close) {
        close_i2c_device(fd);
    }
    return rc;
}

static bool read_stream_exact(int fd, uint8_t *buf, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        int v = i2c_get_once(fd, I2C_ADMIN_DOWNLOAD);
        if (v < 0) {
            return false;
        }
        buf[i] = (uint8_t)v;
    }
    return true;
}

static int download_chunked_stream(int fd, uint8_t ext_caps,
                                   uint8_t **data_out, size_t *len_out,
                                   size_t max_bytes, uint8_t *status_inout) {
    int rc = 0;
    uint8_t status = status_inout ? *status_inout : ADMIN_STATUS_UNKNOWN;
    uint8_t *out_buf = NULL;
    size_t out_len = 0;
    bool can_resend = (ext_caps & WP5_CAP_TRANSFER_EXT) != 0;

    if (max_bytes == 0) {
        max_bytes = WP5_OPS_MAX_DOWNLOAD_BYTES;
    }

    while (true) {
        uint8_t header[6];
        uint8_t tail[OPS_MAX_CHUNK_BYTES + 4];
        int chunk_len = 0;
        bool chunk_ok = false;

        for (int attempt = 0; ; ++attempt) {
            chunk_ok = false;
            chunk_len = 0;

            if (read_stream_exact(fd, header, sizeof(header)) &&
                header[0] == PACKET_BEGIN && header[5] == PACKET_DELIMITER) {
                for (int i = 1; i <= 4; ++i) {
                    int nib = parse_hex_nibble(header[i]);
                    if (nib < 0) {
                        chunk_len = -1;
                        break;
                    }
                    chunk_len = (chunk_len << 4) | nib;
                }
                if (chunk_len >= 0 && chunk_len <= OPS_MAX_CHUNK_BYTES &&
                    read_stream_exact(fd, tail, (size_t)chunk_len + 4) &&
                    tail[chunk_len] == PACKET_DELIMITER &&
                    tail[chunk_len + 3] == PACKET_END) {
                    int hi = parse_hex_nibble(tail[chunk_len + 1]);
                    int lo = parse_hex_nibble(tail[chunk_len + 2]);
                    uint8_t full[OPS_MAX_CHUNK_BYTES + 10];
                    memcpy(full, header, 6);
                    memcpy(full + 6, tail, (size_t)chunk_len + 4);
                    if (hi >= 0 && lo >= 0 &&
                        (uint8_t)((hi << 4) | lo) == calculate_crc8(full, (size_t)chunk_len + 7)) {
                        chunk_ok = true;
                    }
                }
            }

            if (chunk_ok) {
                break;
            }
            if (!can_resend || attempt >= WP5_DOWNLOAD_CHUNK_MAX_RETRIES) {
                rc = -EIO;
                break;
            }

            uint8_t resend_status = ADMIN_STATUS_UNKNOWN;
            if (!run_admin_command_wait(I2C_ADMIN_PWD_CMD_DOWNLOAD_RESEND, &resend_status)) {
                status = resend_status;
                rc = (resend_status == ADMIN_STATUS_BUSY) ? -ETIMEDOUT : -EIO;
                break;
            }
            if (resend_status != ADMIN_STATUS_OK) {
                status = resend_status;
                rc = map_admin_status_errno(resend_status);
                break;
            }
        }

        if (!chunk_ok) {
            break;
        }

        if (chunk_len == 0) {
            break;
        }
        if (out_len + (size_t)chunk_len > max_bytes) {
            rc = -EMSGSIZE;
            break;
        }
        uint8_t *tmp = (uint8_t *)realloc(out_buf, out_len + (size_t)chunk_len + 1);
        if (!tmp) {
            rc = -ENOMEM;
            break;
        }
        out_buf = tmp;
        memcpy(out_buf + out_len, tail, (size_t)chunk_len);
        out_len += (size_t)chunk_len;
        out_buf[out_len] = '\0';

        if (!run_admin_command_wait(I2C_ADMIN_PWD_CMD_FILE_DOWNLOAD_NEXT, &status)) {
            rc = (status == ADMIN_STATUS_BUSY) ? -ETIMEDOUT : -EIO;
            break;
        }
        if (status != ADMIN_STATUS_OK) {
            rc = map_admin_status_errno(status);
            break;
        }
    }

    if (rc != 0 && status == ADMIN_STATUS_OK) {
        status = ADMIN_STATUS_UNKNOWN;
    }
    if (status_inout) *status_inout = status;

    if (rc != 0) {
        free(out_buf);
        return rc;
    }
    if (!out_buf) {
        out_buf = (uint8_t *)calloc(1, 1);
        if (!out_buf) return -ENOMEM;
    }
    *data_out = out_buf;
    *len_out = out_len;
    return 0;
}

int wp5_download_remote_buffer(int dev, uint8_t dir, const char *filename,
                               uint8_t **data_out, size_t *len_out,
                               size_t max_bytes, uint8_t *admin_status_out) {
    if (admin_status_out) *admin_status_out = ADMIN_STATUS_UNKNOWN;
    if (!data_out || !len_out || !has_valid_filename_chars(filename)) {
        return -EINVAL;
    }
    if (dir < DIRECTORY_ROOT || dir > DIRECTORY_SCHEDULE) {
        return -EINVAL;
    }
    *data_out = NULL;
    *len_out = 0;

    uint8_t packet[WP5_OPS_MAX_FILENAME + 8];
    size_t plen = 0;
    if (!pack_filename_pkt(filename, packet, sizeof(packet), &plen)) {
        return -EINVAL;
    }

    bool need_close = false;
    int fd = open_if_needed(dev, &need_close);
    if (fd < 0) {
        return -EIO;
    }

    int lock_fd = lock_file();
    if (lock_fd < 0) {
        if (need_close) close_i2c_device(fd);
        return -EIO;
    }

    int rc = 0;
    uint8_t status = ADMIN_STATUS_UNKNOWN;
    uint8_t caps = 0;
    rc = wp5_probe_ext_caps(fd, &caps, NULL);
    if (rc != 0) {
        goto done;
    }

    if (!i2c_set(fd, I2C_ADMIN_DIR, dir) ||
        i2c_write_stream_util(fd, I2C_ADMIN_UPLOAD, packet, (int)plen, PACKET_END) != (int)plen) {
        rc = -EIO;
        goto done;
    }
    if (!run_admin_command_wait(I2C_ADMIN_PWD_CMD_FILE_DOWNLOAD, &status)) {
        rc = (status == ADMIN_STATUS_BUSY) ? -ETIMEDOUT : -EIO;
        goto done;
    }
    if (status != ADMIN_STATUS_OK) {
        rc = map_admin_status_errno(status);
        goto done;
    }

    rc = download_chunked_stream(fd, caps, data_out, len_out, max_bytes, &status);

done:
    if (rc != 0 && status == ADMIN_STATUS_OK) {
        status = ADMIN_STATUS_UNKNOWN;
    }
    if (admin_status_out) *admin_status_out = status;
    unlock_file(lock_fd);
    if (need_close) {
        close_i2c_device(fd);
    }
    return rc;
}

int wp5_download_ram_log(int dev, uint8_t **data_out, size_t *len_out,
                         uint8_t *admin_status_out) {
    if (admin_status_out) *admin_status_out = ADMIN_STATUS_UNKNOWN;
    if (!data_out || !len_out) {
        return -EINVAL;
    }
    *data_out = NULL;
    *len_out = 0;

    bool need_close = false;
    int fd = open_if_needed(dev, &need_close);
    if (fd < 0) {
        return -EIO;
    }

    int lock_fd = lock_file();
    if (lock_fd < 0) {
        if (need_close) close_i2c_device(fd);
        return -EIO;
    }

    int rc = 0;
    uint8_t status = ADMIN_STATUS_UNKNOWN;
    uint8_t caps = 0;
    rc = wp5_probe_ext_caps(fd, &caps, NULL);
    if (rc != 0) {
        goto done;
    }
    if ((caps & WP5_CAP_LOG_EXT) == 0) {
        rc = -ENOTSUP;
        goto done;
    }
    if (!run_admin_command_wait(I2C_ADMIN_PWD_CMD_LOG_RAM_SNAPSHOT, &status)) {
        rc = (status == ADMIN_STATUS_BUSY) ? -ETIMEDOUT : -EIO;
        goto done;
    }
    if (status != ADMIN_STATUS_OK) {
        rc = map_admin_status_errno(status);
        goto done;
    }

    rc = download_chunked_stream(fd, caps, data_out, len_out, WP5_OPS_MAX_DOWNLOAD_BYTES, &status);

done:
    if (rc != 0 && status == ADMIN_STATUS_OK) {
        status = ADMIN_STATUS_UNKNOWN;
    }
    if (admin_status_out) *admin_status_out = status;
    unlock_file(lock_fd);
    if (need_close) close_i2c_device(fd);
    return rc;
}

int wp5_download_log_tail(int dev, uint8_t tail_kb, uint8_t **data_out,
                          size_t *len_out, uint8_t *admin_status_out) {
    if (admin_status_out) *admin_status_out = ADMIN_STATUS_UNKNOWN;
    if (!data_out || !len_out) {
        return -EINVAL;
    }
    *data_out = NULL;
    *len_out = 0;

    bool need_close = false;
    int fd = open_if_needed(dev, &need_close);
    if (fd < 0) {
        return -EIO;
    }

    int lock_fd = lock_file();
    if (lock_fd < 0) {
        if (need_close) close_i2c_device(fd);
        return -EIO;
    }

    int rc = 0;
    uint8_t status = ADMIN_STATUS_UNKNOWN;
    uint8_t caps = 0;
    rc = wp5_probe_ext_caps(fd, &caps, NULL);
    if (rc != 0) {
        goto done;
    }
    if ((caps & WP5_CAP_LOG_EXT) == 0) {
        rc = -ENOTSUP;
        goto done;
    }
    if (!i2c_set(fd, I2C_EXT_PARAM, tail_kb)) {
        rc = -EIO;
        goto done;
    }
    if (!run_admin_command_wait(I2C_ADMIN_PWD_CMD_LOG_TAIL, &status)) {
        rc = (status == ADMIN_STATUS_BUSY) ? -ETIMEDOUT : -EIO;
        goto done;
    }
    if (status != ADMIN_STATUS_OK) {
        rc = map_admin_status_errno(status);
        goto done;
    }

    rc = download_chunked_stream(fd, caps, data_out, len_out, WP5_OPS_MAX_DOWNLOAD_BYTES, &status);

done:
    if (rc != 0 && status == ADMIN_STATUS_OK) {
        status = ADMIN_STATUS_UNKNOWN;
    }
    if (admin_status_out) *admin_status_out = status;
    unlock_file(lock_fd);
    if (need_close) close_i2c_device(fd);
    return rc;
}

int wp5_truncate_log(int dev, uint8_t *admin_status_out) {
    if (admin_status_out) *admin_status_out = ADMIN_STATUS_UNKNOWN;

    bool need_close = false;
    int fd = open_if_needed(dev, &need_close);
    if (fd < 0) {
        return -EIO;
    }

    int lock_fd = lock_file();
    if (lock_fd < 0) {
        if (need_close) close_i2c_device(fd);
        return -EIO;
    }

    int rc = 0;
    uint8_t status = ADMIN_STATUS_UNKNOWN;
    uint8_t caps = 0;
    rc = wp5_probe_ext_caps(fd, &caps, NULL);
    if (rc != 0) {
        goto done;
    }
    if ((caps & WP5_CAP_LOG_EXT) == 0) {
        rc = -ENOTSUP;
        goto done;
    }
    if (!run_admin_command_wait(I2C_ADMIN_PWD_CMD_LOG_TRUNCATE, &status)) {
        rc = (status == ADMIN_STATUS_BUSY) ? -ETIMEDOUT : -EIO;
    } else {
        rc = map_admin_status_errno(status);
    }

done:
    if (admin_status_out) *admin_status_out = status;
    unlock_file(lock_fd);
    if (need_close) close_i2c_device(fd);
    return rc;
}

int wp5_delete_schedule(int dev, const char *filename, uint8_t *admin_status_out) {
    if (admin_status_out) *admin_status_out = ADMIN_STATUS_UNKNOWN;
    if (!has_valid_filename_chars(filename)) {
        return -EINVAL;
    }

    uint8_t packet[WP5_OPS_MAX_FILENAME + 8];
    size_t plen = 0;
    if (!pack_filename_pkt(filename, packet, sizeof(packet), &plen)) {
        return -EINVAL;
    }

    bool need_close = false;
    int fd = open_if_needed(dev, &need_close);
    if (fd < 0) {
        return -EIO;
    }

    int lock_fd = lock_file();
    if (lock_fd < 0) {
        if (need_close) close_i2c_device(fd);
        return -EIO;
    }

    int rc = 0;
    uint8_t status = ADMIN_STATUS_UNKNOWN;
    if (!i2c_set(fd, I2C_ADMIN_DIR, DIRECTORY_SCHEDULE) ||
        i2c_write_stream_util(fd, I2C_ADMIN_UPLOAD, packet, (int)plen, PACKET_END) != (int)plen) {
        rc = -EIO;
        goto done;
    }
    if (!run_admin_command_wait(I2C_ADMIN_PWD_CMD_FILE_DELETE, &status)) {
        rc = (status == ADMIN_STATUS_BUSY) ? -ETIMEDOUT : -EIO;
    } else {
        rc = map_admin_status_errno(status);
    }
    if (admin_status_out) *admin_status_out = status;

done:
    unlock_file(lock_fd);
    if (need_close) {
        close_i2c_device(fd);
    }
    return rc;
}

int wp5_exec_admin_op(int dev, const char *op_name, uint8_t *admin_status_out) {
    (void)dev;
    if (admin_status_out) *admin_status_out = ADMIN_STATUS_UNKNOWN;
    if (!op_name || !*op_name) {
        return -EINVAL;
    }

    uint16_t opcode = 0;
    if (strcmp(op_name, "sync_conf") == 0)               opcode = I2C_ADMIN_PWD_CMD_SYNC_CONF;
    else if (strcmp(op_name, "save_log") == 0)           opcode = I2C_ADMIN_PWD_CMD_SAVE_LOG;
    else if (strcmp(op_name, "reset_conf") == 0)         opcode = I2C_ADMIN_PWD_CMD_RESET_CONF;
    else if (strcmp(op_name, "reset_rtc") == 0)          opcode = I2C_ADMIN_PWD_CMD_RESET_RTC;
    else if (strcmp(op_name, "purge_script") == 0)       opcode = I2C_ADMIN_PWD_CMD_PURGE_SCRIPT;
    else if (strcmp(op_name, "eeprom_wp_on") == 0)       opcode = I2C_ADMIN_PWD_CMD_ENABLE_ID_EEPROM_WP;
    else if (strcmp(op_name, "eeprom_wp_off") == 0)      opcode = I2C_ADMIN_PWD_CMD_DISABLE_ID_EEPROM_WP;
    else if (strcmp(op_name, "format_disk") == 0)        opcode = I2C_ADMIN_PWD_CMD_FORMAT_DISK;
    else if (strcmp(op_name, "load_script") == 0)        opcode = I2C_ADMIN_PWD_CMD_LOAD_SCRIPT;
    else if (strcmp(op_name, "print_product_info") == 0) opcode = I2C_ADMIN_PWD_CMD_PRINT_PRODUCT_INFO;
    else return -ENOENT;

    uint8_t status = ADMIN_STATUS_UNKNOWN;
    if (!run_admin_command_wait(opcode, &status)) {
        if (admin_status_out) *admin_status_out = status;
        return (status == ADMIN_STATUS_BUSY) ? -ETIMEDOUT : -EIO;
    }
    if (admin_status_out) *admin_status_out = status;
    return map_admin_status_errno(status);
}

/* --------------------------------------------------------------------------
 * Live A/B I2C OTA operations (0xB065..0xB66B)
 * -------------------------------------------------------------------------- */

#define WP5_OTA_BEGIN_MAX_RETRIES     2
#define WP5_OTA_PAGE_MAX_RETRIES      3
#define WP5_OTA_VERIFY_TIMEOUT_MS     15000u

static bool json_get_bool_or_int(const char *obj, size_t len, const char *key, bool *out) {
    const char *v = NULL;
    size_t vl = 0;
    if (!wp5_json_obj_get(obj, len, key, &v, &vl)) {
        return false;
    }
    if (wp5_json_parse_bool(v, vl, out)) {
        return true;
    }
    int64_t n = 0;
    if (wp5_json_parse_int64(v, vl, &n)) {
        *out = (n != 0);
        return true;
    }
    return false;
}

int wp5_ota_get_info(int i2c_dev, Wp5OtaInfo *out, uint8_t *admin_status) {
    if (admin_status) *admin_status = ADMIN_STATUS_UNKNOWN;
    if (!out) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));
    out->active_slot = -1;
    out->target_slot = -1;

    bool need_close = false;
    int fd = open_if_needed(i2c_dev, &need_close);
    if (fd < 0) {
        return -EIO;
    }

    int lock_fd = lock_file();
    if (lock_fd < 0) {
        if (need_close) close_i2c_device(fd);
        return -EIO;
    }

    int rc = 0;
    uint8_t status = ADMIN_STATUS_UNKNOWN;
    uint8_t caps = 0;
    uint8_t *json_buf = NULL;
    size_t json_len = 0;

    rc = wp5_probe_ext_caps(fd, &caps, NULL);
    if (rc != 0) {
        goto done;
    }
    if ((caps & WP5_CAP_OTA_EXT) == 0u) {
        rc = -ENOTSUP;
        goto done;
    }
    if (!run_admin_command_wait(I2C_ADMIN_PWD_CMD_OTA_INFO, &status)) {
        rc = (status == ADMIN_STATUS_BUSY) ? -ETIMEDOUT : -EIO;
        goto done;
    }
    if (status != ADMIN_STATUS_OK) {
        rc = map_admin_status_errno(status);
        goto done;
    }

    rc = download_chunked_stream(fd, caps, &json_buf, &json_len, 4096u, &status);
    if (rc != 0) {
        goto done;
    }

    const char *s = (const char *)json_buf;
    if (!wp5_json_validate(s, json_len)) {
        rc = -EIO;
        goto done;
    }

    const char *v = NULL;
    size_t vl = 0;
    int64_t n = 0;

    if (!json_get_bool_or_int(s, json_len, "partitioned", &out->partitioned) ||
        !json_get_bool_or_int(s, json_len, "tbyb_pending", &out->tbyb_pending)) {
        rc = -EIO;
        goto done;
    }
    if (wp5_json_obj_get(s, json_len, "active_slot", &v, &vl) && wp5_json_parse_int64(v, vl, &n)) {
        out->active_slot = (int)n;
    }
    if (wp5_json_obj_get(s, json_len, "target_slot", &v, &vl) && wp5_json_parse_int64(v, vl, &n)) {
        out->target_slot = (int)n;
    }
    if (wp5_json_obj_get(s, json_len, "slot_size", &v, &vl) && wp5_json_parse_int64(v, vl, &n) && n >= 0) {
        out->slot_size = (uint32_t)n;
    }
    if (wp5_json_obj_get(s, json_len, "product_id", &v, &vl) && wp5_json_parse_int64(v, vl, &n) && n >= 0 && n <= 255) {
        out->product_id = (uint8_t)n;
    }
    if (wp5_json_obj_get(s, json_len, "written_pages", &v, &vl) && wp5_json_parse_int64(v, vl, &n) && n >= 0) {
        out->written_pages = (uint16_t)n;
    }
    if (wp5_json_obj_get(s, json_len, "total_pages", &v, &vl) && wp5_json_parse_int64(v, vl, &n) && n >= 0) {
        out->total_pages = (uint16_t)n;
    }
    if (wp5_json_obj_get(s, json_len, "ota_state", &v, &vl)) {
        char *state_str = NULL;
        if (wp5_json_parse_string(v, vl, &state_str)) {
            snprintf(out->ota_state, sizeof(out->ota_state), "%s", state_str);
            free(state_str);
        }
    }
    if (out->ota_state[0] == '\0') {
        snprintf(out->ota_state, sizeof(out->ota_state), "idle");
    }
    out->ext_caps = caps;

done:
    free(json_buf);
    if (rc != 0 && status == ADMIN_STATUS_OK) {
        status = ADMIN_STATUS_UNKNOWN;
    }
    if (admin_status) *admin_status = status;
    unlock_file(lock_fd);
    if (need_close) close_i2c_device(fd);
    return rc;
}

static int wp5_ota_simple_cmd(int i2c_dev, uint16_t opcode, uint32_t timeout_ms, uint8_t *admin_status) {
    if (admin_status) *admin_status = ADMIN_STATUS_UNKNOWN;

    bool need_close = false;
    int fd = open_if_needed(i2c_dev, &need_close);
    if (fd < 0) {
        return -EIO;
    }

    int lock_fd = lock_file();
    if (lock_fd < 0) {
        if (need_close) close_i2c_device(fd);
        return -EIO;
    }

    int rc = 0;
    uint8_t status = ADMIN_STATUS_UNKNOWN;
    uint8_t caps = 0;
    rc = wp5_probe_ext_caps(fd, &caps, NULL);
    if (rc != 0) {
        goto done;
    }
    if ((caps & WP5_CAP_OTA_EXT) == 0u) {
        rc = -ENOTSUP;
        goto done;
    }
    if (!run_admin_command_wait_timeout(opcode, &status, timeout_ms)) {
        rc = (status == ADMIN_STATUS_BUSY) ? -ETIMEDOUT : -EIO;
    } else {
        rc = map_admin_status_errno(status);
    }

done:
    if (admin_status) *admin_status = status;
    unlock_file(lock_fd);
    if (need_close) close_i2c_device(fd);
    return rc;
}

int wp5_ota_begin(int i2c_dev, uint8_t product_id, uint32_t image_size,
                  const uint8_t sha256[WP5_SHA256_DIGEST_SIZE], bool require_tbyb,
                  uint8_t *admin_status) {
    if (admin_status) *admin_status = ADMIN_STATUS_UNKNOWN;
    if (!sha256) {
        return -EINVAL;
    }

    uint8_t frame[WP5_OTA_BEGIN_FRAME_SIZE];
    uint16_t flags = require_tbyb ? WP5_OTA_FLAG_REQUIRE_TBYB : 0u;
    wp5_ota_build_begin_frame(frame, product_id, flags, image_size, sha256);

    bool need_close = false;
    int fd = open_if_needed(i2c_dev, &need_close);
    if (fd < 0) {
        return -EIO;
    }

    int lock_fd = lock_file();
    if (lock_fd < 0) {
        if (need_close) close_i2c_device(fd);
        return -EIO;
    }

    int rc = 0;
    uint8_t status = ADMIN_STATUS_UNKNOWN;
    uint8_t caps = 0;
    uint8_t burst_max = 0;

    rc = wp5_probe_ext_caps(fd, &caps, &burst_max);
    if (rc != 0) {
        goto done;
    }
    if ((caps & WP5_CAP_OTA_EXT) == 0u || (caps & WP5_CAP_TRANSFER_EXT) == 0u || burst_max == 0u) {
        rc = -ENOTSUP;
        goto done;
    }

    for (int attempt = 0; attempt <= WP5_OTA_BEGIN_MAX_RETRIES; ++attempt) {
        status = ADMIN_STATUS_UNKNOWN;
        if (i2c_reset_firmware_upload_buffer(fd) != 0 ||
            i2c_write_raw_upload_buffer(fd, burst_max, frame, sizeof(frame)) != 0) {
            rc = -EIO;
            continue;
        }
        if (!run_admin_command_wait(I2C_ADMIN_PWD_CMD_OTA_BEGIN, &status)) {
            rc = (status == ADMIN_STATUS_BUSY) ? -ETIMEDOUT : -EIO;
            if (status == ADMIN_STATUS_BUSY) {
                break;
            }
            continue;
        }
        rc = map_admin_status_errno(status);
        if (rc == 0 || status != ADMIN_STATUS_INVALID_PACKET) {
            break;
        }
    }

done:
    if (admin_status) *admin_status = status;
    unlock_file(lock_fd);
    if (need_close) close_i2c_device(fd);
    return rc;
}

int wp5_ota_write_page(int i2c_dev, uint16_t page_index,
                       const uint8_t *data, uint16_t len, uint8_t *admin_status) {
    if (admin_status) *admin_status = ADMIN_STATUS_UNKNOWN;
    if (!data || len == 0u || len > WP5_OTA_PAGE_SIZE) {
        return -EINVAL;
    }

    uint8_t frame[WP5_OTA_PAGE_FRAME_MAX_SIZE];
    size_t frame_len = 0;
    int brc = wp5_ota_build_page_frame(frame, sizeof(frame), page_index, data, len, &frame_len);
    if (brc != 0) {
        return brc;
    }

    bool need_close = false;
    int fd = open_if_needed(i2c_dev, &need_close);
    if (fd < 0) {
        return -EIO;
    }

    int lock_fd = lock_file();
    if (lock_fd < 0) {
        if (need_close) close_i2c_device(fd);
        return -EIO;
    }

    int rc = 0;
    uint8_t status = ADMIN_STATUS_UNKNOWN;
    uint8_t caps = 0;
    uint8_t burst_max = 0;

    rc = wp5_probe_ext_caps(fd, &caps, &burst_max);
    if (rc != 0) {
        goto done;
    }
    if ((caps & WP5_CAP_OTA_EXT) == 0u || (caps & WP5_CAP_TRANSFER_EXT) == 0u || burst_max == 0u) {
        rc = -ENOTSUP;
        goto done;
    }

    for (int attempt = 0; attempt <= WP5_OTA_PAGE_MAX_RETRIES; ++attempt) {
        status = ADMIN_STATUS_UNKNOWN;
        if (i2c_reset_firmware_upload_buffer(fd) != 0 ||
            i2c_write_raw_upload_buffer(fd, burst_max, frame, frame_len) != 0) {
            rc = -EIO;
            continue;
        }
        if (!run_admin_command_wait(I2C_ADMIN_PWD_CMD_OTA_WRITE_PAGE, &status)) {
            rc = (status == ADMIN_STATUS_BUSY) ? -ETIMEDOUT : -EIO;
            if (status == ADMIN_STATUS_BUSY) {
                break;
            }
            continue;
        }
        rc = map_admin_status_errno(status);
        if (rc == 0 || status != ADMIN_STATUS_INVALID_PACKET) {
            break;
        }
    }

done:
    if (admin_status) *admin_status = status;
    unlock_file(lock_fd);
    if (need_close) close_i2c_device(fd);
    return rc;
}

int wp5_ota_verify(int i2c_dev, uint8_t *admin_status) {
    return wp5_ota_simple_cmd(i2c_dev, I2C_ADMIN_PWD_CMD_OTA_VERIFY, WP5_OTA_VERIFY_TIMEOUT_MS, admin_status);
}

int wp5_ota_apply(int i2c_dev, uint8_t *admin_status) {
    return wp5_ota_simple_cmd(i2c_dev, I2C_ADMIN_PWD_CMD_OTA_APPLY, 0u, admin_status);
}

int wp5_ota_commit(int i2c_dev, uint8_t *admin_status) {
    return wp5_ota_simple_cmd(i2c_dev, I2C_ADMIN_PWD_CMD_OTA_COMMIT, 0u, admin_status);
}

int wp5_ota_abort(int i2c_dev, uint8_t *admin_status) {
    return wp5_ota_simple_cmd(i2c_dev, I2C_ADMIN_PWD_CMD_OTA_ABORT, 0u, admin_status);
}
