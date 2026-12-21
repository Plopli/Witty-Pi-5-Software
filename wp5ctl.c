#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "wp5dst.h"
#include "wp5lib.h"
#include "wp5ops.h"
#include "wp5ota.h"
#include "wp5proto.h"
#include "wp5rpc.h"

#define WP5CTL_EXIT_OK    0
#define WP5CTL_EXIT_ERROR 1
#define WP5CTL_EXIT_USAGE 2

#define WP5CTL_SLOW_TIMEOUT_MS 20000

static const char *const g_admin_ops[] = {
    "sync_conf",
    "save_log",
    "reset_conf",
    "reset_rtc",
    "purge_script",
    "eeprom_wp_on",
    "eeprom_wp_off",
    "format_disk",
    "load_script",
    "print_product_info",
};

static const size_t g_admin_op_count = sizeof(g_admin_ops) / sizeof(g_admin_ops[0]);

typedef struct {
    const char *sock_path;
    int timeout_ms;
    bool has_timeout;
    bool json_mode;
    FILE *out;
    FILE *err;
} CtlOpts;

static int eff_timeout(const CtlOpts *opts, int default_ms) {
    return opts->has_timeout ? opts->timeout_ms : default_ms;
}

#ifdef WP5CTL_TEST_BUILD
int wp5ctl_default_timeout_for_method(const char *method);
#else
static
#endif
int wp5ctl_default_timeout_for_method(const char *method) {
    if (method && (strcmp(method, "log.download") == 0 || strcmp(method, "log.tail") == 0)) {
        return WP5RPC_LOG_DOWNLOAD_TIMEOUT_MS;
    }
    return WP5CTL_SLOW_TIMEOUT_MS;
}

static void print_usage(FILE *fp) {
    fputs(
        "Usage: wp5ctl [global options] <command> [args...]\n"
        "\n"
        "Global options (accepted before or after subcommand):\n"
        "  --socket <path>       Unix socket path (overrides WP5D_SOCKET)\n"
        "  --timeout <ms>        RPC timeout in milliseconds\n"
        "  --json                Output machine-readable JSON\n"
        "  -h, --help            Show this help message\n"
        "  -V, --version         Show version\n"
        "\n"
        "Commands:\n"
        "  ping\n"
        "  status [--fresh]\n"
        "  rtc get\n"
        "  rtc sync {to-rtc|to-sys|network}\n"
        "  alarm get\n"
        "  alarm set {startup|shutdown} <day> <HH:MM:SS|hour min sec>\n"
        "  alarm clear {startup|shutdown|both}\n"
        "  config get [<key>]\n"
        "  config set <key> <value>\n"
        "  dst get\n"
        "  dst disable\n"
        "  dst set preset {cet|wet|eet|us}\n"
        "  dst set custom --offset <1..127> --begin <spec> --end <spec> [--fixed-date]\n"
        "      week spec: M:W:D:HH:MM (W: 0=last, 1..5=nth; D: 0=Sun..6=Sat)\n"
        "      fixed-date spec (--fixed-date): M:DD:HH:MM\n"
        "  schedule list\n"
        "  schedule upload <local-path> [--name <remote-name>] [--activate]\n"
        "  schedule activate <filename>\n"
        "  schedule download <filename> [-o <path>]\n"
        "  schedule delete <filename>\n"
        "  schedule purge\n"
        "  log download [<filename>] [-o <path>]\n"
        "  log live [-o <path>]\n"
        "  log tail [--kb <1..255>] [-o <path>]\n"
        "  log truncate\n"
        "  admin <op>\n"
        "      ops: sync_conf, save_log, reset_conf, reset_rtc, purge_script,\n"
        "           eeprom_wp_on, eeprom_wp_off, format_disk, load_script,\n"
        "           print_product_info\n"
        "  power notify {poweroff|reboot}\n"
        "  firmware status\n"
        "  firmware update <image.bin|image.uf2> [--allow-non-tbyb] [--stage-only] [--no-commit]\n"
        "  firmware commit\n"
        "  firmware abort\n"
        "\n"
        "Exit codes:\n"
        "  0  Success\n"
        "  1  RPC, I/O, or permission error\n"
        "  2  Invalid CLI usage or arguments\n",
        fp);
}

static int emit_rpc_error(const CtlOpts *opts, const Wp5RpcError *err) {
    const char *code = (err && err->code[0]) ? err->code : "EIO";
    const char *msg = (err && err->message[0]) ? err->message : "RPC failed";
    if (opts->json_mode) {
        Wp5JsonBuf jb;
        wp5_json_init(&jb);
        wp5_json_append_cstr(&jb, "{\"ok\":false,\"error\":{\"code\":");
        wp5_json_append_str(&jb, code);
        wp5_json_append_cstr(&jb, ",\"message\":");
        wp5_json_append_str(&jb, msg);
        wp5_json_append_cstr(&jb, "}}");
        if (jb.data) fprintf(opts->err, "%s\n", jb.data);
        wp5_json_free(&jb);
    } else {
        fprintf(opts->err, "[%s] %s\n", code, msg);
    }
    return WP5CTL_EXIT_ERROR;
}

static int emit_local_error(const CtlOpts *opts, const char *code, const char *msg, int exit_code) {
    if (opts->json_mode && exit_code == WP5CTL_EXIT_ERROR) {
        Wp5RpcError e = {0};
        snprintf(e.code, sizeof(e.code), "%s", code);
        snprintf(e.message, sizeof(e.message), "%s", msg);
        return emit_rpc_error(opts, &e);
    }
    fprintf(opts->err, "%s\n", msg);
    return exit_code;
}

static bool parse_int_strict(const char *s, int *out) {
    if (!s || !*s || !out) return false;
    size_t i = 0;
    if (s[0] == '-') i = 1;
    if (s[i] == '\0') return false;
    for (; s[i] != '\0'; ++i) {
        if (!isdigit((unsigned char)s[i])) return false;
    }
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v < INT_MIN || v > INT_MAX) return false;
    *out = (int)v;
    return true;
}

static bool parse_double_strict(const char *s, double *out) {
    if (!s || !*s || !out || isspace((unsigned char)s[0])) return false;
    errno = 0;
    char *end = NULL;
    double v = strtod(s, &end);
    if (errno != 0 || !end || *end != '\0' || !isfinite(v)) return false;
    *out = v;
    return true;
}

static bool parse_hms(const char *s, int *h, int *m, int *sec) {
    int hh = 0, mm = 0, ss = 0;
    char trail = '\0';
    if (!s || sscanf(s, "%d:%d:%d%c", &hh, &mm, &ss, &trail) != 3) return false;
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 59) return false;
    *h = hh; *m = mm; *sec = ss;
    return true;
}

static bool parse_dst_spec_str(const char *s, bool fixed, Wp5DstTimeSpec *out) {
    memset(out, 0, sizeof(*out));
    char trail = '\0';
    int mon = 0, week = 0, wday = 0, date = 0, hh = 0, mm = 0;
    if (fixed) {
        if (sscanf(s, "%d:%d:%d:%d%c", &mon, &date, &hh, &mm, &trail) != 4) return false;
        if (mon < 1 || mon > 12 || date < 1 || date > 31 || hh < 0 || hh > 23 || mm < 0 || mm > 59) return false;
        out->month = (uint8_t)mon;
        out->date = (uint8_t)date;
        out->hour = (uint8_t)hh;
        out->minute = (uint8_t)mm;
    } else {
        if (sscanf(s, "%d:%d:%d:%d:%d%c", &mon, &week, &wday, &hh, &mm, &trail) != 5) return false;
        if (mon < 1 || mon > 12 || week < 0 || week > 5 || wday < 0 || wday > 6 ||
            hh < 0 || hh > 23 || mm < 0 || mm > 59) return false;
        out->month = (uint8_t)mon;
        out->week = (uint8_t)week;
        out->weekday = (uint8_t)wday;
        out->hour = (uint8_t)hh;
        out->minute = (uint8_t)mm;
    }
    return true;
}

static bool is_valid_admin_op(const char *op) {
    if (!op || !*op) return false;
    for (size_t i = 0; i < g_admin_op_count; ++i) {
        if (strcmp(op, g_admin_ops[i]) == 0) return true;
    }
    return false;
}

static const char *json_str_or(const char *obj, size_t len, const char *key, const char *fallback, char **owned) {
    const char *v = NULL; size_t vl = 0;
    *owned = NULL;
    if (wp5_json_obj_get(obj, len, key, &v, &vl) && wp5_json_parse_string(v, vl, owned)) {
        return *owned;
    }
    return fallback;
}

static bool json_bool_or(const char *obj, size_t len, const char *key, bool fallback) {
    const char *v = NULL; size_t vl = 0; bool b = fallback;
    if (wp5_json_obj_get(obj, len, key, &v, &vl)) (void)wp5_json_parse_bool(v, vl, &b);
    return b;
}

static int64_t json_i64_or(const char *obj, size_t len, const char *key, int64_t fallback) {
    const char *v = NULL; size_t vl = 0; int64_t n = fallback;
    if (wp5_json_obj_get(obj, len, key, &v, &vl)) (void)wp5_json_parse_int64(v, vl, &n);
    return n;
}

static double json_dbl_or(const char *obj, size_t len, const char *key, double fallback) {
    const char *v = NULL; size_t vl = 0; double d = fallback;
    if (wp5_json_obj_get(obj, len, key, &v, &vl)) (void)wp5_json_parse_double(v, vl, &d);
    return d;
}

static void print_datetime_human(FILE *fp, const char *obj, size_t len) {
    fprintf(fp, "%04lld-%02lld-%02lld %02lld:%02lld:%02lld",
            (long long)json_i64_or(obj, len, "year", 0),
            (long long)json_i64_or(obj, len, "month", 0),
            (long long)json_i64_or(obj, len, "day", 0),
            (long long)json_i64_or(obj, len, "hour", 0),
            (long long)json_i64_or(obj, len, "minute", 0),
            (long long)json_i64_or(obj, len, "second", 0));
}

static void print_alarm_human(FILE *fp, const char *label, const char *obj, size_t len) {
    if (!json_bool_or(obj, len, "valid", false)) {
        fprintf(fp, "%s: unset\n", label);
        return;
    }
    fprintf(fp, "%s: day %02lld %02lld:%02lld:%02lld\n", label,
            (long long)json_i64_or(obj, len, "day", 0),
            (long long)json_i64_or(obj, len, "hour", 0),
            (long long)json_i64_or(obj, len, "minute", 0),
            (long long)json_i64_or(obj, len, "second", 0));
}

static void print_dst_spec_human(FILE *fp, const char *obj, size_t len, bool fixed) {
    if (fixed) {
        fprintf(fp, "M%lld D%lld %02lld:%02lld",
                (long long)json_i64_or(obj, len, "month", 0),
                (long long)json_i64_or(obj, len, "date", 0),
                (long long)json_i64_or(obj, len, "hour", 0),
                (long long)json_i64_or(obj, len, "minute", 0));
    } else {
        fprintf(fp, "M%lld W%lld D%lld %02lld:%02lld",
                (long long)json_i64_or(obj, len, "month", 0),
                (long long)json_i64_or(obj, len, "week", 0),
                (long long)json_i64_or(obj, len, "weekday", 0),
                (long long)json_i64_or(obj, len, "hour", 0),
                (long long)json_i64_or(obj, len, "minute", 0));
    }
}

static int read_local_file(const char *path, uint8_t **data_out, size_t *len_out, char *err_buf, size_t err_sz) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        snprintf(err_buf, err_sz, "Failed to open '%s': %s", path, strerror(errno));
        return -errno;
    }
    size_t cap = 1024;
    size_t len = 0;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) {
        fclose(fp);
        snprintf(err_buf, err_sz, "Out of memory");
        return -ENOMEM;
    }
    for (;;) {
        if (len >= WP5_OPS_MAX_UPLOAD_BYTES) {
            uint8_t extra = 0;
            if (fread(&extra, 1, 1, fp) > 0) {
                free(buf);
                fclose(fp);
                snprintf(err_buf, err_sz, "File '%s' exceeds maximum upload size (%d bytes)", path, WP5_OPS_MAX_UPLOAD_BYTES);
                return -EMSGSIZE;
            }
            break;
        }
        size_t avail = WP5_OPS_MAX_UPLOAD_BYTES - len;
        if (len + avail > cap) {
            size_t ncap = WP5_OPS_MAX_UPLOAD_BYTES;
            uint8_t *nb = (uint8_t *)realloc(buf, ncap);
            if (!nb) {
                free(buf);
                fclose(fp);
                snprintf(err_buf, err_sz, "Out of memory");
                return -ENOMEM;
            }
            buf = nb;
            cap = ncap;
        }
        size_t n = fread(buf + len, 1, avail, fp);
        len += n;
        if (n == 0) {
            if (ferror(fp)) {
                free(buf);
                fclose(fp);
                snprintf(err_buf, err_sz, "Error reading '%s'", path);
                return -EIO;
            }
            break;
        }
    }
    fclose(fp);
    *data_out = buf;
    *len_out = len;
    return 0;
}

static int write_output_bytes(const CtlOpts *opts, const char *out_path, const uint8_t *data, size_t len) {
    if (!out_path || strcmp(out_path, "-") == 0) {
        if (len > 0 && fwrite(data, 1, len, opts->out) != len) {
            return emit_local_error(opts, "EIO", "Failed writing output", WP5CTL_EXIT_ERROR);
        }
        fflush(opts->out);
        return WP5CTL_EXIT_OK;
    }
    FILE *fp = fopen(out_path, "wb");
    if (!fp) {
        char msg[256];
        snprintf(msg, sizeof(msg), "Failed to open '%s' for writing: %s", out_path, strerror(errno));
        return emit_local_error(opts, "EIO", msg, WP5CTL_EXIT_ERROR);
    }
    bool ok = (len == 0) || (fwrite(data, 1, len, fp) == len);
    if (fclose(fp) != 0) ok = false;
    if (!ok) {
        char msg[256];
        snprintf(msg, sizeof(msg), "Failed writing '%s'", out_path);
        return emit_local_error(opts, "EIO", msg, WP5CTL_EXIT_ERROR);
    }
    return WP5CTL_EXIT_OK;
}

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static int cmd_ping(const CtlOpts *opts, int argc, char **argv) {
    if (argc != 0) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl ping", WP5CTL_EXIT_USAGE);
    (void)argv;
    char *res = NULL;
    Wp5RpcError err;
    if (wp5rpc_call(opts->sock_path, "daemon.ping", "{}", eff_timeout(opts, WP5RPC_DEFAULT_TIMEOUT_MS), &res, &err) != 0) {
        return emit_rpc_error(opts, &err);
    }
    if (opts->json_mode) {
        fprintf(opts->out, "%s\n", res);
    } else {
        size_t rlen = strlen(res);
        char *ver = NULL, *model = NULL, *fw = NULL;
        fprintf(opts->out, "wp5d v%s (pid %lld) connected=%s model=%s fw=%s ntp_synced=%s",
                json_str_or(res, rlen, "version", "?", &ver),
                (long long)json_i64_or(res, rlen, "pid", 0),
                json_bool_or(res, rlen, "connected", false) ? "true" : "false",
                json_str_or(res, rlen, "model", "Unknown", &model),
                json_str_or(res, rlen, "fw_version", "n/a", &fw),
                json_bool_or(res, rlen, "ntp_synced", false) ? "true" : "false");
        const char *sv = NULL; size_t svl = 0;
        if (wp5_json_obj_get(res, rlen, "last_rtc_sync_epoch", &sv, &svl) && !wp5_json_is_null(sv, svl)) {
            int64_t ep = 0;
            if (wp5_json_parse_int64(sv, svl, &ep)) {
                fprintf(opts->out, " last_rtc_sync=%lld", (long long)ep);
            }
        }
        fputc('\n', opts->out);
        free(ver); free(model); free(fw);
    }
    free(res);
    return WP5CTL_EXIT_OK;
}

static int cmd_status(const CtlOpts *opts, int argc, char **argv) {
    bool fresh = false;
    for (int i = 0; i < argc; ++i) {
        if (strcmp(argv[i], "--fresh") == 0) fresh = true;
        else return emit_local_error(opts, "EINVAL", "Usage: wp5ctl status [--fresh]", WP5CTL_EXIT_USAGE);
    }
    char *res = NULL;
    Wp5RpcError err;
    if (wp5rpc_call(opts->sock_path, "status.get", fresh ? "{\"fresh\":true}" : "{}",
                    eff_timeout(opts, WP5RPC_DEFAULT_TIMEOUT_MS), &res, &err) != 0) {
        return emit_rpc_error(opts, &err);
    }
    if (opts->json_mode) {
        fprintf(opts->out, "%s\n", res);
    } else {
        size_t rlen = strlen(res);
        char *model = NULL, *fw = NULL, *su = NULL, *sd = NULL;
        fprintf(opts->out, "Model: %s (fw %s)\n",
                json_str_or(res, rlen, "model", "Unknown", &model),
                json_str_or(res, rlen, "fw_version", "n/a", &fw));
        fprintf(opts->out, "Temperature: %.3f C\n", json_dbl_or(res, rlen, "temperature_c", 0.0));
        fprintf(opts->out, "Power: mode=%lld Vusb=%.3fV Vin=%.3fV Vout=%.3fV Iout=%.3fA\n",
                (long long)json_i64_or(res, rlen, "power_mode", -1),
                json_dbl_or(res, rlen, "vusb_v", 0.0),
                json_dbl_or(res, rlen, "vin_v", 0.0),
                json_dbl_or(res, rlen, "vout_v", 0.0),
                json_dbl_or(res, rlen, "iout_a", 0.0));
        fprintf(opts->out, "Startup reason: %s\n", json_str_or(res, rlen, "startup_reason", "Unknown", &su));
        fprintf(opts->out, "Shutdown reason: %s\n", json_str_or(res, rlen, "shutdown_reason", "Unknown", &sd));
        fprintf(opts->out, "Schedule active: %s\n", json_bool_or(res, rlen, "script_in_use", false) ? "yes" : "no");
        const char *tv = NULL; size_t tvl = 0;
        if (wp5_json_obj_get(res, rlen, "rtc_time", &tv, &tvl) && wp5_json_is_object(tv, tvl)) {
            fputs("RTC: ", opts->out);
            print_datetime_human(opts->out, tv, tvl);
            fprintf(opts->out, " (%s)\n", json_bool_or(res, rlen, "rtc_valid", false) ? "valid" : "invalid");
        }
        const char *av = NULL; size_t avl = 0;
        if (wp5_json_obj_get(res, rlen, "startup_alarm", &av, &avl)) {
            print_alarm_human(opts->out, "Startup alarm", av, avl);
        }
        if (wp5_json_obj_get(res, rlen, "shutdown_alarm", &av, &avl)) {
            print_alarm_human(opts->out, "Shutdown alarm", av, avl);
        }
        const char *ev = NULL; size_t evl = 0;
        if (wp5_json_obj_get(res, rlen, "ext_telemetry", &ev, &evl) && wp5_json_is_object(ev, evl)) {
            fprintf(opts->out, "Telemetry: 3v3=%s hw_wdt_reboot=%s vin_recoverable=%s usb_msc=%s failovers=%lld wdt_resets=%lld\n",
                    json_bool_or(ev, evl, "rpi_3v3_present", false) ? "on" : "off",
                    json_bool_or(ev, evl, "hw_watchdog_reboot", false) ? "yes" : "no",
                    json_bool_or(ev, evl, "vin_recoverable", false) ? "yes" : "no",
                    json_bool_or(ev, evl, "usb_msc_mounted", false) ? "yes" : "no",
                    (long long)json_i64_or(ev, evl, "failover_count", 0),
                    (long long)json_i64_or(ev, evl, "watchdog_resets", 0));
        }
        free(model); free(fw); free(su); free(sd);
    }
    free(res);
    return WP5CTL_EXIT_OK;
}

static int cmd_rtc(const CtlOpts *opts, int argc, char **argv) {
    if (argc < 1) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl rtc {get|sync <to-rtc|to-sys|network>}", WP5CTL_EXIT_USAGE);
    Wp5RpcError err;
    char *res = NULL;
    if (strcmp(argv[0], "get") == 0) {
        if (argc != 1) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl rtc get", WP5CTL_EXIT_USAGE);
        if (wp5rpc_call(opts->sock_path, "rtc.get", "{}", eff_timeout(opts, WP5RPC_DEFAULT_TIMEOUT_MS), &res, &err) != 0) {
            return emit_rpc_error(opts, &err);
        }
        if (opts->json_mode) {
            fprintf(opts->out, "%s\n", res);
        } else {
            size_t rlen = strlen(res);
            const char *tv = NULL; size_t tvl = 0;
            if (wp5_json_obj_get(res, rlen, "rtc_time", &tv, &tvl)) {
                print_datetime_human(opts->out, tv, tvl);
                fprintf(opts->out, " (%s)\n", json_bool_or(res, rlen, "valid", false) ? "valid" : "invalid");
            }
        }
        free(res);
        return WP5CTL_EXIT_OK;
    }
    if (strcmp(argv[0], "sync") == 0) {
        if (argc != 2 || (strcmp(argv[1], "to-rtc") != 0 && strcmp(argv[1], "to-sys") != 0 && strcmp(argv[1], "network") != 0)) {
            return emit_local_error(opts, "EINVAL", "Usage: wp5ctl rtc sync {to-rtc|to-sys|network}", WP5CTL_EXIT_USAGE);
        }
        Wp5JsonBuf p; wp5_json_init(&p);
        wp5_json_append_cstr(&p, "{\"direction\":"); wp5_json_append_str(&p, argv[1]); wp5_json_append_cstr(&p, "}");
        int rc = wp5rpc_call(opts->sock_path, "rtc.sync", p.data, eff_timeout(opts, WP5CTL_SLOW_TIMEOUT_MS), &res, &err);
        wp5_json_free(&p);
        if (rc != 0) return emit_rpc_error(opts, &err);
        if (opts->json_mode) fprintf(opts->out, "%s\n", res);
        else fprintf(opts->out, "RTC sync (%s) succeeded.\n", argv[1]);
        free(res);
        return WP5CTL_EXIT_OK;
    }
    return emit_local_error(opts, "EINVAL", "Usage: wp5ctl rtc {get|sync <to-rtc|to-sys|network>}", WP5CTL_EXIT_USAGE);
}

static int cmd_alarm(const CtlOpts *opts, int argc, char **argv) {
    if (argc < 1) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl alarm {get|set|clear} ...", WP5CTL_EXIT_USAGE);
    Wp5RpcError err;
    char *res = NULL;
    if (strcmp(argv[0], "get") == 0) {
        if (argc != 1) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl alarm get", WP5CTL_EXIT_USAGE);
        if (wp5rpc_call(opts->sock_path, "alarm.get", "{}", eff_timeout(opts, WP5RPC_DEFAULT_TIMEOUT_MS), &res, &err) != 0) {
            return emit_rpc_error(opts, &err);
        }
        if (opts->json_mode) {
            fprintf(opts->out, "%s\n", res);
        } else {
            size_t rlen = strlen(res);
            const char *av = NULL; size_t avl = 0;
            if (wp5_json_obj_get(res, rlen, "startup", &av, &avl)) print_alarm_human(opts->out, "startup", av, avl);
            if (wp5_json_obj_get(res, rlen, "shutdown", &av, &avl)) print_alarm_human(opts->out, "shutdown", av, avl);
        }
        free(res);
        return WP5CTL_EXIT_OK;
    }
    if (strcmp(argv[0], "set") == 0) {
        if (argc != 4 && argc != 6) {
            return emit_local_error(opts, "EINVAL", "Usage: wp5ctl alarm set {startup|shutdown} <day> <HH:MM:SS|hour min sec>", WP5CTL_EXIT_USAGE);
        }
        const char *which = argv[1];
        if (strcmp(which, "startup") != 0 && strcmp(which, "shutdown") != 0) {
            return emit_local_error(opts, "EINVAL", "Alarm target must be 'startup' or 'shutdown'", WP5CTL_EXIT_USAGE);
        }
        int day = 0, hour = 0, min = 0, sec = 0;
        if (!parse_int_strict(argv[2], &day) || day < 1 || day > 31) {
            return emit_local_error(opts, "EINVAL", "Alarm day must be 1..31", WP5CTL_EXIT_USAGE);
        }
        if (argc == 4) {
            if (!parse_hms(argv[3], &hour, &min, &sec)) {
                return emit_local_error(opts, "EINVAL", "Alarm time must be HH:MM:SS", WP5CTL_EXIT_USAGE);
            }
        } else {
            if (!parse_int_strict(argv[3], &hour) || !parse_int_strict(argv[4], &min) || !parse_int_strict(argv[5], &sec) ||
                hour < 0 || hour > 23 || min < 0 || min > 59 || sec < 0 || sec > 59) {
                return emit_local_error(opts, "EINVAL", "Invalid hour/min/sec values", WP5CTL_EXIT_USAGE);
            }
        }
        Wp5JsonBuf p; wp5_json_init(&p);
        wp5_json_append_cstr(&p, "{\"which\":"); wp5_json_append_str(&p, which);
        wp5_json_append_cstr(&p, ",\"day\":"); wp5_json_append_int(&p, day);
        wp5_json_append_cstr(&p, ",\"hour\":"); wp5_json_append_int(&p, hour);
        wp5_json_append_cstr(&p, ",\"minute\":"); wp5_json_append_int(&p, min);
        wp5_json_append_cstr(&p, ",\"second\":"); wp5_json_append_int(&p, sec);
        wp5_json_append_cstr(&p, "}");
        int rc = wp5rpc_call(opts->sock_path, "alarm.set", p.data, eff_timeout(opts, WP5RPC_DEFAULT_TIMEOUT_MS), &res, &err);
        wp5_json_free(&p);
        if (rc != 0) return emit_rpc_error(opts, &err);
        if (opts->json_mode) fprintf(opts->out, "%s\n", res);
        else fprintf(opts->out, "Set %s alarm to day %02d %02d:%02d:%02d.\n", which, day, hour, min, sec);
        free(res);
        return WP5CTL_EXIT_OK;
    }
    if (strcmp(argv[0], "clear") == 0) {
        if (argc != 2 || (strcmp(argv[1], "startup") != 0 && strcmp(argv[1], "shutdown") != 0 && strcmp(argv[1], "both") != 0)) {
            return emit_local_error(opts, "EINVAL", "Usage: wp5ctl alarm clear {startup|shutdown|both}", WP5CTL_EXIT_USAGE);
        }
        Wp5JsonBuf p; wp5_json_init(&p);
        wp5_json_append_cstr(&p, "{\"which\":"); wp5_json_append_str(&p, argv[1]); wp5_json_append_cstr(&p, "}");
        int rc = wp5rpc_call(opts->sock_path, "alarm.clear", p.data, eff_timeout(opts, WP5RPC_DEFAULT_TIMEOUT_MS), &res, &err);
        wp5_json_free(&p);
        if (rc != 0) return emit_rpc_error(opts, &err);
        if (opts->json_mode) fprintf(opts->out, "%s\n", res);
        else fprintf(opts->out, "Cleared %s alarm.\n", argv[1]);
        free(res);
        return WP5CTL_EXIT_OK;
    }
    return emit_local_error(opts, "EINVAL", "Usage: wp5ctl alarm {get|set|clear} ...", WP5CTL_EXIT_USAGE);
}

static int cmd_config(const CtlOpts *opts, int argc, char **argv) {
    if (argc < 1) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl config {get [<key>]|set <key> <value>}", WP5CTL_EXIT_USAGE);
    Wp5RpcError err;
    char *res = NULL;
    if (strcmp(argv[0], "get") == 0) {
        if (argc > 2) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl config get [<key>]", WP5CTL_EXIT_USAGE);
        Wp5JsonBuf p; wp5_json_init(&p);
        if (argc == 2) {
            wp5_json_append_cstr(&p, "{\"key\":"); wp5_json_append_str(&p, argv[1]); wp5_json_append_cstr(&p, "}");
        } else {
            wp5_json_append_cstr(&p, "{}");
        }
        int rc = wp5rpc_call(opts->sock_path, "config.get", p.data, eff_timeout(opts, WP5RPC_DEFAULT_TIMEOUT_MS), &res, &err);
        wp5_json_free(&p);
        if (rc != 0) return emit_rpc_error(opts, &err);
        if (opts->json_mode) {
            fprintf(opts->out, "%s\n", res);
        } else if (argc == 2) {
            const char *vv = NULL; size_t vvl = 0;
            if (wp5_json_obj_get(res, strlen(res), "value", &vv, &vvl)) {
                fprintf(opts->out, "%s=%.*s\n", argv[1], (int)vvl, vv);
            }
        } else {
            size_t rlen = strlen(res);
            for (size_t i = 0; i < wp5_config_key_count(); ++i) {
                const Wp5ConfigKeySpec *spec = wp5_config_key_at(i);
                const char *vv = NULL; size_t vvl = 0;
                if (wp5_json_obj_get(res, rlen, spec->key, &vv, &vvl)) {
                    fprintf(opts->out, "%s=%.*s\n", spec->key, (int)vvl, vv);
                }
            }
        }
        free(res);
        return WP5CTL_EXIT_OK;
    }
    if (strcmp(argv[0], "set") == 0) {
        if (argc != 3) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl config set <key> <value>", WP5CTL_EXIT_USAGE);
        const char *key = argv[1];
        const char *val_str = argv[2];
        const Wp5ConfigKeySpec *spec = wp5_config_find_key(key);
        Wp5JsonBuf p; wp5_json_init(&p);
        wp5_json_append_cstr(&p, "{\"key\":"); wp5_json_append_str(&p, key);
        wp5_json_append_cstr(&p, ",\"value\":");
        if (spec && spec->type == WP5_CFG_FLOAT) {
            double dv = 0.0;
            if (!parse_double_strict(val_str, &dv)) {
                wp5_json_free(&p);
                return emit_local_error(opts, "EINVAL", "Value must be a valid number", WP5CTL_EXIT_USAGE);
            }
            wp5_json_append_double(&p, dv, 1);
        } else {
            int iv = 0;
            if (!parse_int_strict(val_str, &iv)) {
                double dv = 0.0;
                if (!spec && parse_double_strict(val_str, &dv)) {
                    wp5_json_append_double(&p, dv, 1);
                } else {
                    wp5_json_free(&p);
                    return emit_local_error(opts, "EINVAL", "Value must be a valid integer", WP5CTL_EXIT_USAGE);
                }
            } else {
                wp5_json_append_int(&p, iv);
            }
        }
        wp5_json_append_cstr(&p, "}");
        int rc = wp5rpc_call(opts->sock_path, "config.set", p.data, eff_timeout(opts, WP5RPC_DEFAULT_TIMEOUT_MS), &res, &err);
        wp5_json_free(&p);
        if (rc != 0) return emit_rpc_error(opts, &err);
        if (opts->json_mode) fprintf(opts->out, "%s\n", res);
        else fprintf(opts->out, "%s=%s\n", key, val_str);
        free(res);
        return WP5CTL_EXIT_OK;
    }
    return emit_local_error(opts, "EINVAL", "Usage: wp5ctl config {get [<key>]|set <key> <value>}", WP5CTL_EXIT_USAGE);
}

static void append_dst_spec_json(Wp5JsonBuf *p, const Wp5DstTimeSpec *s, bool fixed) {
    wp5_json_append_cstr(p, "{\"month\":"); wp5_json_append_int(p, s->month);
    if (fixed) {
        wp5_json_append_cstr(p, ",\"date\":"); wp5_json_append_int(p, s->date);
    } else {
        wp5_json_append_cstr(p, ",\"week\":"); wp5_json_append_int(p, s->week);
        wp5_json_append_cstr(p, ",\"weekday\":"); wp5_json_append_int(p, s->weekday);
    }
    wp5_json_append_cstr(p, ",\"hour\":"); wp5_json_append_int(p, s->hour);
    wp5_json_append_cstr(p, ",\"minute\":"); wp5_json_append_int(p, s->minute);
    wp5_json_append_cstr(p, "}");
}

static int cmd_dst(const CtlOpts *opts, int argc, char **argv) {
    if (argc < 1) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl dst {get|disable|set preset ...|set custom ...}", WP5CTL_EXIT_USAGE);
    Wp5RpcError err;
    char *res = NULL;
    if (strcmp(argv[0], "get") == 0) {
        if (argc != 1) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl dst get", WP5CTL_EXIT_USAGE);
        if (wp5rpc_call(opts->sock_path, "dst.get", "{}", eff_timeout(opts, WP5RPC_DEFAULT_TIMEOUT_MS), &res, &err) != 0) {
            return emit_rpc_error(opts, &err);
        }
        if (opts->json_mode) {
            fprintf(opts->out, "%s\n", res);
        } else {
            size_t rlen = strlen(res);
            bool enabled = json_bool_or(res, rlen, "enabled", false);
            bool fixed = json_bool_or(res, rlen, "fixed_date", false);
            fprintf(opts->out, "DST: %s (offset=%lld min, fixed_date=%s, applied=%s)\n",
                    enabled ? "enabled" : "disabled",
                    (long long)json_i64_or(res, rlen, "offset_minutes", 0),
                    fixed ? "true" : "false",
                    json_bool_or(res, rlen, "applied", false) ? "true" : "false");
            if (enabled) {
                const char *v = NULL; size_t vl = 0;
                if (wp5_json_obj_get(res, rlen, "begin", &v, &vl)) {
                    fputs("  begin: ", opts->out);
                    print_dst_spec_human(opts->out, v, vl, fixed);
                    fputc('\n', opts->out);
                }
                if (wp5_json_obj_get(res, rlen, "end", &v, &vl)) {
                    fputs("  end:   ", opts->out);
                    print_dst_spec_human(opts->out, v, vl, fixed);
                    fputc('\n', opts->out);
                }
            }
        }
        free(res);
        return WP5CTL_EXIT_OK;
    }
    if (strcmp(argv[0], "disable") == 0) {
        if (argc != 1) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl dst disable", WP5CTL_EXIT_USAGE);
        if (wp5rpc_call(opts->sock_path, "dst.disable", "{}", eff_timeout(opts, WP5RPC_DEFAULT_TIMEOUT_MS), &res, &err) != 0) {
            return emit_rpc_error(opts, &err);
        }
        if (opts->json_mode) fprintf(opts->out, "%s\n", res);
        else fputs("DST disabled.\n", opts->out);
        free(res);
        return WP5CTL_EXIT_OK;
    }
    if (strcmp(argv[0], "set") == 0 && argc >= 2) {
        if (strcmp(argv[1], "preset") == 0) {
            if (argc != 3 || (strcasecmp(argv[2], "cet") != 0 && strcasecmp(argv[2], "wet") != 0 &&
                              strcasecmp(argv[2], "eet") != 0 && strcasecmp(argv[2], "us") != 0)) {
                return emit_local_error(opts, "EINVAL", "Usage: wp5ctl dst set preset {cet|wet|eet|us}", WP5CTL_EXIT_USAGE);
            }
            Wp5JsonBuf p; wp5_json_init(&p);
            wp5_json_append_cstr(&p, "{\"preset\":"); wp5_json_append_str(&p, argv[2]); wp5_json_append_cstr(&p, "}");
            int rc = wp5rpc_call(opts->sock_path, "dst.set", p.data, eff_timeout(opts, WP5CTL_SLOW_TIMEOUT_MS), &res, &err);
            wp5_json_free(&p);
            if (rc != 0) return emit_rpc_error(opts, &err);
            if (opts->json_mode) fprintf(opts->out, "%s\n", res);
            else fprintf(opts->out, "DST preset '%s' applied.\n", argv[2]);
            free(res);
            return WP5CTL_EXIT_OK;
        }
        if (strcmp(argv[1], "custom") == 0) {
            int offset = 0;
            bool has_offset = false, fixed = false;
            const char *begin_str = NULL, *end_str = NULL;
            for (int i = 2; i < argc; ++i) {
                if (strcmp(argv[i], "--offset") == 0 && i + 1 < argc) {
                    if (!parse_int_strict(argv[++i], &offset) || offset < 1 || offset > 127) {
                        return emit_local_error(opts, "EINVAL", "DST --offset must be 1..127", WP5CTL_EXIT_USAGE);
                    }
                    has_offset = true;
                } else if (strcmp(argv[i], "--begin") == 0 && i + 1 < argc) {
                    begin_str = argv[++i];
                } else if (strcmp(argv[i], "--end") == 0 && i + 1 < argc) {
                    end_str = argv[++i];
                } else if (strcmp(argv[i], "--fixed-date") == 0) {
                    fixed = true;
                } else {
                    return emit_local_error(opts, "EINVAL", "Usage: wp5ctl dst set custom --offset <1..127> --begin <spec> --end <spec> [--fixed-date]", WP5CTL_EXIT_USAGE);
                }
            }
            if (!has_offset || !begin_str || !end_str) {
                return emit_local_error(opts, "EINVAL", "Missing --offset, --begin, or --end", WP5CTL_EXIT_USAGE);
            }
            Wp5DstRule rule = {0};
            rule.offset_minutes = (uint8_t)offset;
            rule.fixed_date = fixed;
            if (!parse_dst_spec_str(begin_str, fixed, &rule.begin) ||
                !parse_dst_spec_str(end_str, fixed, &rule.end) ||
                !wp5_dst_rule_valid(&rule)) {
                return emit_local_error(opts, "EINVAL", "Invalid DST rule specification", WP5CTL_EXIT_USAGE);
            }
            Wp5JsonBuf p; wp5_json_init(&p);
            wp5_json_append_cstr(&p, "{\"offset_minutes\":"); wp5_json_append_int(&p, rule.offset_minutes);
            wp5_json_append_cstr(&p, ",\"fixed_date\":"); wp5_json_append_bool(&p, rule.fixed_date);
            wp5_json_append_cstr(&p, ",\"begin\":"); append_dst_spec_json(&p, &rule.begin, fixed);
            wp5_json_append_cstr(&p, ",\"end\":"); append_dst_spec_json(&p, &rule.end, fixed);
            wp5_json_append_cstr(&p, "}");
            int rc = wp5rpc_call(opts->sock_path, "dst.set", p.data, eff_timeout(opts, WP5CTL_SLOW_TIMEOUT_MS), &res, &err);
            wp5_json_free(&p);
            if (rc != 0) return emit_rpc_error(opts, &err);
            if (opts->json_mode) fprintf(opts->out, "%s\n", res);
            else fputs("Custom DST rule applied.\n", opts->out);
            free(res);
            return WP5CTL_EXIT_OK;
        }
    }
    return emit_local_error(opts, "EINVAL", "Usage: wp5ctl dst {get|disable|set preset ...|set custom ...}", WP5CTL_EXIT_USAGE);
}

static int cmd_download_params(const CtlOpts *opts, const char *method,
                               const char *params_json, const char *out_path) {
    char *res = NULL;
    Wp5RpcError err;
    int default_tmo = wp5ctl_default_timeout_for_method(method);
    int rc = wp5rpc_call(opts->sock_path, method, params_json ? params_json : "{}",
                         eff_timeout(opts, default_tmo), &res, &err);
    if (rc != 0) return emit_rpc_error(opts, &err);

    if (opts->json_mode && (!out_path || strcmp(out_path, "-") == 0)) {
        fprintf(opts->out, "%s\n", res);
        free(res);
        return WP5CTL_EXIT_OK;
    }

    const char *bv = NULL; size_t bvl = 0;
    char *b64 = NULL;
    if (!wp5_json_obj_get(res, strlen(res), "content_base64", &bv, &bvl) ||
        !wp5_json_parse_string(bv, bvl, &b64)) {
        free(res);
        return emit_local_error(opts, "EIO", "Missing content_base64 in response", WP5CTL_EXIT_ERROR);
    }
    uint8_t *raw = NULL; size_t raw_len = 0;
    if (wp5_base64_decode(b64, strlen(b64), &raw, &raw_len) != 0) {
        free(b64);
        free(res);
        return emit_local_error(opts, "EIO", "Invalid base64 payload in response", WP5CTL_EXIT_ERROR);
    }
    free(b64);

    int wrc = write_output_bytes(opts, out_path, raw, raw_len);
    free(raw);
    if (wrc == WP5CTL_EXIT_OK && opts->json_mode && out_path) {
        fprintf(opts->out, "%s\n", res);
    }
    free(res);
    return wrc;
}

static int cmd_download_common(const CtlOpts *opts, const char *method, const char *filename, const char *out_path) {
    Wp5JsonBuf p; wp5_json_init(&p);
    if (filename && *filename) {
        wp5_json_append_cstr(&p, "{\"filename\":"); wp5_json_append_str(&p, filename); wp5_json_append_cstr(&p, "}");
    } else {
        wp5_json_append_cstr(&p, "{}");
    }
    int rc = cmd_download_params(opts, method, p.data, out_path);
    wp5_json_free(&p);
    return rc;
}

static int cmd_schedule(const CtlOpts *opts, int argc, char **argv) {
    if (argc < 1) {
        return emit_local_error(opts, "EINVAL", "Usage: wp5ctl schedule {list|upload|activate|download|delete|purge} ...", WP5CTL_EXIT_USAGE);
    }
    Wp5RpcError err;
    char *res = NULL;
    if (strcmp(argv[0], "list") == 0) {
        if (argc != 1) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl schedule list", WP5CTL_EXIT_USAGE);
        if (wp5rpc_call(opts->sock_path, "schedule.list", "{}", eff_timeout(opts, WP5CTL_SLOW_TIMEOUT_MS), &res, &err) != 0) {
            return emit_rpc_error(opts, &err);
        }
        if (opts->json_mode) {
            fprintf(opts->out, "%s\n", res);
        } else {
            const char *arr = NULL; size_t alen = 0;
            if (wp5_json_obj_get(res, strlen(res), "files", &arr, &alen)) {
                size_t cur = 0;
                const char *el = NULL; size_t ellen = 0;
                while (wp5_json_array_next(arr, alen, &cur, &el, &ellen)) {
                    char *name = NULL;
                    if (wp5_json_parse_string(el, ellen, &name)) {
                        fprintf(opts->out, "%s\n", name);
                        free(name);
                    }
                }
            }
        }
        free(res);
        return WP5CTL_EXIT_OK;
    }
    if (strcmp(argv[0], "upload") == 0) {
        if (argc < 2) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl schedule upload <local-path> [--name <remote-name>] [--activate]", WP5CTL_EXIT_USAGE);
        const char *local_path = argv[1];
        const char *remote_name = NULL;
        bool activate = false;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) remote_name = argv[++i];
            else if (strcmp(argv[i], "--activate") == 0) activate = true;
            else return emit_local_error(opts, "EINVAL", "Usage: wp5ctl schedule upload <local-path> [--name <remote-name>] [--activate]", WP5CTL_EXIT_USAGE);
        }
        if (!remote_name) remote_name = base_name(local_path);
        uint8_t *data = NULL; size_t data_len = 0;
        char ebuf[256];
        if (read_local_file(local_path, &data, &data_len, ebuf, sizeof(ebuf)) != 0) {
            return emit_local_error(opts, "EIO", ebuf, WP5CTL_EXIT_ERROR);
        }
        char *b64 = NULL; size_t b64_len = 0;
        if (wp5_base64_encode(data, data_len, &b64, &b64_len) != 0) {
            free(data);
            return emit_local_error(opts, "EIO", "Base64 encoding failed", WP5CTL_EXIT_ERROR);
        }
        free(data);
        Wp5JsonBuf p; wp5_json_init(&p);
        wp5_json_append_cstr(&p, "{\"filename\":"); wp5_json_append_str(&p, remote_name);
        wp5_json_append_cstr(&p, ",\"content_base64\":"); wp5_json_append_str_len(&p, b64, b64_len);
        wp5_json_append_cstr(&p, "}");
        free(b64);
        int rc = wp5rpc_call(opts->sock_path, "schedule.upload", p.data, eff_timeout(opts, WP5CTL_SLOW_TIMEOUT_MS), &res, &err);
        wp5_json_free(&p);
        if (rc != 0) return emit_rpc_error(opts, &err);
        if (activate) {
            free(res);
            res = NULL;
            Wp5JsonBuf ap; wp5_json_init(&ap);
            wp5_json_append_cstr(&ap, "{\"filename\":"); wp5_json_append_str(&ap, remote_name); wp5_json_append_cstr(&ap, "}");
            rc = wp5rpc_call(opts->sock_path, "schedule.activate", ap.data, eff_timeout(opts, WP5CTL_SLOW_TIMEOUT_MS), &res, &err);
            wp5_json_free(&ap);
            if (rc != 0) return emit_rpc_error(opts, &err);
        }
        if (opts->json_mode) {
            fprintf(opts->out, "%s\n", res);
        } else {
            fprintf(opts->out, "Uploaded '%s' (%zu bytes)%s.\n", remote_name, data_len, activate ? " and activated" : "");
        }
        free(res);
        return WP5CTL_EXIT_OK;
    }
    if (strcmp(argv[0], "activate") == 0) {
        if (argc != 2) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl schedule activate <filename>", WP5CTL_EXIT_USAGE);
        Wp5JsonBuf p; wp5_json_init(&p);
        wp5_json_append_cstr(&p, "{\"filename\":"); wp5_json_append_str(&p, argv[1]); wp5_json_append_cstr(&p, "}");
        int rc = wp5rpc_call(opts->sock_path, "schedule.activate", p.data, eff_timeout(opts, WP5CTL_SLOW_TIMEOUT_MS), &res, &err);
        wp5_json_free(&p);
        if (rc != 0) return emit_rpc_error(opts, &err);
        if (opts->json_mode) fprintf(opts->out, "%s\n", res);
        else fprintf(opts->out, "Activated '%s'.\n", argv[1]);
        free(res);
        return WP5CTL_EXIT_OK;
    }
    if (strcmp(argv[0], "download") == 0) {
        if (argc < 2) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl schedule download <filename> [-o <path>]", WP5CTL_EXIT_USAGE);
        const char *fname = argv[1];
        const char *out_path = NULL;
        for (int i = 2; i < argc; ++i) {
            if ((strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--output") == 0) && i + 1 < argc) out_path = argv[++i];
            else return emit_local_error(opts, "EINVAL", "Usage: wp5ctl schedule download <filename> [-o <path>]", WP5CTL_EXIT_USAGE);
        }
        return cmd_download_common(opts, "schedule.download", fname, out_path);
    }
    if (strcmp(argv[0], "delete") == 0) {
        if (argc != 2) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl schedule delete <filename>", WP5CTL_EXIT_USAGE);
        Wp5JsonBuf p; wp5_json_init(&p);
        wp5_json_append_cstr(&p, "{\"filename\":"); wp5_json_append_str(&p, argv[1]); wp5_json_append_cstr(&p, "}");
        int rc = wp5rpc_call(opts->sock_path, "schedule.delete", p.data, eff_timeout(opts, WP5CTL_SLOW_TIMEOUT_MS), &res, &err);
        wp5_json_free(&p);
        if (rc != 0) return emit_rpc_error(opts, &err);
        if (opts->json_mode) fprintf(opts->out, "%s\n", res);
        else fprintf(opts->out, "Deleted '%s'.\n", argv[1]);
        free(res);
        return WP5CTL_EXIT_OK;
    }
    if (strcmp(argv[0], "purge") == 0) {
        if (argc != 1) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl schedule purge", WP5CTL_EXIT_USAGE);
        if (wp5rpc_call(opts->sock_path, "schedule.purge", "{}", eff_timeout(opts, WP5CTL_SLOW_TIMEOUT_MS), &res, &err) != 0) {
            return emit_rpc_error(opts, &err);
        }
        if (opts->json_mode) fprintf(opts->out, "%s\n", res);
        else fputs("Active schedule purged.\n", opts->out);
        free(res);
        return WP5CTL_EXIT_OK;
    }
    return emit_local_error(opts, "EINVAL", "Usage: wp5ctl schedule {list|upload|activate|download|delete|purge} ...", WP5CTL_EXIT_USAGE);
}

static int cmd_log(const CtlOpts *opts, int argc, char **argv) {
    if (argc < 1) {
        return emit_local_error(opts, "EINVAL",
            "Usage: wp5ctl log {download [<filename>] [-o <path>]|live [-o <path>]|tail [--kb <1..255>] [-o <path>]|truncate}",
            WP5CTL_EXIT_USAGE);
    }
    if (strcmp(argv[0], "download") == 0) {
        const char *fname = "WittyPi5.log";
        const char *out_path = NULL;
        bool got_name = false;
        for (int i = 1; i < argc; ++i) {
            if ((strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--output") == 0) && i + 1 < argc) {
                out_path = argv[++i];
            } else if (!got_name && argv[i][0] != '-') {
                fname = argv[i];
                got_name = true;
            } else {
                return emit_local_error(opts, "EINVAL", "Usage: wp5ctl log download [<filename>] [-o <path>]", WP5CTL_EXIT_USAGE);
            }
        }
        return cmd_download_common(opts, "log.download", fname, out_path);
    }
    if (strcmp(argv[0], "live") == 0) {
        const char *out_path = NULL;
        for (int i = 1; i < argc; ++i) {
            if ((strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--output") == 0) && i + 1 < argc) {
                out_path = argv[++i];
            } else {
                return emit_local_error(opts, "EINVAL", "Usage: wp5ctl log live [-o <path>]", WP5CTL_EXIT_USAGE);
            }
        }
        return cmd_download_params(opts, "log.live", "{}", out_path);
    }
    if (strcmp(argv[0], "tail") == 0) {
        int kb = 8;
        const char *out_path = NULL;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--kb") == 0 && i + 1 < argc) {
                if (!parse_int_strict(argv[++i], &kb) || kb < 1 || kb > 255) {
                    return emit_local_error(opts, "EINVAL", "--kb must be an integer 1..255", WP5CTL_EXIT_USAGE);
                }
            } else if ((strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--output") == 0) && i + 1 < argc) {
                out_path = argv[++i];
            } else {
                return emit_local_error(opts, "EINVAL", "Usage: wp5ctl log tail [--kb <1..255>] [-o <path>]", WP5CTL_EXIT_USAGE);
            }
        }
        char pbuf[32];
        snprintf(pbuf, sizeof(pbuf), "{\"kb\":%d}", kb);
        return cmd_download_params(opts, "log.tail", pbuf, out_path);
    }
    if (strcmp(argv[0], "truncate") == 0) {
        if (argc != 1) {
            return emit_local_error(opts, "EINVAL", "Usage: wp5ctl log truncate", WP5CTL_EXIT_USAGE);
        }
        char *res = NULL;
        Wp5RpcError err;
        int rc = wp5rpc_call(opts->sock_path, "log.truncate", "{}",
                             eff_timeout(opts, wp5ctl_default_timeout_for_method("log.truncate")), &res, &err);
        if (rc != 0) return emit_rpc_error(opts, &err);
        if (opts->json_mode) fprintf(opts->out, "%s\n", res);
        else fputs("Log truncated.\n", opts->out);
        free(res);
        return WP5CTL_EXIT_OK;
    }
    return emit_local_error(opts, "EINVAL",
        "Usage: wp5ctl log {download [<filename>] [-o <path>]|live [-o <path>]|tail [--kb <1..255>] [-o <path>]|truncate}",
        WP5CTL_EXIT_USAGE);
}

static int cmd_admin(const CtlOpts *opts, int argc, char **argv) {
    if (argc != 1 || !is_valid_admin_op(argv[0])) {
        return emit_local_error(opts, "EINVAL",
            "Usage: wp5ctl admin <op>\n"
            "Valid ops: sync_conf, save_log, reset_conf, reset_rtc, purge_script,\n"
            "           eeprom_wp_on, eeprom_wp_off, format_disk, load_script, print_product_info",
            WP5CTL_EXIT_USAGE);
    }
    Wp5JsonBuf p; wp5_json_init(&p);
    wp5_json_append_cstr(&p, "{\"op\":"); wp5_json_append_str(&p, argv[0]); wp5_json_append_cstr(&p, "}");
    char *res = NULL;
    Wp5RpcError err;
    int rc = wp5rpc_call(opts->sock_path, "admin.exec", p.data, eff_timeout(opts, WP5CTL_SLOW_TIMEOUT_MS), &res, &err);
    wp5_json_free(&p);
    if (rc != 0) return emit_rpc_error(opts, &err);
    if (opts->json_mode) fprintf(opts->out, "%s\n", res);
    else fprintf(opts->out, "Admin op '%s' succeeded.\n", argv[0]);
    free(res);
    return WP5CTL_EXIT_OK;
}

static int cmd_power(const CtlOpts *opts, int argc, char **argv) {
    if (argc != 2 || strcmp(argv[0], "notify") != 0 ||
        (strcmp(argv[1], "poweroff") != 0 && strcmp(argv[1], "reboot") != 0)) {
        return emit_local_error(opts, "EINVAL", "Usage: wp5ctl power notify {poweroff|reboot}", WP5CTL_EXIT_USAGE);
    }
    Wp5JsonBuf p; wp5_json_init(&p);
    wp5_json_append_cstr(&p, "{\"action\":"); wp5_json_append_str(&p, argv[1]); wp5_json_append_cstr(&p, "}");
    char *res = NULL;
    Wp5RpcError err;
    int rc = wp5rpc_call(opts->sock_path, "power.notify", p.data, eff_timeout(opts, WP5RPC_DEFAULT_TIMEOUT_MS), &res, &err);
    wp5_json_free(&p);
    if (rc != 0) return emit_rpc_error(opts, &err);
    if (opts->json_mode) fprintf(opts->out, "%s\n", res);
    else fprintf(opts->out, "Notified daemon: %s.\n", argv[1]);
    free(res);
    return WP5CTL_EXIT_OK;
}

static volatile sig_atomic_t g_ota_interrupted = 0;

static void ota_sig_handler(int sig) {
    (void)sig;
    g_ota_interrupted = 1;
}

static uint64_t ctl_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static const char *slot_label(int slot) {
    if (slot == 0) return "A (0)";
    if (slot == 1) return "B (1)";
    return "none";
}

static const char *product_id_name(uint8_t pid) {
    if (pid == FW_ID_WITTYPI_5) return "Witty Pi 5 HAT+";
    if (pid == FW_ID_WITTYPI_5_MINI) return "Witty Pi 5 Mini";
    if (pid == FW_ID_WITTYPI_5_L3V7) return "Witty Pi 5 L3V7";
    return "Unknown";
}

static int cmd_firmware_status(const CtlOpts *opts) {
    Wp5OtaInfo info;
    char *raw = NULL;
    Wp5RpcError err;
    int rc = wp5rpc_firmware_info(opts->sock_path, &info, &raw, &err);
    if (rc != 0) {
        return emit_rpc_error(opts, &err);
    }

    char fw_ver[32] = "";
    char *ping_raw = NULL;
    Wp5RpcError perr;
    if (wp5rpc_ping(opts->sock_path, &ping_raw, &perr) == 0) {
        Wp5PingResult pr;
        if (wp5rpc_parse_ping_json(ping_raw, &pr) && pr.has_fw_version) {
            snprintf(fw_ver, sizeof(fw_ver), "%s", pr.fw_version);
        }
        free(ping_raw);
    }

    if (opts->json_mode) {
        fprintf(opts->out, "%s\n", raw);
    } else {
        fprintf(opts->out, "Partitioned:      %s\n", info.partitioned ? "yes" : "no");
        fprintf(opts->out, "Active slot:      %s\n", slot_label(info.active_slot));
        fprintf(opts->out, "Target slot:      %s\n", slot_label(info.target_slot));
        fprintf(opts->out, "TBYB pending:     %s\n", info.tbyb_pending ? "yes" : "no");
        fprintf(opts->out, "Slot size:        %u KiB (%u bytes)\n",
                (unsigned int)(info.slot_size / 1024u), (unsigned int)info.slot_size);
        fprintf(opts->out, "Product ID:       0x%02X (%s)\n",
                (unsigned int)info.product_id, product_id_name(info.product_id));
        if (fw_ver[0]) {
            fprintf(opts->out, "Firmware version: %s\n", fw_ver);
        }
        fprintf(opts->out, "OTA state:        %s", info.ota_state[0] ? info.ota_state : "idle");
        if (info.total_pages > 0) {
            fprintf(opts->out, " (%u/%u pages)", (unsigned int)info.written_pages, (unsigned int)info.total_pages);
        }
        fputc('\n', opts->out);
    }

    free(raw);
    return WP5CTL_EXIT_OK;
}

static int cmd_firmware_commit(const CtlOpts *opts) {
    Wp5OtaInfo info;
    char *raw = NULL;
    Wp5RpcError err;
    int rc = wp5rpc_firmware_ota_commit(opts->sock_path, &info, &raw, &err);
    if (rc != 0) {
        return emit_rpc_error(opts, &err);
    }
    if (opts->json_mode) {
        fprintf(opts->out, "%s\n", raw);
    } else {
        fprintf(opts->out, "OTA firmware committed (active slot %s, TBYB pending: %s).\n",
                slot_label(info.active_slot), info.tbyb_pending ? "yes" : "no");
    }
    free(raw);
    return WP5CTL_EXIT_OK;
}

static int cmd_firmware_abort(const CtlOpts *opts) {
    Wp5RpcError err;
    int rc = wp5rpc_firmware_ota_abort(opts->sock_path, &err);
    if (rc != 0) {
        return emit_rpc_error(opts, &err);
    }
    if (opts->json_mode) {
        fputs("{\"aborted\":true}\n", opts->out);
    } else {
        fputs("OTA session aborted.\n", opts->out);
    }
    return WP5CTL_EXIT_OK;
}

static int cmd_firmware_update(const CtlOpts *opts, int argc, char **argv) {
    const char *image_path = NULL;
    bool allow_non_tbyb = false;
    bool stage_only = false;
    bool no_commit = false;

    for (int i = 0; i < argc; ++i) {
        if (strcmp(argv[i], "--allow-non-tbyb") == 0) {
            allow_non_tbyb = true;
        } else if (strcmp(argv[i], "--stage-only") == 0) {
            stage_only = true;
        } else if (strcmp(argv[i], "--no-commit") == 0) {
            no_commit = true;
        } else if (!image_path && argv[i][0] != '-') {
            image_path = argv[i];
        } else {
            return emit_local_error(opts, "EINVAL",
                "Usage: wp5ctl firmware update <image.bin|image.uf2> [--allow-non-tbyb] [--stage-only] [--no-commit]",
                WP5CTL_EXIT_USAGE);
        }
    }
    if (!image_path) {
        return emit_local_error(opts, "EINVAL",
            "Usage: wp5ctl firmware update <image.bin|image.uf2> [--allow-non-tbyb] [--stage-only] [--no-commit]",
            WP5CTL_EXIT_USAGE);
    }

    uint64_t t_start_ms = ctl_mono_ms();
    Wp5OtaImage img;
    char img_err[256] = "";
    if (wp5_ota_load_image(image_path, &img, img_err, sizeof(img_err)) != 0) {
        return emit_local_error(opts, "EINVAL", img_err[0] ? img_err : "Invalid firmware image", WP5CTL_EXIT_ERROR);
    }

    if (!img.is_tbyb && !allow_non_tbyb) {
        wp5_ota_free_image(&img);
        return emit_local_error(opts, "EINVAL",
            "Image does not have the RP2350 TBYB flag set (use an *_ota.bin/*.uf2 image, or pass --allow-non-tbyb)",
            WP5CTL_EXIT_ERROR);
    }

    Wp5OtaInfo info;
    Wp5RpcError err;
    if (wp5rpc_firmware_info(opts->sock_path, &info, NULL, &err) != 0) {
        wp5_ota_free_image(&img);
        return emit_rpc_error(opts, &err);
    }
    if (!info.partitioned) {
        wp5_ota_free_image(&img);
        return emit_local_error(opts, "EINVAL",
            "Device flash is not A/B partitioned; flash factory UF2 via USB BOOTSEL first",
            WP5CTL_EXIT_ERROR);
    }
    if (info.tbyb_pending) {
        wp5_ota_free_image(&img);
        return emit_local_error(opts, "EBUSY",
            "Current TBYB boot is uncommitted; run 'wp5ctl firmware commit' or wait for rollback first",
            WP5CTL_EXIT_ERROR);
    }
    if (img.size > info.slot_size) {
        wp5_ota_free_image(&img);
        return emit_local_error(opts, "EMSGSIZE",
            "Firmware image exceeds device A/B slot size",
            WP5CTL_EXIT_ERROR);
    }
    if (img.detected_product_id != 0u && img.detected_product_id != info.product_id) {
        char msg[192];
        snprintf(msg, sizeof(msg),
                 "Refusing to flash %s image (0x%02X) onto %s (0x%02X)",
                 product_id_name(img.detected_product_id), (unsigned int)img.detected_product_id,
                 product_id_name(info.product_id), (unsigned int)info.product_id);
        wp5_ota_free_image(&img);
        return emit_local_error(opts, "EINVAL", msg, WP5CTL_EXIT_ERROR);
    }

    g_ota_interrupted = 0;
    struct sigaction sa_new, sa_old_int, sa_old_term;
    memset(&sa_new, 0, sizeof(sa_new));
    sa_new.sa_handler = ota_sig_handler;
    sigemptyset(&sa_new.sa_mask);
    sigaction(SIGINT, &sa_new, &sa_old_int);
    sigaction(SIGTERM, &sa_new, &sa_old_term);

    int rc = wp5rpc_firmware_ota_begin(opts->sock_path, info.product_id, (uint32_t)img.size,
                                       img.sha256_hex, !allow_non_tbyb, &err);
    if (rc != 0) {
        sigaction(SIGINT, &sa_old_int, NULL);
        sigaction(SIGTERM, &sa_old_term, NULL);
        wp5_ota_free_image(&img);
        return emit_rpc_error(opts, &err);
    }

    uint16_t total_pages = (uint16_t)((img.size + WP5_OTA_PAGE_SIZE - 1u) / WP5_OTA_PAGE_SIZE);
    for (uint16_t p = 0u; p < total_pages; ++p) {
        if (g_ota_interrupted) {
            Wp5RpcError aerr;
            (void)wp5rpc_firmware_ota_abort(opts->sock_path, &aerr);
            sigaction(SIGINT, &sa_old_int, NULL);
            sigaction(SIGTERM, &sa_old_term, NULL);
            wp5_ota_free_image(&img);
            return emit_local_error(opts, "EINTR", "OTA interrupted; session aborted cleanly", WP5CTL_EXIT_ERROR);
        }
        size_t off = (size_t)p * WP5_OTA_PAGE_SIZE;
        size_t rem = img.size - off;
        size_t plen = (rem > WP5_OTA_PAGE_SIZE) ? WP5_OTA_PAGE_SIZE : rem;

        if (!opts->json_mode) {
            fprintf(opts->err, "\rUploading page %u/%u (%zu/%zu bytes)...",
                    (unsigned int)(p + 1u), (unsigned int)total_pages, off + plen, img.size);
            fflush(opts->err);
        }

        rc = wp5rpc_firmware_ota_write_page(opts->sock_path, p, img.data + off, plen, &err);
        if (rc != 0) {
            if (!opts->json_mode) fputc('\n', opts->err);
            Wp5RpcError aerr;
            (void)wp5rpc_firmware_ota_abort(opts->sock_path, &aerr);
            sigaction(SIGINT, &sa_old_int, NULL);
            sigaction(SIGTERM, &sa_old_term, NULL);
            wp5_ota_free_image(&img);
            return emit_rpc_error(opts, &err);
        }
    }
    if (!opts->json_mode) fputc('\n', opts->err);

    rc = wp5rpc_firmware_ota_verify(opts->sock_path, &err);
    if (rc != 0) {
        Wp5RpcError aerr;
        (void)wp5rpc_firmware_ota_abort(opts->sock_path, &aerr);
        sigaction(SIGINT, &sa_old_int, NULL);
        sigaction(SIGTERM, &sa_old_term, NULL);
        wp5_ota_free_image(&img);
        return emit_rpc_error(opts, &err);
    }

    sigaction(SIGINT, &sa_old_int, NULL);
    sigaction(SIGTERM, &sa_old_term, NULL);

    if (stage_only) {
        if (opts->json_mode) {
            Wp5JsonBuf jb; wp5_json_init(&jb);
            wp5_json_append_cstr(&jb, "{\"staged\":true,\"verified\":true,\"target_slot\":");
            wp5_json_append_int(&jb, info.target_slot);
            wp5_json_append_cstr(&jb, ",\"bytes\":"); wp5_json_append_int(&jb, (int64_t)img.size);
            wp5_json_append_cstr(&jb, ",\"sha256\":"); wp5_json_append_str(&jb, img.sha256_hex);
            wp5_json_append_cstr(&jb, "}");
            if (jb.data) fprintf(opts->out, "%s\n", jb.data);
            wp5_json_free(&jb);
        } else {
            fprintf(opts->out, "Staged and verified %zu bytes in slot %s (sha256=%s).\n",
                    img.size, slot_label(info.target_slot), img.sha256_hex);
        }
        wp5_ota_free_image(&img);
        return WP5CTL_EXIT_OK;
    }

    rc = wp5rpc_firmware_ota_apply(opts->sock_path, &err);
    if (rc != 0) {
        wp5_ota_free_image(&img);
        return emit_rpc_error(opts, &err);
    }

    /* Wait 500 ms for BootROM warm reboot, then poll up to 10 s for target slot */
    usleep(500000u);
    Wp5OtaInfo post_info;
    memset(&post_info, 0, sizeof(post_info));
    bool booted_target = false;
    uint64_t deadline_ms = ctl_mono_ms() + 10000ULL;
    while (true) {
        Wp5RpcError ierr;
        if (wp5rpc_firmware_info(opts->sock_path, &post_info, NULL, &ierr) == 0 &&
            post_info.active_slot == info.target_slot) {
            booted_target = true;
            break;
        }
        if (ctl_mono_ms() >= deadline_ms) {
            break;
        }
        usleep(250000u);
    }
    if (!booted_target) {
        wp5_ota_free_image(&img);
        return emit_local_error(opts, "ETIMEDOUT",
            "Device did not come up in target slot within 10 s after OTA apply",
            WP5CTL_EXIT_ERROR);
    }

    double elapsed_s = (double)(ctl_mono_ms() - t_start_ms) / 1000.0;
    if (no_commit) {
        if (opts->json_mode) {
            Wp5JsonBuf jb; wp5_json_init(&jb);
            wp5_json_append_cstr(&jb, "{\"ok\":true,\"from_slot\":"); wp5_json_append_int(&jb, info.active_slot);
            wp5_json_append_cstr(&jb, ",\"to_slot\":"); wp5_json_append_int(&jb, post_info.active_slot);
            wp5_json_append_cstr(&jb, ",\"bytes\":"); wp5_json_append_int(&jb, (int64_t)img.size);
            wp5_json_append_cstr(&jb, ",\"sha256\":"); wp5_json_append_str(&jb, img.sha256_hex);
            wp5_json_append_cstr(&jb, ",\"tbyb_pending\":"); wp5_json_append_bool(&jb, post_info.tbyb_pending);
            wp5_json_append_cstr(&jb, ",\"committed\":false,\"elapsed_s\":");
            wp5_json_append_double(&jb, elapsed_s, 2);
            wp5_json_append_cstr(&jb, "}");
            if (jb.data) fprintf(opts->out, "%s\n", jb.data);
            wp5_json_free(&jb);
        } else {
            fprintf(opts->out,
                    "Booted into slot %s (from %s) with TBYB pending. "
                    "Run 'wp5ctl firmware commit' within ~15 s to keep it, or wait for auto-rollback.\n",
                    slot_label(post_info.active_slot), slot_label(info.active_slot));
        }
        wp5_ota_free_image(&img);
        return WP5CTL_EXIT_OK;
    }

    Wp5OtaInfo commit_info;
    memset(&commit_info, 0, sizeof(commit_info));
    rc = wp5rpc_firmware_ota_commit(opts->sock_path, &commit_info, NULL, &err);
    if (rc != 0) {
        wp5_ota_free_image(&img);
        return emit_rpc_error(opts, &err);
    }
    if (commit_info.tbyb_pending) {
        wp5_ota_free_image(&img);
        return emit_local_error(opts, "EIO", "Firmware still reports tbyb_pending=true after commit", WP5CTL_EXIT_ERROR);
    }

    elapsed_s = (double)(ctl_mono_ms() - t_start_ms) / 1000.0;
    if (opts->json_mode) {
        Wp5JsonBuf jb; wp5_json_init(&jb);
        wp5_json_append_cstr(&jb, "{\"ok\":true,\"from_slot\":"); wp5_json_append_int(&jb, info.active_slot);
        wp5_json_append_cstr(&jb, ",\"to_slot\":"); wp5_json_append_int(&jb, post_info.active_slot);
        wp5_json_append_cstr(&jb, ",\"bytes\":"); wp5_json_append_int(&jb, (int64_t)img.size);
        wp5_json_append_cstr(&jb, ",\"sha256\":"); wp5_json_append_str(&jb, img.sha256_hex);
        wp5_json_append_cstr(&jb, ",\"committed\":true,\"elapsed_s\":");
        wp5_json_append_double(&jb, elapsed_s, 2);
        wp5_json_append_cstr(&jb, "}");
        if (jb.data) fprintf(opts->out, "%s\n", jb.data);
        wp5_json_free(&jb);
    } else {
        fprintf(opts->out, "OTA complete: %s -> %s (%zu bytes, sha256=%s, committed, %.2fs)\n",
                slot_label(info.active_slot), slot_label(post_info.active_slot),
                img.size, img.sha256_hex, elapsed_s);
    }

    wp5_ota_free_image(&img);
    return WP5CTL_EXIT_OK;
}

static int cmd_firmware(const CtlOpts *opts, int argc, char **argv) {
    if (argc < 1) {
        return emit_local_error(opts, "EINVAL",
            "Usage: wp5ctl firmware {status|update <image>|commit|abort}", WP5CTL_EXIT_USAGE);
    }
    if (strcmp(argv[0], "status") == 0) {
        if (argc != 1) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl firmware status", WP5CTL_EXIT_USAGE);
        return cmd_firmware_status(opts);
    }
    if (strcmp(argv[0], "update") == 0) {
        return cmd_firmware_update(opts, argc - 1, argv + 1);
    }
    if (strcmp(argv[0], "commit") == 0) {
        if (argc != 1) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl firmware commit", WP5CTL_EXIT_USAGE);
        return cmd_firmware_commit(opts);
    }
    if (strcmp(argv[0], "abort") == 0) {
        if (argc != 1) return emit_local_error(opts, "EINVAL", "Usage: wp5ctl firmware abort", WP5CTL_EXIT_USAGE);
        return cmd_firmware_abort(opts);
    }
    return emit_local_error(opts, "EINVAL",
        "Usage: wp5ctl firmware {status|update <image>|commit|abort}", WP5CTL_EXIT_USAGE);
}

int wp5ctl_main_impl(int argc, char *argv[], FILE *out, FILE *err) {
    CtlOpts opts = {
        .sock_path = NULL,
        .timeout_ms = WP5RPC_DEFAULT_TIMEOUT_MS,
        .has_timeout = false,
        .json_mode = false,
        .out = out ? out : stdout,
        .err = err ? err : stderr,
    };

    char *pos[64];
    int npos = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--socket") == 0) {
            if (i + 1 >= argc) return emit_local_error(&opts, "EINVAL", "Missing argument for --socket", WP5CTL_EXIT_USAGE);
            opts.sock_path = argv[++i];
        } else if (strcmp(argv[i], "--timeout") == 0) {
            if (i + 1 >= argc) return emit_local_error(&opts, "EINVAL", "Missing argument for --timeout", WP5CTL_EXIT_USAGE);
            int t = 0;
            if (!parse_int_strict(argv[++i], &t) || t <= 0) {
                return emit_local_error(&opts, "EINVAL", "--timeout must be a positive integer (ms)", WP5CTL_EXIT_USAGE);
            }
            opts.timeout_ms = t;
            opts.has_timeout = true;
        } else if (strcmp(argv[i], "--json") == 0) {
            opts.json_mode = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(opts.out);
            return WP5CTL_EXIT_OK;
        } else if (strcmp(argv[i], "-V") == 0 || strcmp(argv[i], "--version") == 0) {
            fprintf(opts.out, "wp5ctl %s\n", SOFTWARE_VERSION_STR);
            return WP5CTL_EXIT_OK;
        } else {
            if (npos >= (int)(sizeof(pos) / sizeof(pos[0]))) {
                return emit_local_error(&opts, "EINVAL", "Too many arguments", WP5CTL_EXIT_USAGE);
            }
            pos[npos++] = argv[i];
        }
    }

    if (npos == 0) {
        print_usage(opts.err);
        return WP5CTL_EXIT_USAGE;
    }

    const char *cmd = pos[0];
    int sub_argc = npos - 1;
    char **sub_argv = pos + 1;

    if (strcmp(cmd, "ping") == 0)     return cmd_ping(&opts, sub_argc, sub_argv);
    if (strcmp(cmd, "status") == 0)   return cmd_status(&opts, sub_argc, sub_argv);
    if (strcmp(cmd, "rtc") == 0)      return cmd_rtc(&opts, sub_argc, sub_argv);
    if (strcmp(cmd, "alarm") == 0)    return cmd_alarm(&opts, sub_argc, sub_argv);
    if (strcmp(cmd, "config") == 0)   return cmd_config(&opts, sub_argc, sub_argv);
    if (strcmp(cmd, "dst") == 0)      return cmd_dst(&opts, sub_argc, sub_argv);
    if (strcmp(cmd, "schedule") == 0) return cmd_schedule(&opts, sub_argc, sub_argv);
    if (strcmp(cmd, "log") == 0)      return cmd_log(&opts, sub_argc, sub_argv);
    if (strcmp(cmd, "admin") == 0)    return cmd_admin(&opts, sub_argc, sub_argv);
    if (strcmp(cmd, "power") == 0)    return cmd_power(&opts, sub_argc, sub_argv);
    if (strcmp(cmd, "firmware") == 0) return cmd_firmware(&opts, sub_argc, sub_argv);

    char msg[160];
    snprintf(msg, sizeof(msg), "Unknown command '%s'. Run 'wp5ctl --help' for usage.", cmd);
    return emit_local_error(&opts, "EINVAL", msg, WP5CTL_EXIT_USAGE);
}

#ifndef WP5CTL_TEST_BUILD
int main(int argc, char *argv[]) {
    return wp5ctl_main_impl(argc, argv, stdout, stderr);
}
#endif
