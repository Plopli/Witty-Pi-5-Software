#define _GNU_SOURCE
#include "wp5d_api.h"
#include "wp5ota.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timex.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define ADMIN_RPI_POWERING_OFF  2
#define ADMIN_RPI_REBOOTING     3

static uint64_t now_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

bool wp5d_is_system_clock_synced_ex(time_t (*wall_fn)(void *),
                                    bool (*ntp_fn)(void *),
                                    void *ctx) {
    time_t now = wall_fn ? wall_fn(ctx) : time(NULL);
    if (now == (time_t)-1) {
        return false;
    }
    struct tm local;
    if (!localtime_r(&now, &local)) {
        return false;
    }
    int year = local.tm_year + 1900;
    if (year < 2025 || year > 2099) {
        return false;
    }

    if (ntp_fn != NULL) {
        return ntp_fn(ctx);
    }

    struct timex tx;
    memset(&tx, 0, sizeof(tx));
    int rc = adjtimex(&tx);
    return rc >= 0 && rc != TIME_ERROR && (tx.status & STA_UNSYNC) == 0;
}

bool wp5d_is_system_clock_synced(void) {
    return wp5d_is_system_clock_synced_ex(NULL, NULL, NULL);
}

time_t wp5d_runtime_wall_time(const Wp5dRuntime *rt) {
    if (rt && rt->wall_time_fn) {
        return rt->wall_time_fn(rt->ctx);
    }
    return time(NULL);
}

uint64_t wp5d_runtime_mono_ms(const Wp5dRuntime *rt) {
    if (rt && rt->mono_ms_fn) {
        return rt->mono_ms_fn(rt->ctx);
    }
    return now_mono_ms();
}

bool wp5d_runtime_is_ntp_synced(const Wp5dRuntime *rt) {
    if (!rt) {
        return wp5d_is_system_clock_synced();
    }
    return wp5d_is_system_clock_synced_ex(rt->wall_time_fn, rt->ntp_synced_fn, rt->ctx);
}

static bool parse_numeric_gid(const char *s, gid_t *out) {
    if (!s || !*s) return false;
    for (size_t i = 0; s[i] != '\0'; ++i) {
        if (!isdigit((unsigned char)s[i])) return false;
    }
    errno = 0;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (errno != 0 || !end || *end != '\0') return false;
    *out = (gid_t)v;
    return true;
}

int wp5d_auth_resolve_write_group(const char *explicit_spec,
                                  const char *env_spec,
                                  Wp5dAuthConfig *out,
                                  char *err_buf,
                                  size_t err_size) {
    if (!out) return -EINVAL;
    bool is_explicit = (explicit_spec && *explicit_spec);
    const char *spec = is_explicit ? explicit_spec : (env_spec && *env_spec ? env_spec : NULL);

    out->write_group_enabled = false;
    out->write_gid = 0;

    if (!spec) {
        /* Auto-detect 'wittypi' group if present; otherwise root-only. */
        struct group *gr = getgrnam("wittypi");
        if (gr != NULL) {
            out->write_group_enabled = true;
            out->write_gid = gr->gr_gid;
        }
        return 0;
    }

    if (strcasecmp(spec, "none") == 0 || strcasecmp(spec, "root") == 0) {
        out->write_group_enabled = false;
        out->write_gid = 0;
        return 0;
    }

    gid_t gid = 0;
    if (parse_numeric_gid(spec, &gid)) {
        out->write_group_enabled = true;
        out->write_gid = gid;
        return 0;
    }

    struct group *gr = getgrnam(spec);
    if (!gr) {
        if (err_buf && err_size > 0) {
            snprintf(err_buf, err_size, "Configured write group '%s' does not exist", spec);
        }
        return -ENOENT;
    }

    out->write_group_enabled = true;
    out->write_gid = gr->gr_gid;
    return 0;
}

static bool uid_in_supp_group(uid_t uid, gid_t target_gid) {
    struct passwd pwd;
    struct passwd *res = NULL;
    size_t bufsize = 16384;
    char *buf = (char *)malloc(bufsize);
    if (!buf) return false;

    int rc = getpwuid_r(uid, &pwd, buf, bufsize, &res);
    if (rc != 0 || !res) {
        free(buf);
        return false;
    }

    int ngroups = 16;
    gid_t *groups = (gid_t *)malloc((size_t)ngroups * sizeof(gid_t));
    if (!groups) {
        free(buf);
        return false;
    }

    if (getgrouplist(pwd.pw_name, pwd.pw_gid, groups, &ngroups) < 0) {
        gid_t *bigger = (gid_t *)realloc(groups, (size_t)ngroups * sizeof(gid_t));
        if (!bigger) {
            free(groups);
            free(buf);
            return false;
        }
        groups = bigger;
        if (getgrouplist(pwd.pw_name, pwd.pw_gid, groups, &ngroups) < 0) {
            free(groups);
            free(buf);
            return false;
        }
    }

    bool found = false;
    for (int i = 0; i < ngroups; ++i) {
        if (groups[i] == target_gid) {
            found = true;
            break;
        }
    }
    free(groups);
    free(buf);
    return found;
}

bool wp5d_auth_peer_can_write(const Wp5dAuthConfig *auth, const Wp5PeerCred *cred) {
    if (!cred) return false;
    if (cred->uid == 0) return true;
    if (!auth || !auth->write_group_enabled) return false;
    if (cred->gid == auth->write_gid) return true;
    if (auth->group_member_fn != NULL) {
        return auth->group_member_fn(auth->auth_ctx, cred->uid, auth->write_gid);
    }
    return uid_in_supp_group(cred->uid, auth->write_gid);
}

static bool get_peer_cred(const Wp5dAuthConfig *auth, int fd, Wp5PeerCred *out) {
    if (auth && auth->peer_cred_override_fn != NULL) {
        return auth->peer_cred_override_fn(auth->auth_ctx, fd, out);
    }
    struct ucred uc;
    socklen_t len = sizeof(uc);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &uc, &len) != 0) {
        return false;
    }
    out->pid = uc.pid;
    out->uid = uc.uid;
    out->gid = uc.gid;
    return true;
}

static void mkdir_parent_best_effort(const char *path) {
    char copy[256];
    snprintf(copy, sizeof(copy), "%s", path);
    char *slash = strrchr(copy, '/');
    if (!slash || slash == copy) return;
    *slash = '\0';
    (void)mkdir(copy, 0755);
}

static void close_client(Wp5dClient *c) {
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    free(c->buf);
    c->buf = NULL;
    c->len = 0;
    c->cap = 0;
    c->overflow = false;
    c->last_active_ms = 0;
}

int wp5d_api_open(Wp5dApiServer *srv, const char *sock_path, const Wp5dAuthConfig *auth) {
    if (!srv || !sock_path || !*sock_path) return -EINVAL;
    memset(srv, 0, sizeof(*srv));
    srv->listen_fd = -1;
    for (int i = 0; i < WP5D_MAX_CLIENTS; ++i) {
        srv->clients[i].fd = -1;
    }
    if (auth) {
        srv->auth = *auth;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (strlen(sock_path) >= sizeof(addr.sun_path) || strlen(sock_path) >= sizeof(srv->sock_path)) {
        return -ENAMETOOLONG;
    }

    mkdir_parent_best_effort(sock_path);
    unlink(sock_path);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -errno;
    }

    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    mode_t old_umask = umask(0);
    int brc = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
    int berr = errno;
    if (brc == 0) {
        (void)chmod(sock_path, 0666);
    }
    umask(old_umask);

    if (brc != 0) {
        close(fd);
        return -berr;
    }

    if (listen(fd, WP5D_MAX_CLIENTS) != 0) {
        int e = errno;
        close(fd);
        unlink(sock_path);
        return -e;
    }

    srv->listen_fd = fd;
    snprintf(srv->sock_path, sizeof(srv->sock_path), "%s", sock_path);
    return 0;
}

void wp5d_api_close(Wp5dApiServer *srv) {
    if (!srv) return;
    for (int i = 0; i < WP5D_MAX_CLIENTS; ++i) {
        close_client(&srv->clients[i]);
    }
    if (srv->listen_fd >= 0) {
        close(srv->listen_fd);
        srv->listen_fd = -1;
    }
    if (srv->sock_path[0] != '\0') {
        unlink(srv->sock_path);
        srv->sock_path[0] = '\0';
    }
}

int wp5d_api_fill_pollfds(const Wp5dApiServer *srv, struct pollfd *pfds, int max_pfds, int *client_map) {
    int n = 0;
    if (!srv || srv->listen_fd < 0 || n >= max_pfds) return 0;

    pfds[n].fd = srv->listen_fd;
    pfds[n].events = POLLIN;
    pfds[n].revents = 0;
    client_map[n] = -1;
    n++;

    for (int i = 0; i < WP5D_MAX_CLIENTS && n < max_pfds; ++i) {
        if (srv->clients[i].fd >= 0) {
            pfds[n].fd = srv->clients[i].fd;
            pfds[n].events = POLLIN;
            pfds[n].revents = 0;
            client_map[n] = i;
            n++;
        }
    }
    return n;
}

/* --------------------------------------------------------------------------
 * JSON serialization helpers for RPC responses
 * -------------------------------------------------------------------------- */

static void begin_ok(Wp5JsonBuf *out, const char *id_raw, size_t id_len) {
    wp5_json_append_cstr(out, "{\"id\":");
    if (id_raw && id_len > 0) wp5_json_append_raw(out, id_raw, id_len);
    else wp5_json_append_null(out);
    wp5_json_append_cstr(out, ",\"ok\":true,\"result\":");
}

static void end_ok(Wp5JsonBuf *out) {
    wp5_json_append_cstr(out, "}");
}

static void append_datetime(Wp5JsonBuf *out, const DateTime *dt) {
    wp5_json_append_cstr(out, "{\"year\":"); wp5_json_append_int(out, dt->year);
    wp5_json_append_cstr(out, ",\"month\":"); wp5_json_append_int(out, dt->month);
    wp5_json_append_cstr(out, ",\"day\":"); wp5_json_append_int(out, dt->day);
    wp5_json_append_cstr(out, ",\"hour\":"); wp5_json_append_int(out, dt->hour);
    wp5_json_append_cstr(out, ",\"minute\":"); wp5_json_append_int(out, dt->min);
    wp5_json_append_cstr(out, ",\"second\":"); wp5_json_append_int(out, dt->sec);
    wp5_json_append_cstr(out, ",\"wday\":"); wp5_json_append_int(out, dt->wday);
    wp5_json_append_cstr(out, "}");
}

static void append_alarm(Wp5JsonBuf *out, const Wp5AlarmState *a) {
    wp5_json_append_cstr(out, "{\"valid\":"); wp5_json_append_bool(out, a->valid);
    wp5_json_append_cstr(out, ",\"day\":"); wp5_json_append_int(out, a->day);
    wp5_json_append_cstr(out, ",\"hour\":"); wp5_json_append_int(out, a->hour);
    wp5_json_append_cstr(out, ",\"minute\":"); wp5_json_append_int(out, a->minute);
    wp5_json_append_cstr(out, ",\"second\":"); wp5_json_append_int(out, a->second);
    wp5_json_append_cstr(out, "}");
}

static void append_dst_spec(Wp5JsonBuf *out, const Wp5DstTimeSpec *s, bool fixed) {
    wp5_json_append_cstr(out, "{\"month\":"); wp5_json_append_int(out, s->month);
    if (fixed) {
        wp5_json_append_cstr(out, ",\"date\":"); wp5_json_append_int(out, s->date);
    } else {
        wp5_json_append_cstr(out, ",\"week\":"); wp5_json_append_int(out, s->week);
        wp5_json_append_cstr(out, ",\"weekday\":"); wp5_json_append_int(out, s->weekday);
    }
    wp5_json_append_cstr(out, ",\"hour\":"); wp5_json_append_int(out, s->hour);
    wp5_json_append_cstr(out, ",\"minute\":"); wp5_json_append_int(out, s->minute);
    wp5_json_append_cstr(out, "}");
}

static void append_dst_rule(Wp5JsonBuf *out, const Wp5DstRule *r, bool applied) {
    wp5_json_append_cstr(out, "{\"enabled\":"); wp5_json_append_bool(out, r->offset_minutes > 0);
    wp5_json_append_cstr(out, ",\"offset_minutes\":"); wp5_json_append_int(out, r->offset_minutes);
    wp5_json_append_cstr(out, ",\"fixed_date\":"); wp5_json_append_bool(out, r->fixed_date);
    wp5_json_append_cstr(out, ",\"applied\":"); wp5_json_append_bool(out, applied);
    wp5_json_append_cstr(out, ",\"begin\":"); append_dst_spec(out, &r->begin, r->fixed_date);
    wp5_json_append_cstr(out, ",\"end\":"); append_dst_spec(out, &r->end, r->fixed_date);
    wp5_json_append_cstr(out, "}");
}

static void append_cfg_val(Wp5JsonBuf *out, const Wp5ConfigValue *v) {
    if (v->type == WP5_CFG_FLOAT) {
        wp5_json_append_double(out, v->float_val, 1);
    } else {
        wp5_json_append_int(out, v->int_val);
    }
}

static void append_status(Wp5JsonBuf *out, const Wp5StatusSnapshot *s) {
    const char *mname = (s->model > MODEL_UNKNOWN && s->model < wittypi_models_count)
                            ? wittypi_models[s->model] : "Unknown";
    const char *su = (s->startup_reason >= 0 && s->startup_reason < action_reasons_count)
                         ? action_reasons[s->startup_reason] : "Unknown";
    const char *sd = (s->shutdown_reason >= 0 && s->shutdown_reason < action_reasons_count)
                         ? action_reasons[s->shutdown_reason] : "Unknown";
    char fw[32] = "";
    if (s->has_fw_version) snprintf(fw, sizeof(fw), "%d.%d", s->fw_major, s->fw_minor);

    wp5_json_append_cstr(out, "{\"model\":"); wp5_json_append_str(out, mname);
    wp5_json_append_cstr(out, ",\"model_id\":"); wp5_json_append_int(out, s->model);
    wp5_json_append_cstr(out, ",\"fw_version\":");
    if (s->has_fw_version) wp5_json_append_str(out, fw);
    else wp5_json_append_null(out);
    wp5_json_append_cstr(out, ",\"temperature_c\":"); wp5_json_append_double(out, s->temperature_c, 3);
    wp5_json_append_cstr(out, ",\"power_mode\":"); wp5_json_append_int(out, s->power_mode);
    wp5_json_append_cstr(out, ",\"vusb_v\":"); wp5_json_append_double(out, s->vusb_v, 3);
    wp5_json_append_cstr(out, ",\"vin_v\":"); wp5_json_append_double(out, s->vin_v, 3);
    wp5_json_append_cstr(out, ",\"vout_v\":"); wp5_json_append_double(out, s->vout_v, 3);
    wp5_json_append_cstr(out, ",\"iout_a\":"); wp5_json_append_double(out, s->iout_a, 3);
    wp5_json_append_cstr(out, ",\"rpi_state\":"); wp5_json_append_int(out, s->rpi_state);
    wp5_json_append_cstr(out, ",\"startup_reason\":"); wp5_json_append_str(out, su);
    wp5_json_append_cstr(out, ",\"shutdown_reason\":"); wp5_json_append_str(out, sd);
    wp5_json_append_cstr(out, ",\"script_in_use\":"); wp5_json_append_bool(out, s->script_in_use);
    wp5_json_append_cstr(out, ",\"rtc_valid\":"); wp5_json_append_bool(out, s->rtc_valid);
    wp5_json_append_cstr(out, ",\"rtc_time\":");
    if (s->has_rtc_time) append_datetime(out, &s->rtc_time);
    else wp5_json_append_null(out);
    wp5_json_append_cstr(out, ",\"dst\":");
    if (s->has_dst) append_dst_rule(out, &s->dst_rule, s->dst_applied);
    else wp5_json_append_null(out);
    wp5_json_append_cstr(out, ",\"startup_alarm\":"); append_alarm(out, &s->startup_alarm);
    wp5_json_append_cstr(out, ",\"shutdown_alarm\":"); append_alarm(out, &s->shutdown_alarm);
    wp5_json_append_cstr(out, ",\"ext_caps\":"); wp5_json_append_int(out, s->ext_caps);
    wp5_json_append_cstr(out, ",\"ext_telemetry\":");
    if (s->ext_telemetry_valid) {
        wp5_json_append_cstr(out, "{\"rpi_3v3_present\":"); wp5_json_append_bool(out, s->rpi_3v3_present);
        wp5_json_append_cstr(out, ",\"hw_watchdog_reboot\":"); wp5_json_append_bool(out, s->hw_watchdog_reboot);
        wp5_json_append_cstr(out, ",\"vin_recoverable\":"); wp5_json_append_bool(out, s->vin_recoverable);
        wp5_json_append_cstr(out, ",\"usb_msc_mounted\":"); wp5_json_append_bool(out, s->usb_msc_mounted);
        wp5_json_append_cstr(out, ",\"failover_count\":"); wp5_json_append_int(out, s->failover_count);
        wp5_json_append_cstr(out, ",\"watchdog_resets\":"); wp5_json_append_int(out, s->watchdog_resets);
        wp5_json_append_cstr(out, "}");
    } else {
        wp5_json_append_null(out);
    }
    wp5_json_append_cstr(out, "}");
}

static bool parse_dst_spec_obj(const char *obj, size_t len, bool fixed, Wp5DstTimeSpec *out) {
    const char *v = NULL; size_t vl = 0;
    int64_t n = 0;
    memset(out, 0, sizeof(*out));
    if (!wp5_json_obj_get(obj, len, "month", &v, &vl) || !wp5_json_parse_int64(v, vl, &n)) return false;
    out->month = (uint8_t)n;
    if (fixed) {
        if (!wp5_json_obj_get(obj, len, "date", &v, &vl) || !wp5_json_parse_int64(v, vl, &n)) return false;
        out->date = (uint8_t)n;
    } else {
        if (!wp5_json_obj_get(obj, len, "week", &v, &vl) || !wp5_json_parse_int64(v, vl, &n)) return false;
        out->week = (uint8_t)n;
        if (!wp5_json_obj_get(obj, len, "weekday", &v, &vl) || !wp5_json_parse_int64(v, vl, &n)) return false;
        out->weekday = (uint8_t)n;
    }
    if (!wp5_json_obj_get(obj, len, "hour", &v, &vl) || !wp5_json_parse_int64(v, vl, &n)) return false;
    out->hour = (uint8_t)n;
    if (wp5_json_obj_get(obj, len, "minute", &v, &vl) && wp5_json_parse_int64(v, vl, &n)) {
        out->minute = (uint8_t)n;
    }
    return true;
}

static void append_ota_info(Wp5JsonBuf *out, const Wp5OtaInfo *info) {
    wp5_json_append_cstr(out, "{\"partitioned\":"); wp5_json_append_bool(out, info->partitioned);
    wp5_json_append_cstr(out, ",\"active_slot\":"); wp5_json_append_int(out, info->active_slot);
    wp5_json_append_cstr(out, ",\"target_slot\":"); wp5_json_append_int(out, info->target_slot);
    wp5_json_append_cstr(out, ",\"tbyb_pending\":"); wp5_json_append_bool(out, info->tbyb_pending);
    wp5_json_append_cstr(out, ",\"slot_size\":"); wp5_json_append_int(out, (int64_t)info->slot_size);
    wp5_json_append_cstr(out, ",\"product_id\":"); wp5_json_append_int(out, info->product_id);
    wp5_json_append_cstr(out, ",\"ota_state\":"); wp5_json_append_str(out, info->ota_state);
    wp5_json_append_cstr(out, ",\"written_pages\":"); wp5_json_append_int(out, info->written_pages);
    wp5_json_append_cstr(out, ",\"total_pages\":"); wp5_json_append_int(out, info->total_pages);
    wp5_json_append_cstr(out, ",\"ext_caps\":"); wp5_json_append_int(out, info->ext_caps);
    wp5_json_append_cstr(out, "}");
}

static void build_err_from_rc(Wp5JsonBuf *out, const char *id_raw, size_t id_len, int rc, const char *msg) {
    if (rc == -ENOTSUP) {
        wp5_proto_build_error(out, id_raw, id_len, wp5_proto_errno_code(rc), "Extended firmware capability not supported");
        return;
    }
    if (rc == -ENOSYS) {
        wp5_proto_build_error(out, id_raw, id_len, wp5_proto_errno_code(rc), "Not supported by device or firmware");
        return;
    }
    wp5_proto_build_error(out, id_raw, id_len, wp5_proto_errno_code(rc), msg);
}

static const char *admin_err_message(int rc, uint8_t st, const char *fallback) {
    if (st != ADMIN_STATUS_OK && st != ADMIN_STATUS_UNKNOWN) {
        return wp5_admin_status_str(st);
    }
    if (rc == -ENOTSUP || rc == -ENOSYS) return "Extended firmware capability not supported";
    if (rc == -ETIMEDOUT) return "Admin command timed out";
    if (rc == -EMSGSIZE)  return "Payload exceeds maximum allowed size";
    if (rc == -ENOMEM)    return "Out of memory";
    if (rc == -EINVAL)    return "Invalid argument";
    return fallback ? fallback : "I2C transfer failed";
}

static void refresh_cached_status_if_stale(Wp5dRuntime *rt, int dev) {
    if (!rt) return;
    if (rt->has_cached_status && rt->cached_status.has_fw_version &&
        rt->cur_model > MODEL_UNKNOWN) {
        return;
    }
    Wp5StatusSnapshot snap;
    if (wp5_read_status(dev, &snap) == 0) {
        rt->cached_status = snap;
        rt->has_cached_status = true;
        if (snap.model > MODEL_UNKNOWN) {
            rt->cur_model = snap.model;
        }
        rt->ota_reboot_grace_until_ms = 0;
    }
}

int wp5d_api_dispatch_line(const char *line, size_t len, const Wp5dAuthConfig *auth,
                           const Wp5PeerCred *cred, Wp5dRuntime *rt, Wp5JsonBuf *out) {
    if (!line || !rt || !out) return -EINVAL;
    if (!wp5_json_validate(line, len) || !wp5_json_is_object(line, len)) {
        wp5_proto_build_error(out, NULL, 0, "EINVAL", "Malformed JSON request");
        return 0;
    }

    const char *id_raw = NULL; size_t id_len = 0;
    (void)wp5_json_obj_get(line, len, "id", &id_raw, &id_len);

    const char *mval = NULL; size_t mlen = 0;
    char *method = NULL;
    if (!wp5_json_obj_get(line, len, "method", &mval, &mlen) ||
        !wp5_json_parse_string(mval, mlen, &method)) {
        wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "Missing or invalid method");
        return 0;
    }

    const Wp5RpcMethodSpec *spec = wp5_proto_find_method(method);
    if (!spec) {
        wp5_proto_build_error(out, id_raw, id_len, "ENOSYS", "Unknown method");
        free(method);
        return 0;
    }

    if (spec->requires_write && !wp5d_auth_peer_can_write(auth, cred)) {
        wp5_proto_build_error(out, id_raw, id_len, "EACCES", "Write permission denied");
        free(method);
        return 0;
    }

    const char *params = "{}"; size_t plen = 2;
    const char *pv = NULL; size_t pvl = 0;
    if (wp5_json_obj_get(line, len, "params", &pv, &pvl)) {
        if (!wp5_json_is_object(pv, pvl) && !wp5_json_is_null(pv, pvl)) {
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "params must be an object");
            free(method);
            return 0;
        }
        if (wp5_json_is_object(pv, pvl)) {
            params = pv;
            plen = pvl;
        }
    }

    int dev = rt->i2c_dev;
    const char *v = NULL; size_t vl = 0;

    if (strcmp(method, "daemon.ping") == 0) {
        const char *mname = (rt->cur_model > MODEL_UNKNOWN && rt->cur_model < wittypi_models_count)
                                ? wittypi_models[rt->cur_model] : "Unknown";
        char fw[32] = "";
        if (rt->has_cached_status && rt->cached_status.has_fw_version) {
            snprintf(fw, sizeof(fw), "%d.%d", rt->cached_status.fw_major, rt->cached_status.fw_minor);
        }
        uint8_t ext_caps = 0;
        if (rt->cur_model > MODEL_UNKNOWN) {
            (void)wp5_probe_ext_caps(dev, &ext_caps, NULL);
        }
        begin_ok(out, id_raw, id_len);
        wp5_json_append_cstr(out, "{\"version\":"); wp5_json_append_str(out, SOFTWARE_VERSION_STR);
        wp5_json_append_cstr(out, ",\"pid\":"); wp5_json_append_int(out, getpid());
        wp5_json_append_cstr(out, ",\"connected\":"); wp5_json_append_bool(out, rt->cur_model > MODEL_UNKNOWN);
        wp5_json_append_cstr(out, ",\"model\":"); wp5_json_append_str(out, mname);
        wp5_json_append_cstr(out, ",\"fw_version\":");
        if (fw[0]) wp5_json_append_str(out, fw); else wp5_json_append_null(out);
        wp5_json_append_cstr(out, ",\"ext_caps\":"); wp5_json_append_int(out, ext_caps);
        wp5_json_append_cstr(out, ",\"ntp_synced\":"); wp5_json_append_bool(out, wp5d_runtime_is_ntp_synced(rt));
        wp5_json_append_cstr(out, ",\"last_rtc_sync_epoch\":");
        if (rt->has_last_rtc_sync) wp5_json_append_int(out, rt->last_rtc_sync_epoch);
        else wp5_json_append_null(out);
        wp5_json_append_cstr(out, "}");
        end_ok(out);
    } else if (strcmp(method, "status.get") == 0) {
        bool fresh = false;
        if (wp5_json_obj_get(params, plen, "fresh", &v, &vl)) {
            (void)wp5_json_parse_bool(v, vl, &fresh);
        }
        if (fresh || !rt->has_cached_status) {
            Wp5StatusSnapshot snap;
            int rc = wp5_read_status(dev, &snap);
            if (rc != 0) {
                build_err_from_rc(out, id_raw, id_len, rc, "Failed to read device status");
                free(method);
                return 0;
            }
            rt->cached_status = snap;
            rt->has_cached_status = true;
            if (snap.model > MODEL_UNKNOWN) {
                rt->cur_model = snap.model;
            }
        }
        begin_ok(out, id_raw, id_len);
        append_status(out, &rt->cached_status);
        end_ok(out);
    } else if (strcmp(method, "rtc.get") == 0) {
        DateTime dt;
        if (!get_rtc_time(&dt)) {
            wp5_proto_build_error(out, id_raw, id_len, "EIO", "Failed to read RTC time");
        } else {
            begin_ok(out, id_raw, id_len);
            wp5_json_append_cstr(out, "{\"valid\":"); wp5_json_append_bool(out, is_time_valid(&dt));
            wp5_json_append_cstr(out, ",\"rtc_time\":"); append_datetime(out, &dt);
            wp5_json_append_cstr(out, "}");
            end_ok(out);
        }
    } else if (strcmp(method, "rtc.sync") == 0) {
        char *dir = NULL;
        if (!wp5_json_obj_get(params, plen, "direction", &v, &vl) ||
            !wp5_json_parse_string(v, vl, &dir)) {
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "Missing direction (to-rtc|to-sys|network)");
        } else {
            bool ok = false;
            bool wrote_rtc = false;
            if (strcmp(dir, "to-rtc") == 0) {
                ok = system_to_rtc();
                wrote_rtc = ok;
            } else if (strcmp(dir, "to-sys") == 0) {
                ok = rtc_to_system();
            } else if (strcmp(dir, "network") == 0) {
                ok = network_to_system_and_rtc();
                wrote_rtc = ok;
            } else {
                wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "Invalid direction");
                free(dir); free(method); return 0;
            }
            free(dir);
            if (!ok) {
                wp5_proto_build_error(out, id_raw, id_len, "EIO", "RTC synchronization failed");
            } else {
                if (wrote_rtc) {
                    rt->has_last_rtc_sync = true;
                    rt->last_rtc_sync_epoch = (int64_t)wp5d_runtime_wall_time(rt);
                }
                rt->has_cached_status = false;
                begin_ok(out, id_raw, id_len);
                wp5_json_append_cstr(out, "{\"synced\":true}");
                end_ok(out);
            }
        }
    } else if (strcmp(method, "alarm.get") == 0) {
        Wp5StatusSnapshot snap;
        int rc = wp5_read_status(dev, &snap);
        if (rc != 0) {
            build_err_from_rc(out, id_raw, id_len, rc, "Failed to read alarms");
        } else {
            begin_ok(out, id_raw, id_len);
            wp5_json_append_cstr(out, "{\"startup\":"); append_alarm(out, &snap.startup_alarm);
            wp5_json_append_cstr(out, ",\"shutdown\":"); append_alarm(out, &snap.shutdown_alarm);
            wp5_json_append_cstr(out, "}");
            end_ok(out);
        }
    } else if (strcmp(method, "alarm.set") == 0) {
        char *which = NULL;
        int64_t day = 0, hour = 0, minute = 0, second = 0;
        if (!wp5_json_obj_get(params, plen, "which", &v, &vl) || !wp5_json_parse_string(v, vl, &which) ||
            !wp5_json_obj_get(params, plen, "day", &v, &vl) || !wp5_json_parse_int64(v, vl, &day) ||
            !wp5_json_obj_get(params, plen, "hour", &v, &vl) || !wp5_json_parse_int64(v, vl, &hour) ||
            !wp5_json_obj_get(params, plen, "minute", &v, &vl) || !wp5_json_parse_int64(v, vl, &minute) ||
            !wp5_json_obj_get(params, plen, "second", &v, &vl) || !wp5_json_parse_int64(v, vl, &second) ||
            day < 1 || day > 31 || hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) {
            free(which);
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "Invalid alarm parameters");
        } else {
            bool ok = false;
            if (strcmp(which, "startup") == 0) {
                ok = set_startup_time((uint8_t)day, (uint8_t)hour, (uint8_t)minute, (uint8_t)second);
            } else if (strcmp(which, "shutdown") == 0) {
                ok = set_shutdown_time((uint8_t)day, (uint8_t)hour, (uint8_t)minute, (uint8_t)second);
            } else {
                free(which);
                wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "which must be startup or shutdown");
                free(method); return 0;
            }
            free(which);
            if (!ok) wp5_proto_build_error(out, id_raw, id_len, "EIO", "Failed to set alarm");
            else {
                rt->has_cached_status = false;
                begin_ok(out, id_raw, id_len); wp5_json_append_cstr(out, "{\"set\":true}"); end_ok(out);
            }
        }
    } else if (strcmp(method, "alarm.clear") == 0) {
        char *which = NULL;
        if (!wp5_json_obj_get(params, plen, "which", &v, &vl) || !wp5_json_parse_string(v, vl, &which)) {
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "Missing which (startup|shutdown|both)");
        } else {
            bool ok = false;
            if (strcmp(which, "startup") == 0) ok = clear_startup_time();
            else if (strcmp(which, "shutdown") == 0) ok = clear_shutdown_time();
            else if (strcmp(which, "both") == 0) ok = clear_startup_time() && clear_shutdown_time();
            else {
                free(which);
                wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "which must be startup, shutdown, or both");
                free(method); return 0;
            }
            free(which);
            if (!ok) wp5_proto_build_error(out, id_raw, id_len, "EIO", "Failed to clear alarm");
            else {
                rt->has_cached_status = false;
                begin_ok(out, id_raw, id_len); wp5_json_append_cstr(out, "{\"cleared\":true}"); end_ok(out);
            }
        }
    } else if (strcmp(method, "config.get") == 0) {
        if (wp5_json_obj_get(params, plen, "key", &v, &vl)) {
            char *key = NULL;
            if (!wp5_json_parse_string(v, vl, &key)) {
                wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "Invalid key");
            } else {
                Wp5ConfigValue val;
                int rc = wp5_config_get_key(dev, key, &val);
                if (rc != 0) {
                    build_err_from_rc(out, id_raw, id_len, rc, "Failed to read config key");
                } else {
                    begin_ok(out, id_raw, id_len);
                    wp5_json_append_cstr(out, "{\"key\":"); wp5_json_append_str(out, key);
                    wp5_json_append_cstr(out, ",\"value\":"); append_cfg_val(out, &val);
                    wp5_json_append_cstr(out, "}");
                    end_ok(out);
                }
                free(key);
            }
        } else {
            Wp5ConfigEntry entries[32];
            size_t count = 0;
            int rc = wp5_config_get_all(dev, entries, 32, &count);
            if (rc != 0) {
                build_err_from_rc(out, id_raw, id_len, rc, "Failed to read configuration");
            } else {
                begin_ok(out, id_raw, id_len);
                wp5_json_append_cstr(out, "{");
                for (size_t i = 0; i < count; ++i) {
                    if (i > 0) wp5_json_append_cstr(out, ",");
                    wp5_json_append_str(out, entries[i].key);
                    wp5_json_append_cstr(out, ":");
                    append_cfg_val(out, &entries[i].value);
                }
                wp5_json_append_cstr(out, "}");
                end_ok(out);
            }
        }
    } else if (strcmp(method, "config.set") == 0) {
        char *key = NULL;
        const char *vv = NULL; size_t vvl = 0;
        if (!wp5_json_obj_get(params, plen, "key", &v, &vl) || !wp5_json_parse_string(v, vl, &key) ||
            !wp5_json_obj_get(params, plen, "value", &vv, &vvl)) {
            free(key);
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "Missing key or value");
        } else {
            Wp5ConfigValue val = {0};
            double dv = 0.0;
            int64_t iv = 0;
            const Wp5ConfigKeySpec *cspec = wp5_config_find_key(key);
            bool parsed = false;
            if (cspec && cspec->type == WP5_CFG_FLOAT) {
                if (wp5_json_parse_double(vv, vvl, &dv)) {
                    val.type = WP5_CFG_FLOAT;
                    val.float_val = (float)dv;
                    parsed = true;
                }
            } else {
                if (wp5_json_parse_int64(vv, vvl, &iv)) {
                    val.type = WP5_CFG_INT;
                    val.int_val = (int)iv;
                    parsed = true;
                }
            }
            if (!cspec) {
                wp5_proto_build_error(out, id_raw, id_len, "ENOENT", "Unknown config key");
            } else if (!parsed) {
                wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "Invalid value type");
            } else {
                int rc = wp5_config_set_key(dev, key, &val);
                if (rc != 0) {
                    build_err_from_rc(out, id_raw, id_len, rc, "Failed to set config key");
                } else {
                    rt->has_cached_status = false;
                    begin_ok(out, id_raw, id_len);
                    wp5_json_append_cstr(out, "{\"key\":"); wp5_json_append_str(out, key);
                    wp5_json_append_cstr(out, ",\"value\":"); append_cfg_val(out, &val);
                    wp5_json_append_cstr(out, "}");
                    end_ok(out);
                }
            }
            free(key);
        }
    } else if (strcmp(method, "dst.get") == 0) {
        Wp5DstRule rule = {0};
        bool applied = false;
        if (!wp5_read_dst_settings(&rule, &applied)) {
            wp5_proto_build_error(out, id_raw, id_len, "EIO", "Failed to read DST settings");
        } else {
            begin_ok(out, id_raw, id_len);
            append_dst_rule(out, &rule, applied);
            end_ok(out);
        }
    } else if (strcmp(method, "dst.disable") == 0) {
        Wp5DstRule off = {0};
        if (!wp5_set_dst_settings(&off)) {
            wp5_proto_build_error(out, id_raw, id_len, "EIO", "Failed to disable DST");
        } else {
            rt->has_cached_status = false;
            begin_ok(out, id_raw, id_len); wp5_json_append_cstr(out, "{\"enabled\":false}"); end_ok(out);
        }
    } else if (strcmp(method, "dst.set") == 0) {
        Wp5DstRule rule = {0};
        bool ok_rule = false;
        if (wp5_json_obj_get(params, plen, "preset", &v, &vl)) {
            char *preset = NULL;
            if (wp5_json_parse_string(v, vl, &preset)) {
                if (strcasecmp(preset, "cet") == 0) { wp5_dst_central_europe_rule(&rule); ok_rule = true; }
                else if (strcasecmp(preset, "wet") == 0) { wp5_dst_western_europe_rule(&rule); ok_rule = true; }
                else if (strcasecmp(preset, "eet") == 0) { wp5_dst_eastern_europe_rule(&rule); ok_rule = true; }
                else if (strcasecmp(preset, "us") == 0) { wp5_dst_us_rule(&rule); ok_rule = true; }
                free(preset);
            }
        } else {
            int64_t off_min = 0;
            bool fixed = false;
            const char *bobj = NULL, *eobj = NULL;
            size_t blen = 0, elen = 0;
            if (wp5_json_obj_get(params, plen, "offset_minutes", &v, &vl) && wp5_json_parse_int64(v, vl, &off_min) &&
                wp5_json_obj_get(params, plen, "begin", &bobj, &blen) &&
                wp5_json_obj_get(params, plen, "end", &eobj, &elen)) {
                if (wp5_json_obj_get(params, plen, "fixed_date", &v, &vl)) {
                    (void)wp5_json_parse_bool(v, vl, &fixed);
                }
                rule.offset_minutes = (uint8_t)off_min;
                rule.fixed_date = fixed;
                if (parse_dst_spec_obj(bobj, blen, fixed, &rule.begin) &&
                    parse_dst_spec_obj(eobj, elen, fixed, &rule.end) &&
                    wp5_dst_rule_valid(&rule)) {
                    ok_rule = true;
                }
            }
        }
        if (!ok_rule) {
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "Invalid DST rule or preset");
        } else if (!wp5_set_dst_settings(&rule)) {
            wp5_proto_build_error(out, id_raw, id_len, "EIO", "Failed to apply DST rule");
        } else {
            rt->has_cached_status = false;
            begin_ok(out, id_raw, id_len); wp5_json_append_cstr(out, "{\"enabled\":true}"); end_ok(out);
        }
    } else if (strcmp(method, "schedule.list") == 0) {
        char **names = NULL;
        size_t count = 0;
        int rc = wp5_list_remote_files(dev, DIRECTORY_SCHEDULE, &names, &count);
        if (rc != 0) {
            build_err_from_rc(out, id_raw, id_len, rc, "Failed to list schedule files");
        } else {
            begin_ok(out, id_raw, id_len);
            wp5_json_append_cstr(out, "{\"files\":[");
            for (size_t i = 0; i < count; ++i) {
                if (i > 0) wp5_json_append_cstr(out, ",");
                wp5_json_append_str(out, names[i]);
            }
            wp5_json_append_cstr(out, "]}");
            end_ok(out);
            wp5_free_string_list(names, count);
        }
    } else if (strcmp(method, "schedule.upload") == 0) {
        char *fname = NULL, *b64 = NULL;
        uint8_t *data = NULL;
        size_t data_len = 0;
        if (!wp5_json_obj_get(params, plen, "filename", &v, &vl) || !wp5_json_parse_string(v, vl, &fname) ||
            !wp5_json_obj_get(params, plen, "content_base64", &v, &vl) || !wp5_json_parse_string(v, vl, &b64)) {
            free(fname); free(b64);
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "Missing filename or content_base64");
        } else if (wp5_base64_decode(b64, strlen(b64), &data, &data_len) != 0) {
            free(fname); free(b64);
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "Invalid base64 content");
        } else {
            uint8_t st = ADMIN_STATUS_UNKNOWN;
            int rc = wp5_upload_schedule_buffer(dev, fname, data, data_len, &st);
            if (rc != 0) {
                build_err_from_rc(out, id_raw, id_len, rc,
                                  admin_err_message(rc, st, "Failed to upload schedule file"));
            } else {
                begin_ok(out, id_raw, id_len);
                wp5_json_append_cstr(out, "{\"filename\":"); wp5_json_append_str(out, fname);
                wp5_json_append_cstr(out, ",\"bytes\":"); wp5_json_append_int(out, (int64_t)data_len);
                wp5_json_append_cstr(out, "}");
                end_ok(out);
            }
            free(data); free(fname); free(b64);
        }
    } else if (strcmp(method, "schedule.activate") == 0) {
        char *fname = NULL;
        if (!wp5_json_obj_get(params, plen, "filename", &v, &vl) || !wp5_json_parse_string(v, vl, &fname)) {
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "Missing filename");
        } else {
            uint8_t st = ADMIN_STATUS_UNKNOWN;
            int rc = wp5_activate_schedule(dev, fname, &st);
            if (rc != 0) {
                build_err_from_rc(out, id_raw, id_len, rc,
                                  admin_err_message(rc, st, "Failed to activate schedule file"));
            } else {
                rt->has_cached_status = false;
                begin_ok(out, id_raw, id_len);
                wp5_json_append_cstr(out, "{\"activated\":"); wp5_json_append_str(out, fname);
                wp5_json_append_cstr(out, "}");
                end_ok(out);
            }
            free(fname);
        }
    } else if (strcmp(method, "schedule.download") == 0 || strcmp(method, "log.download") == 0) {
        bool is_log = (strcmp(method, "log.download") == 0);
        char *fname = NULL;
        if (wp5_json_obj_get(params, plen, "filename", &v, &vl)) {
            (void)wp5_json_parse_string(v, vl, &fname);
        }
        if (!fname && is_log) {
            fname = strdup("WittyPi5.log");
        }
        if (!fname) {
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "Missing filename");
        } else {
            uint8_t *data = NULL;
            size_t data_len = 0;
            uint8_t st = ADMIN_STATUS_UNKNOWN;
            uint8_t dir = is_log ? DIRECTORY_LOG : DIRECTORY_SCHEDULE;
            int rc = wp5_download_remote_buffer(dev, dir, fname, &data, &data_len,
                                                WP5_OPS_MAX_DOWNLOAD_BYTES, &st);
            if (rc != 0) {
                build_err_from_rc(out, id_raw, id_len, rc,
                                  admin_err_message(rc, st, "I2C stream read or CRC verification failed"));
            } else {
                char *b64 = NULL;
                size_t b64_len = 0;
                if (wp5_base64_encode(data, data_len, &b64, &b64_len) != 0) {
                    wp5_proto_build_error(out, id_raw, id_len, "EIO", "Base64 encode failed");
                } else {
                    begin_ok(out, id_raw, id_len);
                    wp5_json_append_cstr(out, "{\"filename\":"); wp5_json_append_str(out, fname);
                    wp5_json_append_cstr(out, ",\"bytes\":"); wp5_json_append_int(out, (int64_t)data_len);
                    wp5_json_append_cstr(out, ",\"content_base64\":"); wp5_json_append_str_len(out, b64, b64_len);
                    wp5_json_append_cstr(out, "}");
                    end_ok(out);
                    free(b64);
                }
                free(data);
            }
            free(fname);
        }
    } else if (strcmp(method, "log.live") == 0) {
        uint8_t *data = NULL;
        size_t data_len = 0;
        uint8_t st = ADMIN_STATUS_UNKNOWN;
        int rc = wp5_download_ram_log(dev, &data, &data_len, &st);
        if (rc != 0) {
            build_err_from_rc(out, id_raw, id_len, rc,
                              admin_err_message(rc, st, "Failed to read live RAM log"));
        } else {
            char *b64 = NULL;
            size_t b64_len = 0;
            if (wp5_base64_encode(data, data_len, &b64, &b64_len) != 0) {
                wp5_proto_build_error(out, id_raw, id_len, "EIO", "Base64 encode failed");
            } else {
                begin_ok(out, id_raw, id_len);
                wp5_json_append_cstr(out, "{\"bytes\":"); wp5_json_append_int(out, (int64_t)data_len);
                wp5_json_append_cstr(out, ",\"content_base64\":"); wp5_json_append_str_len(out, b64, b64_len);
                wp5_json_append_cstr(out, "}");
                end_ok(out);
                free(b64);
            }
            free(data);
        }
    } else if (strcmp(method, "log.tail") == 0) {
        int64_t kb = 8;
        if (wp5_json_obj_get(params, plen, "kb", &v, &vl)) {
            if (!wp5_json_parse_int64(v, vl, &kb) || kb < 0 || kb > 255) {
                wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "kb must be an integer 0..255");
                free(method);
                return 0;
            }
        }
        uint8_t *data = NULL;
        size_t data_len = 0;
        uint8_t st = ADMIN_STATUS_UNKNOWN;
        int rc = wp5_download_log_tail(dev, (uint8_t)kb, &data, &data_len, &st);
        if (rc != 0) {
            build_err_from_rc(out, id_raw, id_len, rc,
                              admin_err_message(rc, st, "Failed to read log tail"));
        } else {
            char *b64 = NULL;
            size_t b64_len = 0;
            if (wp5_base64_encode(data, data_len, &b64, &b64_len) != 0) {
                wp5_proto_build_error(out, id_raw, id_len, "EIO", "Base64 encode failed");
            } else {
                begin_ok(out, id_raw, id_len);
                wp5_json_append_cstr(out, "{\"kb\":"); wp5_json_append_int(out, kb);
                wp5_json_append_cstr(out, ",\"bytes\":"); wp5_json_append_int(out, (int64_t)data_len);
                wp5_json_append_cstr(out, ",\"content_base64\":"); wp5_json_append_str_len(out, b64, b64_len);
                wp5_json_append_cstr(out, "}");
                end_ok(out);
                free(b64);
            }
            free(data);
        }
    } else if (strcmp(method, "log.truncate") == 0) {
        uint8_t st = ADMIN_STATUS_UNKNOWN;
        int rc = wp5_truncate_log(dev, &st);
        if (rc != 0) {
            build_err_from_rc(out, id_raw, id_len, rc,
                              admin_err_message(rc, st, "Failed to truncate log"));
        } else {
            begin_ok(out, id_raw, id_len);
            wp5_json_append_cstr(out, "{\"truncated\":true}");
            end_ok(out);
        }
    } else if (strcmp(method, "schedule.delete") == 0) {
        char *fname = NULL;
        if (!wp5_json_obj_get(params, plen, "filename", &v, &vl) || !wp5_json_parse_string(v, vl, &fname)) {
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "Missing filename");
        } else {
            uint8_t st = ADMIN_STATUS_UNKNOWN;
            int rc = wp5_delete_schedule(dev, fname, &st);
            if (rc != 0) {
                build_err_from_rc(out, id_raw, id_len, rc,
                                  admin_err_message(rc, st, "Failed to delete schedule file"));
            } else {
                begin_ok(out, id_raw, id_len);
                wp5_json_append_cstr(out, "{\"deleted\":"); wp5_json_append_str(out, fname);
                wp5_json_append_cstr(out, "}");
                end_ok(out);
            }
            free(fname);
        }
    } else if (strcmp(method, "schedule.purge") == 0) {
        uint8_t st = ADMIN_STATUS_UNKNOWN;
        int rc = wp5_exec_admin_op(dev, "purge_script", &st);
        if (rc != 0) {
            build_err_from_rc(out, id_raw, id_len, rc,
                              admin_err_message(rc, st, "Failed to purge schedule"));
        } else {
            rt->has_cached_status = false;
            begin_ok(out, id_raw, id_len); wp5_json_append_cstr(out, "{\"purged\":true}"); end_ok(out);
        }
    } else if (strcmp(method, "admin.exec") == 0) {
        char *op = NULL;
        if (!wp5_json_obj_get(params, plen, "op", &v, &vl) || !wp5_json_parse_string(v, vl, &op)) {
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "Missing op");
        } else {
            uint8_t st = ADMIN_STATUS_UNKNOWN;
            int rc = wp5_exec_admin_op(dev, op, &st);
            if (rc != 0) {
                build_err_from_rc(out, id_raw, id_len, rc,
                                  admin_err_message(rc, st, "Failed to execute admin command"));
            } else {
                rt->has_cached_status = false;
                begin_ok(out, id_raw, id_len);
                wp5_json_append_cstr(out, "{\"op\":"); wp5_json_append_str(out, op);
                wp5_json_append_cstr(out, ",\"admin_status\":"); wp5_json_append_int(out, st);
                wp5_json_append_cstr(out, "}");
                end_ok(out);
            }
            free(op);
        }
    } else if (strcmp(method, "power.notify") == 0) {
        char *action = NULL;
        if (!wp5_json_obj_get(params, plen, "action", &v, &vl) || !wp5_json_parse_string(v, vl, &action)) {
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "Missing action (poweroff|reboot)");
        } else {
            int val = 0;
            if (strcmp(action, "poweroff") == 0) val = ADMIN_RPI_POWERING_OFF;
            else if (strcmp(action, "reboot") == 0) val = ADMIN_RPI_REBOOTING;
            else {
                free(action);
                wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "action must be poweroff or reboot");
                free(method); return 0;
            }
            if (wp5d_runtime_is_ntp_synced(rt)) {
                if (system_to_rtc()) {
                    rt->has_last_rtc_sync = true;
                    rt->last_rtc_sync_epoch = (int64_t)wp5d_runtime_wall_time(rt);
                    rt->has_cached_status = false;
                    print_log("Synced NTP-disciplined system clock to RTC before %s.\n", action);
                } else {
                    print_log("Warning: failed syncing system clock to RTC before %s; proceeding.\n", action);
                }
            }
            if (!i2c_set(dev, I2C_ADMIN_SHUTDOWN, (uint8_t)val)) {
                wp5_proto_build_error(out, id_raw, id_len, "EIO", "Failed to notify Witty Pi");
            } else {
                rt->power_notify_received = true;
                rt->power_notify_action = val;
                begin_ok(out, id_raw, id_len);
                wp5_json_append_cstr(out, "{\"action\":"); wp5_json_append_str(out, action);
                wp5_json_append_cstr(out, ",\"code\":"); wp5_json_append_int(out, val);
                wp5_json_append_cstr(out, "}");
                end_ok(out);
            }
            free(action);
        }
    } else if (strcmp(method, "firmware.info") == 0) {
        Wp5OtaInfo info;
        uint8_t st = ADMIN_STATUS_UNKNOWN;
        int rc = wp5_ota_get_info(dev, &info, &st);
        if (rc != 0) {
            build_err_from_rc(out, id_raw, id_len, rc,
                              admin_err_message(rc, st, "Failed to query firmware OTA info"));
        } else {
            refresh_cached_status_if_stale(rt, dev);
            begin_ok(out, id_raw, id_len);
            append_ota_info(out, &info);
            end_ok(out);
        }
    } else if (strcmp(method, "firmware.ota_begin") == 0) {
        int64_t product_id = -1;
        int64_t image_size = -1;
        char *sha_hex = NULL;
        bool require_tbyb = true;
        if (!wp5_json_obj_get(params, plen, "product_id", &v, &vl) ||
            !wp5_json_parse_int64(v, vl, &product_id) || product_id < 0 || product_id > 255) {
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "product_id must be an integer 0..255");
            free(method); return 0;
        }
        if (!wp5_json_obj_get(params, plen, "image_size", &v, &vl) ||
            !wp5_json_parse_int64(v, vl, &image_size) ||
            image_size < (int64_t)WP5_OTA_MIN_IMAGE_SIZE ||
            image_size > (int64_t)WP5_OTA_MAX_IMAGE_SIZE) {
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "image_size out of valid range");
            free(method); return 0;
        }
        if (!wp5_json_obj_get(params, plen, "sha256", &v, &vl) ||
            !wp5_json_parse_string(v, vl, &sha_hex)) {
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "Missing sha256 hex digest");
            free(method); return 0;
        }
        uint8_t sha[WP5_SHA256_DIGEST_SIZE];
        if (!wp5_sha256_from_hex(sha_hex, sha)) {
            free(sha_hex);
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "sha256 must be 64 hex characters");
            free(method); return 0;
        }
        free(sha_hex);
        if (wp5_json_obj_get(params, plen, "require_tbyb", &v, &vl)) {
            if (!wp5_json_parse_bool(v, vl, &require_tbyb)) {
                wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "require_tbyb must be a boolean");
                free(method); return 0;
            }
        }
        uint8_t st = ADMIN_STATUS_UNKNOWN;
        int rc = wp5_ota_begin(dev, (uint8_t)product_id, (uint32_t)image_size, sha, require_tbyb, &st);
        if (rc != 0) {
            build_err_from_rc(out, id_raw, id_len, rc,
                              admin_err_message(rc, st, "OTA begin failed"));
        } else {
            rt->ota_active = true;
            rt->ota_last_rpc_mono_ms = wp5d_runtime_mono_ms(rt);
            begin_ok(out, id_raw, id_len);
            wp5_json_append_cstr(out, "{\"started\":true}");
            end_ok(out);
        }
    } else if (strcmp(method, "firmware.ota_write_page") == 0) {
        int64_t page_index = -1;
        char *data_b64 = NULL;
        if (!wp5_json_obj_get(params, plen, "page_index", &v, &vl) ||
            !wp5_json_parse_int64(v, vl, &page_index) || page_index < 0 || page_index > 255) {
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "page_index must be an integer 0..255");
            free(method); return 0;
        }
        if (!wp5_json_obj_get(params, plen, "data_b64", &v, &vl) ||
            !wp5_json_parse_string(v, vl, &data_b64)) {
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "Missing data_b64");
            free(method); return 0;
        }
        uint8_t *page_data = NULL;
        size_t page_len = 0;
        int drc = wp5_base64_decode(data_b64, strlen(data_b64), &page_data, &page_len);
        free(data_b64);
        if (drc != 0 || page_len == 0u || page_len > WP5_OTA_PAGE_SIZE) {
            free(page_data);
            wp5_proto_build_error(out, id_raw, id_len, "EINVAL", "data_b64 must decode to 1..4096 bytes");
            free(method); return 0;
        }
        uint8_t st = ADMIN_STATUS_UNKNOWN;
        int rc = wp5_ota_write_page(dev, (uint16_t)page_index, page_data, (uint16_t)page_len, &st);
        free(page_data);
        if (rc != 0) {
            build_err_from_rc(out, id_raw, id_len, rc,
                              admin_err_message(rc, st, "OTA page write failed"));
        } else {
            rt->ota_last_rpc_mono_ms = wp5d_runtime_mono_ms(rt);
            begin_ok(out, id_raw, id_len);
            wp5_json_append_cstr(out, "{\"page_index\":"); wp5_json_append_int(out, page_index);
            wp5_json_append_cstr(out, ",\"bytes\":"); wp5_json_append_int(out, (int64_t)page_len);
            wp5_json_append_cstr(out, "}");
            end_ok(out);
        }
    } else if (strcmp(method, "firmware.ota_verify") == 0) {
        rt->ota_last_rpc_mono_ms = wp5d_runtime_mono_ms(rt);
        uint8_t st = ADMIN_STATUS_UNKNOWN;
        int rc = wp5_ota_verify(dev, &st);
        if (rc != 0) {
            build_err_from_rc(out, id_raw, id_len, rc,
                              admin_err_message(rc, st, "OTA verify failed"));
        } else {
            begin_ok(out, id_raw, id_len);
            wp5_json_append_cstr(out, "{\"verified\":true}");
            end_ok(out);
        }
    } else if (strcmp(method, "firmware.ota_apply") == 0) {
        uint8_t st = ADMIN_STATUS_UNKNOWN;
        int rc = wp5_ota_apply(dev, &st);
        if (rc != 0) {
            build_err_from_rc(out, id_raw, id_len, rc,
                              admin_err_message(rc, st, "OTA apply failed"));
        } else {
            rt->ota_active = false;
            rt->ota_reboot_grace_until_ms = wp5d_runtime_mono_ms(rt) + WP5D_OTA_REBOOT_GRACE_MS;
            rt->has_cached_status = false;
            begin_ok(out, id_raw, id_len);
            wp5_json_append_cstr(out, "{\"applied\":true}");
            end_ok(out);
        }
    } else if (strcmp(method, "firmware.ota_commit") == 0) {
        uint8_t st = ADMIN_STATUS_UNKNOWN;
        int rc = wp5_ota_commit(dev, &st);
        if (rc != 0) {
            build_err_from_rc(out, id_raw, id_len, rc,
                              admin_err_message(rc, st, "OTA commit failed"));
        } else {
            rt->ota_active = false;
            rt->has_cached_status = false;
            Wp5OtaInfo info;
            uint8_t ist = ADMIN_STATUS_UNKNOWN;
            bool got_info = (wp5_ota_get_info(dev, &info, &ist) == 0);
            refresh_cached_status_if_stale(rt, dev);
            begin_ok(out, id_raw, id_len);
            if (got_info) {
                append_ota_info(out, &info);
            } else {
                wp5_json_append_cstr(out, "{\"committed\":true}");
            }
            end_ok(out);
        }
    } else if (strcmp(method, "firmware.ota_abort") == 0) {
        uint8_t st = ADMIN_STATUS_UNKNOWN;
        int rc = wp5_ota_abort(dev, &st);
        rt->ota_active = false;
        if (rc != 0) {
            build_err_from_rc(out, id_raw, id_len, rc,
                              admin_err_message(rc, st, "OTA abort failed"));
        } else {
            begin_ok(out, id_raw, id_len);
            wp5_json_append_cstr(out, "{\"aborted\":true}");
            end_ok(out);
        }
    }

    free(method);
    return 0;
}

static void accept_clients(Wp5dApiServer *srv) {
    uint64_t now = now_mono_ms();
    while (true) {
        int cfd = accept4(srv->listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (errno == EINTR) continue;
            break;
        }

        int slot = -1;
        for (int i = 0; i < WP5D_MAX_CLIENTS; ++i) {
            if (srv->clients[i].fd < 0) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            Wp5JsonBuf eb;
            wp5_json_init(&eb);
            wp5_proto_build_error(&eb, NULL, 0, "EBUSY", "Too many concurrent clients");
            if (eb.data) (void)wp5_proto_write_line(cfd, eb.data, eb.len);
            wp5_json_free(&eb);
            close(cfd);
            continue;
        }

        Wp5PeerCred cred = {0};
        if (!get_peer_cred(&srv->auth, cfd, &cred)) {
            close(cfd);
            continue;
        }

        Wp5dClient *c = &srv->clients[slot];
        memset(c, 0, sizeof(*c));
        c->fd = cfd;
        c->cred = cred;
        c->last_active_ms = now;
    }
}

static void process_client_read(Wp5dApiServer *srv, Wp5dClient *c, Wp5dRuntime *rt) {
    char tmp[4096];
    while (true) {
        ssize_t n = read(c->fd, tmp, sizeof(tmp));
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            close_client(c);
            return;
        }
        if (n == 0) {
            close_client(c);
            return;
        }
        c->last_active_ms = now_mono_ms();

        for (ssize_t i = 0; i < n; ++i) {
            char ch = tmp[i];
            if (ch == '\n') {
                if (c->overflow) {
                    Wp5JsonBuf eb;
                    wp5_json_init(&eb);
                    wp5_proto_build_error(&eb, NULL, 0, "EMSGSIZE", "Request line exceeds 64 KiB limit");
                    if (eb.data) (void)wp5_proto_write_line(c->fd, eb.data, eb.len);
                    wp5_json_free(&eb);
                    close_client(c);
                    return;
                }
                if (c->len > 0) {
                    Wp5JsonBuf resp;
                    wp5_json_init(&resp);
                    (void)wp5d_api_dispatch_line(c->buf, c->len, &srv->auth, &c->cred, rt, &resp);
                    int wrc = 0;
                    if (resp.data && !resp.oom) {
                        wrc = wp5_proto_write_line(c->fd, resp.data, resp.len);
                    }
                    c->last_active_ms = now_mono_ms();
                    wp5_json_free(&resp);
                    c->len = 0;
                    if (wrc != 0) {
                        close_client(c);
                        return;
                    }
                }
                continue;
            }
            if (c->overflow) {
                continue;
            }
            if (c->len >= WP5_PROTO_MAX_REQ_BYTES) {
                c->overflow = true;
                c->len = 0;
                continue;
            }
            if (c->len + 1 >= c->cap) {
                size_t new_cap = c->cap ? c->cap * 2 : 1024;
                if (new_cap > WP5_PROTO_MAX_REQ_BYTES + 1) {
                    new_cap = WP5_PROTO_MAX_REQ_BYTES + 1;
                }
                char *nb = (char *)realloc(c->buf, new_cap);
                if (!nb) {
                    close_client(c);
                    return;
                }
                c->buf = nb;
                c->cap = new_cap;
            }
            c->buf[c->len++] = ch;
        }
    }
}

void wp5d_api_handle_events(Wp5dApiServer *srv, const struct pollfd *pfds, const int *client_map,
                            int start_idx, int count, Wp5dRuntime *rt) {
    if (!srv || srv->listen_fd < 0) return;

    for (int i = start_idx; i < start_idx + count; ++i) {
        if (pfds[i].revents == 0) continue;
        if (client_map[i] < 0) {
            if (pfds[i].revents & POLLIN) {
                accept_clients(srv);
            }
        } else {
            int slot = client_map[i];
            Wp5dClient *c = &srv->clients[slot];
            if (c->fd < 0) continue;
            if (pfds[i].revents & (POLLIN | POLLHUP)) {
                process_client_read(srv, c, rt);
            } else if (pfds[i].revents & (POLLERR | POLLNVAL)) {
                close_client(c);
            }
        }
    }

    uint64_t now = now_mono_ms();
    for (int i = 0; i < WP5D_MAX_CLIENTS; ++i) {
        Wp5dClient *c = &srv->clients[i];
        if (c->fd >= 0 && now - c->last_active_ms > WP5D_CLIENT_IDLE_TIMEOUT_MS) {
            close_client(c);
        }
    }
}
