#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>
#include <ctype.h>

#include "wp5d_api.h"
#include "wp5dst.h"
#include "wp5lib.h"
#include "wp5rpc.h"


#define ADMIN_TURN_RPI_OFF      1
#define ADMIN_RPI_POWERING_OFF  2
#define ADMIN_RPI_REBOOTING     3

#define SHUTDOWN_CMD            "sudo shutdown -h now"

#define PID_FILE_PATH           "/run/wp5d.pid"


typedef struct {
    const char *pid_file;
    const char *socket_path;
    const char *write_group;
    bool disable_socket;
    int tick_interval_ms; /* <= 0 defaults to 1000 ms */
    void (*poll_sleep_fn)(void *ctx);
    void (*shutdown_fn)(void *ctx);
    void (*on_ready_fn)(void *ctx);
    void *ctx;
    int max_iterations; /* <= 0 means run indefinitely */
    Wp5dAuthConfig auth_override;
    bool has_auth_override;
    bool has_rtc_sync_interval;
    int64_t rtc_sync_interval_sec;
    bool has_rtc_drift_threshold;
    int64_t rtc_drift_threshold_sec;
    bool (*ntp_synced_fn)(void *ctx);
    uint64_t (*mono_ms_fn)(void *ctx);
    time_t (*wall_time_fn)(void *ctx);
} Wp5dConfig;


static volatile sig_atomic_t g_stop_requested = 0;
static volatile sig_atomic_t g_stop_signal = 0;
static int g_sig_pipe[2] = {-1, -1};


/**
 * Request graceful shutdown (safe from signal handlers and other threads).
 */
static void wp5d_request_stop(void) {
    g_stop_requested = 1;
    if (g_sig_pipe[1] >= 0) {
        char b = 1;
        ssize_t r = write(g_sig_pipe[1], &b, 1);
        (void)r;
    }
}


/**
 * Async-signal-safe signal handler for SIGINT and SIGTERM.
 */
static void handle_signal(int signum) {
    g_stop_signal = signum;
    wp5d_request_stop();
}


/**
 * Remove the PID file only if it still contains own_pid.
 */
static void remove_pid_file_if_owned(const char *pid_file, pid_t own_pid) {
    if (!pid_file) {
        return;
    }
    FILE *fp = fopen(pid_file, "r");
    if (fp == NULL) {
        return;
    }
    char line[32];
    pid_t file_pid = 0;
    if (fgets(line, sizeof(line), fp) != NULL) {
        file_pid = (pid_t)atoi(line);
    }
    fclose(fp);
    if (file_pid == own_pid) {
        unlink(pid_file);
    }
}


static void default_shutdown(void *ctx) {
    (void)ctx;
    int rc = system(SHUTDOWN_CMD);
    (void)rc;
}


static int detect_wittypi_model(int i2c_dev) {
    if (i2c_dev < 0) {
        return MODEL_UNKNOWN;
    }

    int fw_id = i2c_get(i2c_dev, I2C_FW_ID);
    switch (fw_id) {
        case FW_ID_WITTYPI_5:
            return MODEL_WITTYPI_5;
        case FW_ID_WITTYPI_5_MINI:
            return MODEL_WITTYPI_5_MINI;
        case FW_ID_WITTYPI_5_L3V7:
            return MODEL_WITTYPI_5_L3V7;
        default:
            return MODEL_UNKNOWN;
    }
}


static uint64_t daemon_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}


static bool parse_nonneg_i64(const char *s, int64_t *out) {
    if (!s || !*s || !out) return false;
    for (size_t i = 0; s[i] != '\0'; ++i) {
        if (!isdigit((unsigned char)s[i])) return false;
    }
    errno = 0;
    char *end = NULL;
    long long v = strtoll(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v < 0) return false;
    *out = (int64_t)v;
    return true;
}


typedef enum {
    RTC_READ_OK = 0,
    RTC_READ_INVALID,
    RTC_READ_AMBIGUOUS,
    RTC_READ_IO_ERR,
} RtcReadUtcStatus;


static bool tm_matches_dt(const struct tm *t, const DateTime *dt) {
    return t->tm_year == dt->year - 1900 &&
           t->tm_mon == dt->month - 1 &&
           t->tm_mday == dt->day &&
           t->tm_hour == dt->hour &&
           t->tm_min == dt->min &&
           t->tm_sec == dt->sec;
}


/* Convert the RTC wall clock into UTC safely, skipping ambiguous or boundary
 * DST windows so periodic drift checks never introduce a 1-hour error. */
static RtcReadUtcStatus read_rtc_utc_safe(time_t now_wall, time_t *rtc_utc_out) {
    time_t before = now_wall - 60;
    time_t after = now_wall + 60;
    struct tm tm_before, tm_after;
    if (!localtime_r(&before, &tm_before) || !localtime_r(&after, &tm_after)) {
        return RTC_READ_AMBIGUOUS;
    }
    if (tm_before.tm_isdst != tm_after.tm_isdst) {
        return RTC_READ_AMBIGUOUS;
    }

    int fw_major = 0, fw_minor = 0;
    if (!get_firmware_version(&fw_major, &fw_minor)) {
        return RTC_READ_IO_ERR;
    }
    bool supports_dst = fw_major > 1 || (fw_major == 1 && fw_minor >= 8);

    int lock_fd = lock_file();
    if (lock_fd < 0) {
        return RTC_READ_IO_ERR;
    }

    RtcReadUtcStatus status = RTC_READ_IO_ERR;
    for (int attempt = 0; attempt < 3; ++attempt) {
        int isdst = -1;
        Wp5DstRule rule = {0};
        bool applied = false;
        if (supports_dst && !wp5_read_dst_settings(&rule, &applied)) {
            status = RTC_READ_IO_ERR;
            goto done;
        }
        if (supports_dst && rule.offset_minutes != 0) {
            isdst = applied ? 1 : 0;
        }

        DateTime dt;
        if (!get_rtc_time(&dt)) {
            status = RTC_READ_IO_ERR;
            goto done;
        }
        if (!is_time_valid(&dt)) {
            status = RTC_READ_INVALID;
            goto done;
        }

        if (isdst >= 0) {
            int check_applied = i2c_get(-1, I2C_CONF_DST_APPLIED);
            if (check_applied < 0) {
                status = RTC_READ_IO_ERR;
                goto done;
            }
            if ((check_applied != 0) != applied) {
                continue;
            }
        } else {
            /* Firmware DST disabled: detect ambiguous autumn fall-back hour. */
            struct tm t0 = {.tm_year = dt.year - 1900, .tm_mon = dt.month - 1,
                            .tm_mday = dt.day, .tm_hour = dt.hour,
                            .tm_min = dt.min, .tm_sec = dt.sec, .tm_isdst = 0};
            struct tm t1 = t0;
            t1.tm_isdst = 1;
            time_t u0 = mktime(&t0);
            time_t u1 = mktime(&t1);
            struct tm c0, c1;
            bool ok0 = (u0 != (time_t)-1) && localtime_r(&u0, &c0) && tm_matches_dt(&c0, &dt) && (c0.tm_isdst == 0);
            bool ok1 = (u1 != (time_t)-1) && localtime_r(&u1, &c1) && tm_matches_dt(&c1, &dt) && (c1.tm_isdst > 0);
            if (ok0 && ok1 && u0 != u1) {
                status = RTC_READ_AMBIGUOUS;
                goto done;
            }
        }

        struct tm tm_val = {.tm_year = dt.year - 1900, .tm_mon = dt.month - 1,
                            .tm_mday = dt.day, .tm_hour = dt.hour,
                            .tm_min = dt.min, .tm_sec = dt.sec, .tm_isdst = isdst};
        time_t instant = mktime(&tm_val);
        if (instant == (time_t)-1) {
            status = RTC_READ_AMBIGUOUS;
            goto done;
        }
        struct tm check;
        if (!localtime_r(&instant, &check) || !tm_matches_dt(&check, &dt) ||
            (isdst >= 0 && (check.tm_isdst > 0) != (isdst > 0))) {
            status = RTC_READ_AMBIGUOUS;
            goto done;
        }
        if (isdst >= 0 && !wp5_dst_matches_system_timezone(&rule, instant)) {
            status = RTC_READ_AMBIGUOUS;
            goto done;
        }
        if (rtc_utc_out) *rtc_utc_out = instant;
        status = RTC_READ_OK;
        goto done;
    }
    status = RTC_READ_AMBIGUOUS;

done:
    unlock_file(lock_fd);
    return status;
}


static bool try_sync_system_to_rtc(Wp5dRuntime *rt, time_t now_wall, uint64_t now_mono, const char *reason) {
    if (system_to_rtc()) {
        rt->has_last_rtc_sync = true;
        rt->last_rtc_sync_epoch = (int64_t)now_wall;
        rt->last_drift_check_mono_ms = now_mono;
        rt->next_retry_mono_ms = 0;
        rt->has_cached_status = false;
        print_log("RTC updated from system clock (%s).\n", reason);
        return true;
    }
    rt->next_retry_mono_ms = now_mono + WP5D_RTC_SYNC_RETRY_BACKOFF_MS;
    print_log("Failed updating RTC from system clock (%s); retrying after backoff.\n", reason);
    return false;
}


static void evaluate_ntp_rtc_sync(Wp5dRuntime *rt, time_t now_wall, uint64_t now_mono, bool is_boot) {
    time_t rtc_utc = 0;
    RtcReadUtcStatus rrc = read_rtc_utc_safe(now_wall, &rtc_utc);
    if (rrc == RTC_READ_INVALID) {
        if (try_sync_system_to_rtc(rt, now_wall, now_mono, is_boot ? "boot, RTC invalid, NTP synced" : "post-NTP, RTC invalid")) {
            rt->initial_ntp_sync_done = true;
        }
        return;
    }
    if (rrc == RTC_READ_AMBIGUOUS || rrc == RTC_READ_IO_ERR) {
        rt->next_retry_mono_ms = now_mono + WP5D_RTC_SYNC_RETRY_BACKOFF_MS;
        print_log("Skipping RTC drift check (%s); retrying after backoff.\n",
                  rrc == RTC_READ_AMBIGUOUS ? "DST/ambiguous window" : "I/O error");
        return;
    }

    int64_t drift = (int64_t)now_wall - (int64_t)rtc_utc;
    if (drift < 0) drift = -drift;
    if (drift >= rt->rtc_drift_threshold_sec) {
        char msg[96];
        snprintf(msg, sizeof(msg), "%s, drift %lld s >= %lld s",
                 is_boot ? "boot with NTP synced" : (rt->initial_ntp_sync_done ? "periodic drift" : "post-NTP catch-up"),
                 (long long)drift, (long long)rt->rtc_drift_threshold_sec);
        if (try_sync_system_to_rtc(rt, now_wall, now_mono, msg)) {
            rt->initial_ntp_sync_done = true;
        }
    } else {
        rt->initial_ntp_sync_done = true;
        rt->last_drift_check_mono_ms = now_mono;
        rt->next_retry_mono_ms = 0;
        if (is_boot) {
            print_log("RTC matches NTP-synced system clock (drift %lld s < %lld s).\n",
                      (long long)drift, (long long)rt->rtc_drift_threshold_sec);
        }
    }
}


static void run_hardware_tick(Wp5dRuntime *rt, bool *should_exit) {
    *should_exit = false;

    uint64_t tick_mono = wp5d_runtime_mono_ms(rt);
    if (rt->ota_active && tick_mono >= rt->ota_last_rpc_mono_ms &&
        (tick_mono - rt->ota_last_rpc_mono_ms) >= WP5D_OTA_INACTIVITY_TIMEOUT_MS) {
        rt->ota_active = false;
        print_log("OTA inactivity timeout reached; resuming periodic background sync.\n");
    }
    if (rt->ota_reboot_grace_until_ms > 0) {
        if (tick_mono < rt->ota_reboot_grace_until_ms) {
            return;
        }
        rt->ota_reboot_grace_until_ms = 0;
        rt->has_cached_status = false;
    }

    if (rt->i2c_dev < 0) {
        rt->i2c_dev = open_i2c_device();
        if (rt->i2c_dev < 0) {
            return;
        }
    }

    int model = detect_wittypi_model(rt->i2c_dev);
    bool just_connected = false;
    if (model != rt->cur_model && model > MODEL_UNKNOWN && model < wittypi_models_count) {
        rt->cur_model = model;
        just_connected = true;
        print_log("Connected to %s\n", wittypi_models[model]);

        time_t now_wall = wp5d_runtime_wall_time(rt);
        uint64_t now_mono = wp5d_runtime_mono_ms(rt);
        bool ntp_synced = wp5d_runtime_is_ntp_synced(rt);

        if (!ntp_synced) {
            DateTime dt;
            if (get_rtc_time(&dt) && is_time_valid(&dt)) {
                print_log("RTC has valid time and system clock is not NTP-synced; writing RTC time into system...\n");
                if (rtc_to_system()) {
                    print_log("Done :)\n");
                } else {
                    print_log("Failed :(\n");
                }
            } else {
                print_log("RTC has invalid time and system clock is not NTP-synced yet; deferring RTC sync until NTP locks.\n");
            }
            rt->initial_ntp_sync_done = false;
        } else {
            evaluate_ntp_rtc_sync(rt, now_wall, now_mono, true);
        }
        rt->boot_sync_done = true;

        int reason = get_startup_reason();
        print_log("Startup reason: %s\n", action_reasons[reason >= action_reasons_count ? ACTION_REASON_UNKNOWN : reason]);
    }
    if (model == MODEL_UNKNOWN) {
        return;
    }

    /* Post-NTP catch-up and periodic drift checks on subsequent ticks */
    if (!just_connected && !rt->ota_active) {
        time_t now_wall = wp5d_runtime_wall_time(rt);
        uint64_t now_mono = wp5d_runtime_mono_ms(rt);
        bool ntp_synced = wp5d_runtime_is_ntp_synced(rt);
        bool backoff_ok = (rt->next_retry_mono_ms == 0 || now_mono >= rt->next_retry_mono_ms);

        if (ntp_synced && backoff_ok) {
            if (!rt->initial_ntp_sync_done) {
                evaluate_ntp_rtc_sync(rt, now_wall, now_mono, false);
            } else if (rt->rtc_sync_interval_sec > 0 &&
                       now_mono >= rt->last_drift_check_mono_ms &&
                       (now_mono - rt->last_drift_check_mono_ms) >= (uint64_t)rt->rtc_sync_interval_sec * 1000ULL) {
                evaluate_ntp_rtc_sync(rt, now_wall, now_mono, false);
            }
        }
    }

    /* Poll for shutdown request / implicitly send heartbeat */
    if (i2c_get(rt->i2c_dev, I2C_ADMIN_SHUTDOWN) == ADMIN_TURN_RPI_OFF) {
        print_log("Detected shutdown request, clearing and shutdown...\n");

        if (!i2c_set(rt->i2c_dev, I2C_ADMIN_SHUTDOWN, 0)) {
            print_log("Failed clearing shutdown request.\n");
        }

        int reason = get_shutdown_reason();
        print_log("Shutdown reason: %s\n", action_reasons[reason >= action_reasons_count ? ACTION_REASON_UNKNOWN : reason]);

        rt->shutdown_fn(rt->ctx);
        *should_exit = true;
        return;
    }

    /* Refresh cached status snapshot */
    Wp5StatusSnapshot snap;
    if (wp5_read_status(rt->i2c_dev, &snap) == 0) {
        rt->cached_status = snap;
        rt->has_cached_status = true;
    }
}


static int wp5d_main_impl(int argc, char *argv[], const Wp5dConfig *cfg) {
    const char *pid_file = (cfg && cfg->pid_file) ? cfg->pid_file : PID_FILE_PATH;
    const char *sock_path = (cfg && cfg->socket_path) ? cfg->socket_path : NULL;
    const char *write_group_cli = (cfg && cfg->write_group) ? cfg->write_group : NULL;
    bool disable_socket = (cfg && cfg->disable_socket);
    int tick_ms = (cfg && cfg->tick_interval_ms > 0) ? cfg->tick_interval_ms : 1000;
    void (*poll_sleep_fn)(void *ctx) = cfg ? cfg->poll_sleep_fn : NULL;
    void (*shutdown_fn)(void *ctx) = (cfg && cfg->shutdown_fn) ? cfg->shutdown_fn : default_shutdown;
    void (*on_ready_fn)(void *ctx) = cfg ? cfg->on_ready_fn : NULL;
    void *ctx = cfg ? cfg->ctx : NULL;
    int max_iterations = cfg ? cfg->max_iterations : 0;

    bool do_poweroff = false;
    bool do_reboot = false;
    const char *rtc_interval_cli = NULL;
    const char *rtc_threshold_cli = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--poweroff") == 0) {
            do_poweroff = true;
        } else if (strcmp(argv[i], "--reboot") == 0) {
            do_reboot = true;
        } else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            sock_path = argv[++i];
        } else if (strcmp(argv[i], "--write-group") == 0 && i + 1 < argc) {
            write_group_cli = argv[++i];
        } else if (strcmp(argv[i], "--rtc-sync-interval") == 0 && i + 1 < argc) {
            rtc_interval_cli = argv[++i];
        } else if (strcmp(argv[i], "--rtc-drift-threshold") == 0 && i + 1 < argc) {
            rtc_threshold_cli = argv[++i];
        }
    }

    int64_t rtc_sync_interval_sec = WP5D_DEFAULT_RTC_SYNC_INTERVAL_SEC;
    if (rtc_interval_cli) {
        if (!parse_nonneg_i64(rtc_interval_cli, &rtc_sync_interval_sec)) {
            print_log("Configuration error: invalid --rtc-sync-interval '%s'\n", rtc_interval_cli);
            return EXIT_FAILURE;
        }
    } else if (cfg && cfg->has_rtc_sync_interval) {
        if (cfg->rtc_sync_interval_sec < 0) {
            print_log("Configuration error: negative rtc_sync_interval_sec\n");
            return EXIT_FAILURE;
        }
        rtc_sync_interval_sec = cfg->rtc_sync_interval_sec;
    } else {
        const char *env_int = getenv("WP5D_RTC_SYNC_INTERVAL");
        if (env_int && *env_int && !parse_nonneg_i64(env_int, &rtc_sync_interval_sec)) {
            print_log("Configuration error: invalid WP5D_RTC_SYNC_INTERVAL '%s'\n", env_int);
            return EXIT_FAILURE;
        }
    }

    int64_t rtc_drift_threshold_sec = WP5D_DEFAULT_RTC_DRIFT_THRESHOLD_SEC;
    if (rtc_threshold_cli) {
        if (!parse_nonneg_i64(rtc_threshold_cli, &rtc_drift_threshold_sec) || rtc_drift_threshold_sec < 1) {
            print_log("Configuration error: invalid --rtc-drift-threshold '%s'\n", rtc_threshold_cli);
            return EXIT_FAILURE;
        }
    } else if (cfg && cfg->has_rtc_drift_threshold) {
        if (cfg->rtc_drift_threshold_sec < 1) {
            print_log("Configuration error: rtc_drift_threshold_sec must be >= 1\n");
            return EXIT_FAILURE;
        }
        rtc_drift_threshold_sec = cfg->rtc_drift_threshold_sec;
    } else {
        const char *env_thr = getenv("WP5D_RTC_DRIFT_THRESHOLD");
        if (env_thr && *env_thr && (!parse_nonneg_i64(env_thr, &rtc_drift_threshold_sec) || rtc_drift_threshold_sec < 1)) {
            print_log("Configuration error: invalid WP5D_RTC_DRIFT_THRESHOLD '%s'\n", env_thr);
            return EXIT_FAILURE;
        }
    }

    if (!sock_path) {
        const char *env_sock = getenv("WP5D_SOCKET");
        sock_path = (env_sock && *env_sock) ? env_sock : WP5D_DEFAULT_SOCKET_PATH;
    }

    /* Process --poweroff and --reboot BEFORE touching PID file or signaling
     * any running wp5d daemon instance. Try the daemon Unix socket first so a
     * live wp5d serializes the I2C write; fall back to direct I2C only when
     * the socket is unavailable (e.g., late systemd shutdown). */
    if (do_poweroff || do_reboot) {
        const char *action = do_reboot ? "reboot" : "poweroff";
        uint8_t code = do_reboot ? ADMIN_RPI_REBOOTING : ADMIN_RPI_POWERING_OFF;
        if (!disable_socket) {
            Wp5RpcError rpc_err;
            int rrc = wp5rpc_notify_power(sock_path, action, &rpc_err);
            if (rrc == 0) {
                return 0;
            }
            if (!rpc_err.is_transport_error) {
                print_log("power.notify failed: %s (%s)\n", rpc_err.code, rpc_err.message);
                return 1;
            }
        }
        if (wp5d_is_system_clock_synced_ex(cfg ? cfg->wall_time_fn : NULL,
                                           cfg ? cfg->ntp_synced_fn : NULL,
                                           ctx)) {
            if (!system_to_rtc()) {
                print_log("Warning: failed syncing system clock to RTC before %s; proceeding.\n", action);
            }
        }
        return i2c_set(-1, I2C_ADMIN_SHUTDOWN, code) ? 0 : 1;
    }

    /* Resolve write-group auth before starting daemon */
    Wp5dAuthConfig auth;
    memset(&auth, 0, sizeof(auth));
    if (cfg && cfg->has_auth_override) {
        auth = cfg->auth_override;
    } else {
        char err_buf[256] = "";
        int arc = wp5d_auth_resolve_write_group(write_group_cli, getenv("WP5D_WRITE_GROUP"),
                                                &auth, err_buf, sizeof(err_buf));
        if (arc != 0) {
            print_log("Configuration error: %s\n", err_buf[0] ? err_buf : strerror(-arc));
            return EXIT_FAILURE;
        }
    }

    /* Check for existing daemon instance */
    FILE *fp = fopen(pid_file, "r");
    if (fp != NULL) {
        char line[32];
        if (fgets(line, sizeof(line), fp) != NULL) {
            pid_t existing_pid = (pid_t)atoi(line);
            fclose(fp);

            if (existing_pid > 0 && existing_pid != getpid()) {
                if (kill(existing_pid, 0) == 0) {
                    if (kill(existing_pid, SIGINT) == 0) {
                        print_log("Sent SIGINT to PID=%d\n", existing_pid);
                        for (int wait_ms = 0; wait_ms < 2000 && kill(existing_pid, 0) == 0; wait_ms += 50) {
                            struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000000L };
                            nanosleep(&ts, NULL);
                        }
                    } else {
                        print_log("Sending SIGINT failed.\n");
                    }
                } else {
                    print_log("PID file %s (PID=%d) is outdated, deleting it...\n", pid_file, existing_pid);
                    unlink(pid_file);
                }
            } else {
                print_log("PID file %s has invalid PID, deleting it...\n", pid_file);
                unlink(pid_file);
            }
        } else {
            print_log("Can not read PID file %s, deleting it...\n", pid_file);
            fclose(fp);
            unlink(pid_file);
        }
    }

    /* Save PID to file */
    pid_t current_pid = getpid();
    print_log("Witty Pi 5 daemon V%s started. PID = %d\n", SOFTWARE_VERSION_STR, current_pid);
    fp = fopen(pid_file, "w");
    if (fp == NULL) {
        print_log("Can not write to PID file: %s\n", pid_file);
        return EXIT_FAILURE;
    }
    fprintf(fp, "%d", current_pid);
    fclose(fp);
    bool wrote_pid_file = true;

    /* Create self-pipe for async-signal-safe poll() wakeup */
    if (pipe2(g_sig_pipe, O_NONBLOCK | O_CLOEXEC) != 0) {
        g_sig_pipe[0] = -1;
        g_sig_pipe[1] = -1;
    }

    /* Reset stop flags and register async-signal-safe SIGINT/SIGTERM handlers */
    g_stop_requested = 0;
    g_stop_signal = 0;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    /* Open Unix domain control socket (unless disabled for unit tests) */
    Wp5dApiServer api;
    memset(&api, 0, sizeof(api));
    api.listen_fd = -1;
    if (!disable_socket) {
        int src = wp5d_api_open(&api, sock_path, &auth);
        if (src != 0) {
            print_log("Failed to open API socket %s: %s\n", sock_path, strerror(-src));
            if (g_sig_pipe[0] >= 0) { close(g_sig_pipe[0]); g_sig_pipe[0] = -1; }
            if (g_sig_pipe[1] >= 0) { close(g_sig_pipe[1]); g_sig_pipe[1] = -1; }
            remove_pid_file_if_owned(pid_file, current_pid);
            return EXIT_FAILURE;
        }
        print_log("Listening on API socket %s (write_group_enabled=%d, gid=%u)\n",
                  sock_path, auth.write_group_enabled ? 1 : 0, (unsigned int)auth.write_gid);
    }

    /* Print system and Raspberry Pi information */
    print_sys_info();
    print_pi_info();

    /* Initialize runtime state */
    Wp5dRuntime rt;
    memset(&rt, 0, sizeof(rt));
    rt.i2c_dev = open_i2c_device();
    rt.cur_model = MODEL_UNKNOWN;
    rt.shutdown_fn = shutdown_fn;
    rt.ctx = ctx;
    rt.rtc_sync_interval_sec = rtc_sync_interval_sec;
    rt.rtc_drift_threshold_sec = rtc_drift_threshold_sec;
    rt.ntp_synced_fn = cfg ? cfg->ntp_synced_fn : NULL;
    rt.mono_ms_fn = cfg ? cfg->mono_ms_fn : NULL;
    rt.wall_time_fn = cfg ? cfg->wall_time_fn : NULL;

    if (disable_socket && poll_sleep_fn != NULL) {
        /* Legacy sleep-hook mode used by unit tests (tests/test_wp5d.c) */
        int iterations = 0;
        if (on_ready_fn) on_ready_fn(ctx);
        while (!g_stop_requested) {
            if (max_iterations > 0 && iterations >= max_iterations) {
                break;
            }
            iterations++;
            poll_sleep_fn(ctx);
            if (g_stop_requested) break;
            bool should_exit = false;
            run_hardware_tick(&rt, &should_exit);
            if (should_exit) break;
        }
    } else {
        /* Production poll() event loop */
        bool should_exit = false;
        run_hardware_tick(&rt, &should_exit);
        if (on_ready_fn) on_ready_fn(ctx);

        uint64_t next_tick_ms = daemon_mono_ms() + (uint64_t)tick_ms;
        int iterations = 0;
        while (!g_stop_requested && !should_exit) {
            if (max_iterations > 0 && iterations >= max_iterations) {
                break;
            }

            uint64_t now = daemon_mono_ms();
            int timeout_ms = (now >= next_tick_ms) ? 0 : (int)(next_tick_ms - now);
            if (timeout_ms > tick_ms) timeout_ms = tick_ms;

            struct pollfd pfds[WP5D_MAX_CLIENTS + 2];
            int cmap[WP5D_MAX_CLIENTS + 2];
            int nfds = 0;
            int sig_idx = -1;

            if (g_sig_pipe[0] >= 0) {
                sig_idx = nfds;
                pfds[nfds].fd = g_sig_pipe[0];
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                cmap[nfds] = -2;
                nfds++;
            }

            int api_start = nfds;
            int api_count = 0;
            if (!disable_socket && api.listen_fd >= 0) {
                api_count = wp5d_api_fill_pollfds(&api, pfds + nfds, (WP5D_MAX_CLIENTS + 2) - nfds, cmap + nfds);
                nfds += api_count;
            }

            int prc = poll(pfds, (nfds_t)nfds, timeout_ms);
            if (prc < 0 && errno != EINTR) {
                print_log("poll() error: %s\n", strerror(errno));
                break;
            }

            if (sig_idx >= 0 && (pfds[sig_idx].revents & POLLIN)) {
                char drain[16];
                while (read(g_sig_pipe[0], drain, sizeof(drain)) > 0) {}
                break;
            }

            if (prc > 0 && api_count > 0) {
                wp5d_api_handle_events(&api, pfds, cmap, api_start, api_count, &rt);
            }

            if (daemon_mono_ms() >= next_tick_ms) {
                iterations++;
                run_hardware_tick(&rt, &should_exit);
                next_tick_ms = daemon_mono_ms() + (uint64_t)tick_ms;
            }
        }
    }

    if (g_stop_requested) {
        print_log("Caught signal %d\n", (int)g_stop_signal);
        print_log("Exit now.\n");
    }

    wp5d_api_close(&api);
    close_i2c_device(rt.i2c_dev);
    if (g_sig_pipe[0] >= 0) { close(g_sig_pipe[0]); g_sig_pipe[0] = -1; }
    if (g_sig_pipe[1] >= 0) { close(g_sig_pipe[1]); g_sig_pipe[1] = -1; }
    if (wrote_pid_file) {
        remove_pid_file_if_owned(pid_file, current_pid);
    }
    return 0;
}


#ifndef WP5D_TEST_BUILD
int main(int argc, char *argv[]) {
    return wp5d_main_impl(argc, argv, NULL);
}
#endif
