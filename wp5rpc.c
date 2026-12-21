#define _GNU_SOURCE
#include "wp5rpc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include "wp5d_api.h"

static uint64_t g_next_req_id = 1;

static void set_err(Wp5RpcError *err, const char *code, const char *msg, int err_no, bool transport) {
    if (!err) return;
    memset(err, 0, sizeof(*err));
    snprintf(err->code, sizeof(err->code), "%s", code ? code : "EIO");
    snprintf(err->message, sizeof(err->message), "%s", msg ? msg : "Unknown error");
    err->err_no = err_no;
    err->is_transport_error = transport;
}

const char *wp5rpc_default_socket_path(void) {
    const char *env = getenv("WP5D_SOCKET");
    return (env && *env) ? env : WP5D_DEFAULT_SOCKET_PATH;
}

int wp5rpc_call(const char *socket_path, const char *method,
                const char *params_json, int timeout_ms,
                char **result_json_out, Wp5RpcError *err_out) {
    if (err_out) memset(err_out, 0, sizeof(*err_out));
    if (result_json_out) *result_json_out = NULL;
    if (!method || !*method) {
        set_err(err_out, "EINVAL", "Method is required", EINVAL, false);
        return -EINVAL;
    }

    const char *path = (socket_path && *socket_path) ? socket_path : wp5rpc_default_socket_path();
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (strlen(path) >= sizeof(addr.sun_path)) {
        set_err(err_out, "EINVAL", "Socket path too long", ENAMETOOLONG, true);
        return -ENAMETOOLONG;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        int e = errno;
        set_err(err_out, "EIO", strerror(e), e, true);
        return -e;
    }

    int tmo = timeout_ms > 0 ? timeout_ms : WP5RPC_DEFAULT_TIMEOUT_MS;
    struct timeval tv = {.tv_sec = tmo / 1000, .tv_usec = (tmo % 1000) * 1000};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int e = errno;
        close(fd);
        set_err(err_out, wp5_proto_errno_code(e), strerror(e), e, true);
        return -e;
    }

    Wp5JsonBuf req;
    wp5_json_init(&req);
    wp5_json_append_cstr(&req, "{\"id\":");
    wp5_json_append_int( &req, (int64_t)(g_next_req_id++));
    wp5_json_append_cstr(&req, ",\"method\":");
    wp5_json_append_str(&req, method);
    wp5_json_append_cstr(&req, ",\"params\":");
    if (params_json && *params_json) wp5_json_append_cstr(&req, params_json);
    else wp5_json_append_cstr(&req, "{}");
    wp5_json_append_cstr(&req, "}");

    if (req.oom || !req.data) {
        wp5_json_free(&req);
        close(fd);
        set_err(err_out, "EIO", "Out of memory", ENOMEM, true);
        return -ENOMEM;
    }

    int wrc = wp5_proto_write_line(fd, req.data, req.len);
    wp5_json_free(&req);
    if (wrc != 0) {
        close(fd);
        set_err(err_out, wp5_proto_errno_code(wrc), strerror(-wrc), -wrc, true);
        return wrc;
    }

    char *line = NULL;
    size_t line_len = 0;
    int rrc = wp5_proto_read_line(fd, &line, &line_len, WP5_PROTO_MAX_RESP_BYTES);
    close(fd);
    if (rrc != 0) {
        int e = (rrc > 0) ? EIO : -rrc;
        set_err(err_out, wp5_proto_errno_code(e), (rrc > 0) ? "Unexpected EOF" : strerror(e), e, true);
        return -e;
    }

    if (!wp5_json_validate(line, line_len) || !wp5_json_is_object(line, line_len)) {
        free(line);
        set_err(err_out, "EIO", "Malformed JSON response", EIO, true);
        return -EIO;
    }

    const char *ok_val = NULL; size_t ok_len = 0;
    bool ok = false;
    if (!wp5_json_obj_get(line, line_len, "ok", &ok_val, &ok_len) ||
        !wp5_json_parse_bool(ok_val, ok_len, &ok)) {
        free(line);
        set_err(err_out, "EIO", "Missing ok field in response", EIO, true);
        return -EIO;
    }

    if (!ok) {
        const char *eobj = NULL; size_t elen = 0;
        char *code = NULL, *msg = NULL;
        if (wp5_json_obj_get(line, line_len, "error", &eobj, &elen)) {
            const char *cv = NULL; size_t cvl = 0;
            if (wp5_json_obj_get(eobj, elen, "code", &cv, &cvl)) (void)wp5_json_parse_string(cv, cvl, &code);
            if (wp5_json_obj_get(eobj, elen, "message", &cv, &cvl)) (void)wp5_json_parse_string(cv, cvl, &msg);
        }
        int err_no = wp5_proto_code_to_errno(code ? code : "EIO");
        set_err(err_out, code ? code : "EIO", msg ? msg : "RPC failed", err_no, false);
        free(code);
        free(msg);
        free(line);
        return -err_no;
    }

    if (result_json_out) {
        const char *res = NULL; size_t rlen = 0;
        if (wp5_json_obj_get(line, line_len, "result", &res, &rlen)) {
            char *dup = (char *)malloc(rlen + 1);
            if (!dup) {
                free(line);
                set_err(err_out, "EIO", "Out of memory", ENOMEM, false);
                return -ENOMEM;
            }
            memcpy(dup, res, rlen);
            dup[rlen] = '\0';
            *result_json_out = dup;
        } else {
            *result_json_out = strdup("null");
        }
    }

    free(line);
    return 0;
}

static bool parse_datetime_obj(const char *obj, size_t len, DateTime *dt) {
    const char *v = NULL; size_t vl = 0; int64_t n = 0;
    if (!wp5_json_obj_get(obj, len, "year", &v, &vl) || !wp5_json_parse_int64(v, vl, &n)) return false;
    dt->year = (int16_t)n;
    if (!wp5_json_obj_get(obj, len, "month", &v, &vl) || !wp5_json_parse_int64(v, vl, &n)) return false;
    dt->month = (int8_t)n;
    if (!wp5_json_obj_get(obj, len, "day", &v, &vl) || !wp5_json_parse_int64(v, vl, &n)) return false;
    dt->day = (int8_t)n;
    if (!wp5_json_obj_get(obj, len, "hour", &v, &vl) || !wp5_json_parse_int64(v, vl, &n)) return false;
    dt->hour = (int8_t)n;
    if (!wp5_json_obj_get(obj, len, "minute", &v, &vl) || !wp5_json_parse_int64(v, vl, &n)) return false;
    dt->min = (int8_t)n;
    if (!wp5_json_obj_get(obj, len, "second", &v, &vl) || !wp5_json_parse_int64(v, vl, &n)) return false;
    dt->sec = (int8_t)n;
    if (wp5_json_obj_get(obj, len, "wday", &v, &vl) && wp5_json_parse_int64(v, vl, &n)) dt->wday = (int8_t)n;
    else dt->wday = 0;
    return true;
}

static bool parse_alarm_obj(const char *obj, size_t len, Wp5AlarmState *a) {
    const char *v = NULL; size_t vl = 0; int64_t n = 0;
    memset(a, 0, sizeof(*a));
    if (!wp5_json_obj_get(obj, len, "valid", &v, &vl) || !wp5_json_parse_bool(v, vl, &a->valid)) return false;
    if (wp5_json_obj_get(obj, len, "day", &v, &vl) && wp5_json_parse_int64(v, vl, &n)) a->day = (uint8_t)n;
    if (wp5_json_obj_get(obj, len, "hour", &v, &vl) && wp5_json_parse_int64(v, vl, &n)) a->hour = (uint8_t)n;
    if (wp5_json_obj_get(obj, len, "minute", &v, &vl) && wp5_json_parse_int64(v, vl, &n)) a->minute = (uint8_t)n;
    if (wp5_json_obj_get(obj, len, "second", &v, &vl) && wp5_json_parse_int64(v, vl, &n)) a->second = (uint8_t)n;
    return true;
}

static bool parse_dst_spec_obj(const char *obj, size_t len, bool fixed, Wp5DstTimeSpec *s) {
    const char *v = NULL; size_t vl = 0; int64_t n = 0;
    memset(s, 0, sizeof(*s));
    if (!wp5_json_obj_get(obj, len, "month", &v, &vl) || !wp5_json_parse_int64(v, vl, &n)) return false;
    s->month = (uint8_t)n;
    if (fixed) {
        if (wp5_json_obj_get(obj, len, "date", &v, &vl) && wp5_json_parse_int64(v, vl, &n)) s->date = (uint8_t)n;
    } else {
        if (wp5_json_obj_get(obj, len, "week", &v, &vl) && wp5_json_parse_int64(v, vl, &n)) s->week = (uint8_t)n;
        if (wp5_json_obj_get(obj, len, "weekday", &v, &vl) && wp5_json_parse_int64(v, vl, &n)) s->weekday = (uint8_t)n;
    }
    if (wp5_json_obj_get(obj, len, "hour", &v, &vl) && wp5_json_parse_int64(v, vl, &n)) s->hour = (uint8_t)n;
    if (wp5_json_obj_get(obj, len, "minute", &v, &vl) && wp5_json_parse_int64(v, vl, &n)) s->minute = (uint8_t)n;
    return true;
}

bool wp5rpc_parse_ping_json(const char *json, Wp5PingResult *out) {
    if (!json || !out) return false;
    size_t len = strlen(json);
    if (!wp5_json_validate(json, len) || !wp5_json_is_object(json, len)) return false;
    memset(out, 0, sizeof(*out));
    const char *v = NULL; size_t vl = 0;
    char *s = NULL;
    if (wp5_json_obj_get(json, len, "version", &v, &vl) && wp5_json_parse_string(v, vl, &s)) {
        snprintf(out->version, sizeof(out->version), "%s", s);
        free(s); s = NULL;
    }
    int64_t n = 0;
    if (wp5_json_obj_get(json, len, "pid", &v, &vl) && wp5_json_parse_int64(v, vl, &n)) out->pid = n;
    if (wp5_json_obj_get(json, len, "connected", &v, &vl)) (void)wp5_json_parse_bool(v, vl, &out->connected);
    if (wp5_json_obj_get(json, len, "model", &v, &vl) && wp5_json_parse_string(v, vl, &s)) {
        snprintf(out->model, sizeof(out->model), "%s", s);
        free(s); s = NULL;
    }
    if (wp5_json_obj_get(json, len, "fw_version", &v, &vl) && !wp5_json_is_null(v, vl) &&
        wp5_json_parse_string(v, vl, &s)) {
        out->has_fw_version = true;
        snprintf(out->fw_version, sizeof(out->fw_version), "%s", s);
        free(s); s = NULL;
    }
    if (wp5_json_obj_get(json, len, "ntp_synced", &v, &vl)) (void)wp5_json_parse_bool(v, vl, &out->ntp_synced);
    if (wp5_json_obj_get(json, len, "last_rtc_sync_epoch", &v, &vl) && !wp5_json_is_null(v, vl) &&
        wp5_json_parse_int64(v, vl, &n)) {
        out->has_last_rtc_sync = true;
        out->last_rtc_sync_epoch = n;
    }
    /* Additive field: default to 0 if an older daemon omits ext_caps */
    if (wp5_json_obj_get(json, len, "ext_caps", &v, &vl) && wp5_json_parse_int64(v, vl, &n) &&
        n >= 0 && n <= 255) {
        out->ext_caps = (uint8_t)n;
    }
    return true;
}

bool wp5rpc_parse_status_ext_json(const char *json, Wp5StatusSnapshot *out) {
    if (!json || !out) return false;
    size_t len = strlen(json);
    if (!wp5_json_validate(json, len) || !wp5_json_is_object(json, len)) return false;
    memset(out, 0, sizeof(*out));
    const char *v = NULL; size_t vl = 0;
    int64_t n = 0;
    if (wp5_json_obj_get(json, len, "ext_caps", &v, &vl) && wp5_json_parse_int64(v, vl, &n) &&
        n >= 0 && n <= 255) {
        out->ext_caps = (uint8_t)n;
    }
    if (wp5_json_obj_get(json, len, "ext_telemetry", &v, &vl) && wp5_json_is_object(v, vl)) {
        const char *tv = NULL; size_t tvl = 0;
        out->ext_telemetry_valid = true;
        if (wp5_json_obj_get(v, vl, "rpi_3v3_present", &tv, &tvl)) {
            (void)wp5_json_parse_bool(tv, tvl, &out->rpi_3v3_present);
        }
        if (wp5_json_obj_get(v, vl, "hw_watchdog_reboot", &tv, &tvl)) {
            (void)wp5_json_parse_bool(tv, tvl, &out->hw_watchdog_reboot);
        }
        if (wp5_json_obj_get(v, vl, "vin_recoverable", &tv, &tvl)) {
            (void)wp5_json_parse_bool(tv, tvl, &out->vin_recoverable);
        }
        if (wp5_json_obj_get(v, vl, "usb_msc_mounted", &tv, &tvl)) {
            (void)wp5_json_parse_bool(tv, tvl, &out->usb_msc_mounted);
        }
        if (wp5_json_obj_get(v, vl, "failover_count", &tv, &tvl) &&
            wp5_json_parse_int64(tv, tvl, &n) && n >= 0 && n <= 255) {
            out->failover_count = (uint8_t)n;
        }
        if (wp5_json_obj_get(v, vl, "watchdog_resets", &tv, &tvl) &&
            wp5_json_parse_int64(tv, tvl, &n) && n >= 0 && n <= 255) {
            out->watchdog_resets = (uint8_t)n;
        }
    }
    return true;
}

int wp5rpc_ping(const char *socket_path, char **result_json_out, Wp5RpcError *err_out) {
    return wp5rpc_call(socket_path, "daemon.ping", "{}", WP5RPC_DEFAULT_TIMEOUT_MS, result_json_out, err_out);
}

int wp5rpc_get_status(const char *socket_path, bool fresh, char **result_json_out, Wp5RpcError *err_out) {
    return wp5rpc_call(socket_path, "status.get", fresh ? "{\"fresh\":true}" : "{}",
                       WP5RPC_DEFAULT_TIMEOUT_MS, result_json_out, err_out);
}

int wp5rpc_get_rtc(const char *socket_path, DateTime *dt_out, bool *valid_out, Wp5RpcError *err_out) {
    char *res = NULL;
    int rc = wp5rpc_call(socket_path, "rtc.get", "{}", WP5RPC_DEFAULT_TIMEOUT_MS, &res, err_out);
    if (rc != 0) return rc;
    const char *v = NULL; size_t vl = 0;
    bool ok = true;
    if (valid_out) {
        ok = wp5_json_obj_get(res, strlen(res), "valid", &v, &vl) && wp5_json_parse_bool(v, vl, valid_out);
    }
    if (ok && dt_out) {
        ok = wp5_json_obj_get(res, strlen(res), "rtc_time", &v, &vl) && parse_datetime_obj(v, vl, dt_out);
    }
    free(res);
    if (!ok) {
        set_err(err_out, "EIO", "Invalid rtc.get response", EIO, false);
        return -EIO;
    }
    return 0;
}

int wp5rpc_sync_rtc(const char *socket_path, const char *direction, Wp5RpcError *err_out) {
    Wp5JsonBuf p; wp5_json_init(&p);
    wp5_json_append_cstr(&p, "{\"direction\":"); wp5_json_append_str(&p, direction); wp5_json_append_cstr(&p, "}");
    int rc = wp5rpc_call(socket_path, "rtc.sync", p.data, 15000, NULL, err_out);
    wp5_json_free(&p);
    return rc;
}

int wp5rpc_get_alarms(const char *socket_path, Wp5AlarmState *startup_out, Wp5AlarmState *shutdown_out, Wp5RpcError *err_out) {
    char *res = NULL;
    int rc = wp5rpc_call(socket_path, "alarm.get", "{}", WP5RPC_DEFAULT_TIMEOUT_MS, &res, err_out);
    if (rc != 0) return rc;
    const char *v = NULL; size_t vl = 0;
    bool ok = true;
    if (startup_out) {
        ok = wp5_json_obj_get(res, strlen(res), "startup", &v, &vl) && parse_alarm_obj(v, vl, startup_out);
    }
    if (ok && shutdown_out) {
        ok = wp5_json_obj_get(res, strlen(res), "shutdown", &v, &vl) && parse_alarm_obj(v, vl, shutdown_out);
    }
    free(res);
    return ok ? 0 : -EIO;
}

int wp5rpc_set_alarm(const char *socket_path, const char *which,
                     uint8_t day, uint8_t hour, uint8_t minute, uint8_t second,
                     Wp5RpcError *err_out) {
    Wp5JsonBuf p; wp5_json_init(&p);
    wp5_json_append_cstr(&p, "{\"which\":"); wp5_json_append_str(&p, which);
    wp5_json_append_cstr(&p, ",\"day\":"); wp5_json_append_int(&p, day);
    wp5_json_append_cstr(&p, ",\"hour\":"); wp5_json_append_int(&p, hour);
    wp5_json_append_cstr(&p, ",\"minute\":"); wp5_json_append_int(&p, minute);
    wp5_json_append_cstr(&p, ",\"second\":"); wp5_json_append_int(&p, second);
    wp5_json_append_cstr(&p, "}");
    int rc = wp5rpc_call(socket_path, "alarm.set", p.data, WP5RPC_DEFAULT_TIMEOUT_MS, NULL, err_out);
    wp5_json_free(&p);
    return rc;
}

int wp5rpc_clear_alarm(const char *socket_path, const char *which, Wp5RpcError *err_out) {
    Wp5JsonBuf p; wp5_json_init(&p);
    wp5_json_append_cstr(&p, "{\"which\":"); wp5_json_append_str(&p, which); wp5_json_append_cstr(&p, "}");
    int rc = wp5rpc_call(socket_path, "alarm.clear", p.data, WP5RPC_DEFAULT_TIMEOUT_MS, NULL, err_out);
    wp5_json_free(&p);
    return rc;
}

int wp5rpc_get_config(const char *socket_path, const char *key, char **result_json_out, Wp5RpcError *err_out) {
    Wp5JsonBuf p; wp5_json_init(&p);
    if (key && *key) {
        wp5_json_append_cstr(&p, "{\"key\":"); wp5_json_append_str(&p, key); wp5_json_append_cstr(&p, "}");
    } else {
        wp5_json_append_cstr(&p, "{}");
    }
    int rc = wp5rpc_call(socket_path, "config.get", p.data, WP5RPC_DEFAULT_TIMEOUT_MS, result_json_out, err_out);
    wp5_json_free(&p);
    return rc;
}

int wp5rpc_set_config(const char *socket_path, const char *key, const Wp5ConfigValue *val, Wp5RpcError *err_out) {
    if (!val) return -EINVAL;
    Wp5JsonBuf p; wp5_json_init(&p);
    wp5_json_append_cstr(&p, "{\"key\":"); wp5_json_append_str(&p, key);
    wp5_json_append_cstr(&p, ",\"value\":");
    if (val->type == WP5_CFG_FLOAT) wp5_json_append_double(&p, val->float_val, 1);
    else wp5_json_append_int(&p, val->int_val);
    wp5_json_append_cstr(&p, "}");
    int rc = wp5rpc_call(socket_path, "config.set", p.data, WP5RPC_DEFAULT_TIMEOUT_MS, NULL, err_out);
    wp5_json_free(&p);
    return rc;
}

int wp5rpc_get_dst(const char *socket_path, Wp5DstRule *rule_out, bool *applied_out, Wp5RpcError *err_out) {
    char *res = NULL;
    int rc = wp5rpc_call(socket_path, "dst.get", "{}", WP5RPC_DEFAULT_TIMEOUT_MS, &res, err_out);
    if (rc != 0) return rc;
    size_t rlen = strlen(res);
    const char *v = NULL; size_t vl = 0; int64_t n = 0;
    if (rule_out) {
        memset(rule_out, 0, sizeof(*rule_out));
        if (wp5_json_obj_get(res, rlen, "offset_minutes", &v, &vl) && wp5_json_parse_int64(v, vl, &n))
            rule_out->offset_minutes = (uint8_t)n;
        if (wp5_json_obj_get(res, rlen, "fixed_date", &v, &vl))
            (void)wp5_json_parse_bool(v, vl, &rule_out->fixed_date);
        if (wp5_json_obj_get(res, rlen, "begin", &v, &vl))
            (void)parse_dst_spec_obj(v, vl, rule_out->fixed_date, &rule_out->begin);
        if (wp5_json_obj_get(res, rlen, "end", &v, &vl))
            (void)parse_dst_spec_obj(v, vl, rule_out->fixed_date, &rule_out->end);
    }
    if (applied_out && wp5_json_obj_get(res, rlen, "applied", &v, &vl)) {
        (void)wp5_json_parse_bool(v, vl, applied_out);
    }
    free(res);
    return 0;
}

static void append_dst_spec(Wp5JsonBuf *p, const Wp5DstTimeSpec *s, bool fixed) {
    wp5_json_append_cstr(p, "{\"month\":"); wp5_json_append_int(p, s->month);
    if (fixed) { wp5_json_append_cstr(p, ",\"date\":"); wp5_json_append_int(p, s->date); }
    else {
        wp5_json_append_cstr(p, ",\"week\":"); wp5_json_append_int(p, s->week);
        wp5_json_append_cstr(p, ",\"weekday\":"); wp5_json_append_int(p, s->weekday);
    }
    wp5_json_append_cstr(p, ",\"hour\":"); wp5_json_append_int(p, s->hour);
    wp5_json_append_cstr(p, ",\"minute\":"); wp5_json_append_int(p, s->minute);
    wp5_json_append_cstr(p, "}");
}

int wp5rpc_set_dst(const char *socket_path, const char *preset, const Wp5DstRule *rule, Wp5RpcError *err_out) {
    Wp5JsonBuf p; wp5_json_init(&p);
    if (preset && *preset) {
        wp5_json_append_cstr(&p, "{\"preset\":"); wp5_json_append_str(&p, preset); wp5_json_append_cstr(&p, "}");
    } else if (rule) {
        wp5_json_append_cstr(&p, "{\"offset_minutes\":"); wp5_json_append_int(&p, rule->offset_minutes);
        wp5_json_append_cstr(&p, ",\"fixed_date\":"); wp5_json_append_bool(&p, rule->fixed_date);
        wp5_json_append_cstr(&p, ",\"begin\":"); append_dst_spec(&p, &rule->begin, rule->fixed_date);
        wp5_json_append_cstr(&p, ",\"end\":"); append_dst_spec(&p, &rule->end, rule->fixed_date);
        wp5_json_append_cstr(&p, "}");
    } else {
        wp5_json_free(&p);
        return -EINVAL;
    }
    int rc = wp5rpc_call(socket_path, "dst.set", p.data, 10000, NULL, err_out);
    wp5_json_free(&p);
    return rc;
}

int wp5rpc_disable_dst(const char *socket_path, Wp5RpcError *err_out) {
    return wp5rpc_call(socket_path, "dst.disable", "{}", WP5RPC_DEFAULT_TIMEOUT_MS, NULL, err_out);
}

int wp5rpc_list_schedules(const char *socket_path, char ***names_out, size_t *count_out, Wp5RpcError *err_out) {
    if (!names_out || !count_out) return -EINVAL;
    *names_out = NULL;
    *count_out = 0;
    char *res = NULL;
    int rc = wp5rpc_call(socket_path, "schedule.list", "{}", 10000, &res, err_out);
    if (rc != 0) return rc;

    const char *arr = NULL; size_t alen = 0;
    if (!wp5_json_obj_get(res, strlen(res), "files", &arr, &alen) || !wp5_json_is_array(arr, alen)) {
        free(res);
        set_err(err_out, "EIO", "Invalid schedule.list response", EIO, false);
        return -EIO;
    }

    char **list = NULL;
    size_t count = 0;
    size_t cur = 0;
    const char *el = NULL; size_t ellen = 0;
    while (wp5_json_array_next(arr, alen, &cur, &el, &ellen)) {
        char *item = NULL;
        if (!wp5_json_parse_string(el, ellen, &item)) {
            wp5_free_string_list(list, count);
            free(res);
            return -EIO;
        }
        char **tmp = (char **)realloc(list, (count + 1) * sizeof(char *));
        if (!tmp) {
            free(item);
            wp5_free_string_list(list, count);
            free(res);
            return -ENOMEM;
        }
        list = tmp;
        list[count++] = item;
    }
    free(res);
    *names_out = list;
    *count_out = count;
    return 0;
}

int wp5rpc_upload_schedule(const char *socket_path, const char *filename,
                           const uint8_t *data, size_t len, Wp5RpcError *err_out) {
    char *b64 = NULL; size_t b64_len = 0;
    int rc = wp5_base64_encode(data, len, &b64, &b64_len);
    if (rc != 0) return rc;
    Wp5JsonBuf p; wp5_json_init(&p);
    wp5_json_append_cstr(&p, "{\"filename\":"); wp5_json_append_str(&p, filename);
    wp5_json_append_cstr(&p, ",\"content_base64\":"); wp5_json_append_str_len(&p, b64, b64_len);
    wp5_json_append_cstr(&p, "}");
    free(b64);
    rc = wp5rpc_call(socket_path, "schedule.upload", p.data, 20000, NULL, err_out);
    wp5_json_free(&p);
    return rc;
}

int wp5rpc_activate_schedule(const char *socket_path, const char *filename, Wp5RpcError *err_out) {
    Wp5JsonBuf p; wp5_json_init(&p);
    wp5_json_append_cstr(&p, "{\"filename\":"); wp5_json_append_str(&p, filename); wp5_json_append_cstr(&p, "}");
    int rc = wp5rpc_call(socket_path, "schedule.activate", p.data, 25000, NULL, err_out);
    wp5_json_free(&p);
    return rc;
}

static int download_common(const char *socket_path, const char *method, const char *filename,
                           int timeout_ms, uint8_t **data_out, size_t *len_out, Wp5RpcError *err_out) {
    if (!data_out || !len_out) return -EINVAL;
    *data_out = NULL;
    *len_out = 0;
    Wp5JsonBuf p; wp5_json_init(&p);
    if (filename && *filename) {
        wp5_json_append_cstr(&p, "{\"filename\":"); wp5_json_append_str(&p, filename); wp5_json_append_cstr(&p, "}");
    } else {
        wp5_json_append_cstr(&p, "{}");
    }
    char *res = NULL;
    int rc = wp5rpc_call(socket_path, method, p.data, timeout_ms, &res, err_out);
    wp5_json_free(&p);
    if (rc != 0) return rc;

    const char *bv = NULL; size_t bvl = 0;
    char *b64 = NULL;
    if (!wp5_json_obj_get(res, strlen(res), "content_base64", &bv, &bvl) ||
        !wp5_json_parse_string(bv, bvl, &b64)) {
        free(res);
        set_err(err_out, "EIO", "Missing content_base64 in response", EIO, false);
        return -EIO;
    }
    free(res);
    rc = wp5_base64_decode(b64, strlen(b64), data_out, len_out);
    free(b64);
    return rc;
}

int wp5rpc_download_schedule(const char *socket_path, const char *filename,
                             uint8_t **data_out, size_t *len_out, Wp5RpcError *err_out) {
    return download_common(socket_path, "schedule.download", filename, 30000, data_out, len_out, err_out);
}

int wp5rpc_delete_schedule(const char *socket_path, const char *filename, Wp5RpcError *err_out) {
    Wp5JsonBuf p; wp5_json_init(&p);
    wp5_json_append_cstr(&p, "{\"filename\":"); wp5_json_append_str(&p, filename); wp5_json_append_cstr(&p, "}");
    int rc = wp5rpc_call(socket_path, "schedule.delete", p.data, 10000, NULL, err_out);
    wp5_json_free(&p);
    return rc;
}

int wp5rpc_purge_schedule(const char *socket_path, Wp5RpcError *err_out) {
    return wp5rpc_call(socket_path, "schedule.purge", "{}", 10000, NULL, err_out);
}

int wp5rpc_download_log(const char *socket_path, const char *filename,
                        uint8_t **data_out, size_t *len_out, Wp5RpcError *err_out) {
    return download_common(socket_path, "log.download", filename, WP5RPC_LOG_DOWNLOAD_TIMEOUT_MS,
                           data_out, len_out, err_out);
}

static int decode_b64_content_response(char *res, uint8_t **data_out, size_t *len_out, Wp5RpcError *err_out) {
    const char *bv = NULL; size_t bvl = 0;
    char *b64 = NULL;
    if (!wp5_json_obj_get(res, strlen(res), "content_base64", &bv, &bvl) ||
        !wp5_json_parse_string(bv, bvl, &b64)) {
        free(res);
        set_err(err_out, "EIO", "Missing content_base64 in response", EIO, false);
        return -EIO;
    }
    free(res);
    int rc = wp5_base64_decode(b64, strlen(b64), data_out, len_out);
    free(b64);
    return rc;
}

int wp5rpc_log_live(const char *socket_path, uint8_t **data_out,
                    size_t *len_out, Wp5RpcError *err_out) {
    if (!data_out || !len_out) return -EINVAL;
    *data_out = NULL;
    *len_out = 0;
    char *res = NULL;
    int rc = wp5rpc_call(socket_path, "log.live", "{}", 20000, &res, err_out);
    if (rc != 0) return rc;
    return decode_b64_content_response(res, data_out, len_out, err_out);
}

int wp5rpc_log_tail(const char *socket_path, uint8_t tail_kb, uint8_t **data_out,
                    size_t *len_out, Wp5RpcError *err_out) {
    if (!data_out || !len_out) return -EINVAL;
    *data_out = NULL;
    *len_out = 0;
    Wp5JsonBuf p; wp5_json_init(&p);
    wp5_json_append_cstr(&p, "{\"kb\":"); wp5_json_append_int(&p, tail_kb); wp5_json_append_cstr(&p, "}");
    char *res = NULL;
    int rc = wp5rpc_call(socket_path, "log.tail", p.data, WP5RPC_LOG_DOWNLOAD_TIMEOUT_MS, &res, err_out);
    wp5_json_free(&p);
    if (rc != 0) return rc;
    return decode_b64_content_response(res, data_out, len_out, err_out);
}

int wp5rpc_log_truncate(const char *socket_path, Wp5RpcError *err_out) {
    return wp5rpc_call(socket_path, "log.truncate", "{}", 20000, NULL, err_out);
}

int wp5rpc_exec_admin(const char *socket_path, const char *op_name, Wp5RpcError *err_out) {
    Wp5JsonBuf p; wp5_json_init(&p);
    wp5_json_append_cstr(&p, "{\"op\":"); wp5_json_append_str(&p, op_name); wp5_json_append_cstr(&p, "}");
    int rc = wp5rpc_call(socket_path, "admin.exec", p.data, 15000, NULL, err_out);
    wp5_json_free(&p);
    return rc;
}

int wp5rpc_notify_power(const char *socket_path, const char *action, Wp5RpcError *err_out) {
    Wp5JsonBuf p; wp5_json_init(&p);
    wp5_json_append_cstr(&p, "{\"action\":"); wp5_json_append_str(&p, action); wp5_json_append_cstr(&p, "}");
    int rc = wp5rpc_call(socket_path, "power.notify", p.data, 5000, NULL, err_out);
    wp5_json_free(&p);
    return rc;
}

bool wp5rpc_parse_ota_info_json(const char *json, Wp5OtaInfo *out) {
    if (!json || !out) {
        return false;
    }
    size_t len = strlen(json);
    if (!wp5_json_validate(json, len) || !wp5_json_is_object(json, len)) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->active_slot = -1;
    out->target_slot = -1;

    const char *v = NULL;
    size_t vl = 0;
    int64_t n = 0;
    if (!wp5_json_obj_get(json, len, "partitioned", &v, &vl) ||
        !wp5_json_parse_bool(v, vl, &out->partitioned)) {
        return false;
    }
    if (!wp5_json_obj_get(json, len, "tbyb_pending", &v, &vl) ||
        !wp5_json_parse_bool(v, vl, &out->tbyb_pending)) {
        return false;
    }
    if (wp5_json_obj_get(json, len, "active_slot", &v, &vl) && wp5_json_parse_int64(v, vl, &n)) {
        out->active_slot = (int)n;
    }
    if (wp5_json_obj_get(json, len, "target_slot", &v, &vl) && wp5_json_parse_int64(v, vl, &n)) {
        out->target_slot = (int)n;
    }
    if (wp5_json_obj_get(json, len, "slot_size", &v, &vl) && wp5_json_parse_int64(v, vl, &n) && n >= 0) {
        out->slot_size = (uint32_t)n;
    }
    if (wp5_json_obj_get(json, len, "product_id", &v, &vl) && wp5_json_parse_int64(v, vl, &n) && n >= 0 && n <= 255) {
        out->product_id = (uint8_t)n;
    }
    if (wp5_json_obj_get(json, len, "written_pages", &v, &vl) && wp5_json_parse_int64(v, vl, &n) && n >= 0) {
        out->written_pages = (uint16_t)n;
    }
    if (wp5_json_obj_get(json, len, "total_pages", &v, &vl) && wp5_json_parse_int64(v, vl, &n) && n >= 0) {
        out->total_pages = (uint16_t)n;
    }
    if (wp5_json_obj_get(json, len, "ext_caps", &v, &vl) && wp5_json_parse_int64(v, vl, &n) && n >= 0 && n <= 255) {
        out->ext_caps = (uint8_t)n;
    }
    if (wp5_json_obj_get(json, len, "ota_state", &v, &vl)) {
        char *s = NULL;
        if (wp5_json_parse_string(v, vl, &s)) {
            snprintf(out->ota_state, sizeof(out->ota_state), "%s", s);
            free(s);
        }
    }
    return true;
}

int wp5rpc_firmware_info(const char *socket_path, Wp5OtaInfo *out,
                         char **raw_json_out, Wp5RpcError *err_out) {
    char *res = NULL;
    int rc = wp5rpc_call(socket_path, "firmware.info", "{}", WP5RPC_DEFAULT_TIMEOUT_MS, &res, err_out);
    if (rc != 0) {
        return rc;
    }
    if (out && !wp5rpc_parse_ota_info_json(res, out)) {
        free(res);
        set_err(err_out, "EIO", "Invalid firmware.info response", EIO, false);
        return -EIO;
    }
    if (raw_json_out) {
        *raw_json_out = res;
    } else {
        free(res);
    }
    return 0;
}

int wp5rpc_firmware_ota_begin(const char *socket_path, uint8_t product_id,
                              uint32_t image_size, const char *sha256_hex,
                              bool require_tbyb, Wp5RpcError *err_out) {
    if (!sha256_hex) {
        set_err(err_out, "EINVAL", "Missing sha256_hex", EINVAL, false);
        return -EINVAL;
    }
    Wp5JsonBuf p; wp5_json_init(&p);
    wp5_json_append_cstr(&p, "{\"product_id\":"); wp5_json_append_int(&p, product_id);
    wp5_json_append_cstr(&p, ",\"image_size\":"); wp5_json_append_int(&p, image_size);
    wp5_json_append_cstr(&p, ",\"sha256\":"); wp5_json_append_str(&p, sha256_hex);
    wp5_json_append_cstr(&p, ",\"require_tbyb\":"); wp5_json_append_bool(&p, require_tbyb);
    wp5_json_append_cstr(&p, "}");
    int rc = wp5rpc_call(socket_path, "firmware.ota_begin", p.data, WP5RPC_DEFAULT_TIMEOUT_MS, NULL, err_out);
    wp5_json_free(&p);
    return rc;
}

int wp5rpc_firmware_ota_write_page(const char *socket_path, uint16_t page_index,
                                   const uint8_t *data, size_t len, Wp5RpcError *err_out) {
    if (!data || len == 0u || len > WP5_OTA_PAGE_SIZE) {
        set_err(err_out, "EINVAL", "Invalid OTA page length", EINVAL, false);
        return -EINVAL;
    }
    char *b64 = NULL;
    size_t b64_len = 0;
    if (wp5_base64_encode(data, len, &b64, &b64_len) != 0) {
        set_err(err_out, "ENOMEM", "Base64 encode failed", ENOMEM, false);
        return -ENOMEM;
    }
    Wp5JsonBuf p; wp5_json_init(&p);
    wp5_json_append_cstr(&p, "{\"page_index\":"); wp5_json_append_int(&p, page_index);
    wp5_json_append_cstr(&p, ",\"data_b64\":"); wp5_json_append_str_len(&p, b64, b64_len);
    wp5_json_append_cstr(&p, "}");
    free(b64);
    int rc = wp5rpc_call(socket_path, "firmware.ota_write_page", p.data, WP5RPC_OTA_PAGE_TIMEOUT_MS, NULL, err_out);
    wp5_json_free(&p);
    return rc;
}

int wp5rpc_firmware_ota_verify(const char *socket_path, Wp5RpcError *err_out) {
    return wp5rpc_call(socket_path, "firmware.ota_verify", "{}", WP5RPC_OTA_VERIFY_TIMEOUT_MS, NULL, err_out);
}

int wp5rpc_firmware_ota_apply(const char *socket_path, Wp5RpcError *err_out) {
    return wp5rpc_call(socket_path, "firmware.ota_apply", "{}", WP5RPC_DEFAULT_TIMEOUT_MS, NULL, err_out);
}

int wp5rpc_firmware_ota_commit(const char *socket_path, Wp5OtaInfo *info_out,
                               char **raw_json_out, Wp5RpcError *err_out) {
    char *res = NULL;
    int rc = wp5rpc_call(socket_path, "firmware.ota_commit", "{}", WP5RPC_DEFAULT_TIMEOUT_MS, &res, err_out);
    if (rc != 0) {
        return rc;
    }
    if (info_out) {
        (void)wp5rpc_parse_ota_info_json(res, info_out);
    }
    if (raw_json_out) {
        *raw_json_out = res;
    } else {
        free(res);
    }
    return 0;
}

int wp5rpc_firmware_ota_abort(const char *socket_path, Wp5RpcError *err_out) {
    return wp5rpc_call(socket_path, "firmware.ota_abort", "{}", WP5RPC_DEFAULT_TIMEOUT_MS, NULL, err_out);
}
