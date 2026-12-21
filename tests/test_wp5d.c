#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define WP5D_TEST_BUILD
#include "../wp5d.c"
#include "tests/mock_wp5.h"

static void make_temp_path(char *buf, size_t size, const char *tmpl) {
    snprintf(buf, size, "%s", tmpl);
    int fd = mkstemp(buf);
    assert(fd >= 0);
    close(fd);
}

static bool file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

typedef struct {
    MockWp5 *mock;
    int sleep_count;
    int raise_sig_on_iter;
    int sig_to_raise;
    bool shutdown_called;
    bool pid_seen_while_running;
    bool ntp_synced;
    const char *pid_file;
    void (*on_sleep)(void *ctx, int iter);
    void *sub_ctx;
} DaemonTestCtx;

static bool test_ntp_synced_fn(void *ctx) {
    DaemonTestCtx *t = (DaemonTestCtx *)ctx;
    return t->ntp_synced;
}

static time_t test_wall_time_fn(void *ctx) {
    DaemonTestCtx *t = (DaemonTestCtx *)ctx;
    return t->mock ? t->mock->wall_time_sec : time(NULL);
}

static uint64_t test_mono_ms_fn(void *ctx) {
    DaemonTestCtx *t = (DaemonTestCtx *)ctx;
    return t->mock ? (t->mock->now_monotonic_us / 1000ULL) : 0;
}

static void test_sleep_fn(void *ctx) {
    DaemonTestCtx *t = (DaemonTestCtx *)ctx;
    t->sleep_count++;
    if (t->pid_file && file_exists(t->pid_file)) {
        t->pid_seen_while_running = true;
    }
    if (t->on_sleep) {
        t->on_sleep(t->sub_ctx, t->sleep_count);
    }
    if (t->raise_sig_on_iter > 0 && t->sleep_count == t->raise_sig_on_iter) {
        raise(t->sig_to_raise);
    }
}

static void test_shutdown_fn(void *ctx) {
    DaemonTestCtx *t = (DaemonTestCtx *)ctx;
    t->shutdown_called = true;
}

static void install_mock_with_tracking(MockWp5 *m, DaemonTestCtx *dt, const char *lock_path) {
    mock_wp5_init(m);
    m->lock_file_path = lock_path;
    mock_wp5_install(m);
    set_log_mode(LOG_NONE);

    (void)dt;
}

/* Verify --poweroff and --reboot write 0x47 without killing a live PID or
 * removing/overwriting the PID file. */
static void test_poweroff_and_reboot_preserve_daemon(const char *lock_path, const char *pid_path) {
    int pfd[2];
    assert(pipe(pfd) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        close(pfd[1]);
        char b = 0;
        ssize_t r = read(pfd[0], &b, 1);
        (void)r;
        close(pfd[0]);
        _exit(0);
    }
    close(pfd[0]);

    FILE *fp = fopen(pid_path, "w");
    assert(fp != NULL);
    fprintf(fp, "%d", (int)child);
    fclose(fp);

    MockWp5 m;
    DaemonTestCtx dt = {0};
    install_mock_with_tracking(&m, &dt, lock_path);
    Wp5dConfig cfg = {
        .pid_file = pid_path,
        .disable_socket = true,
        .poll_sleep_fn = test_sleep_fn,
        .shutdown_fn = test_shutdown_fn,
        .ctx = &dt,
        .max_iterations = 1,
    };

    char *argv_off[] = {"wp5d", "--poweroff"};
    assert(wp5d_main_impl(2, argv_off, &cfg) == 0);
    assert(m.regs[I2C_ADMIN_SHUTDOWN] == ADMIN_RPI_POWERING_OFF);
    assert(kill(child, 0) == 0);
    assert(file_exists(pid_path));

    char *argv_reb[] = {"wp5d", "--reboot"};
    assert(wp5d_main_impl(2, argv_reb, &cfg) == 0);
    assert(m.regs[I2C_ADMIN_SHUTDOWN] == ADMIN_RPI_REBOOTING);
    assert(kill(child, 0) == 0);
    assert(file_exists(pid_path));

    /* Clean up live child & PID file */
    char done = 'Q';
    assert(write(pfd[1], &done, 1) == 1);
    close(pfd[1]);
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    unlink(pid_path);
    mock_wp5_uninstall();
}

/* Verify SIGTERM and SIGINT cleanly terminate the daemon and unlink the PID file. */
static void test_signal_cleanup(const char *lock_path, const char *pid_path, int sig) {
    unlink(pid_path);

    MockWp5 m;
    DaemonTestCtx dt = {
        .mock = &m,
        .raise_sig_on_iter = 2,
        .sig_to_raise = sig,
        .pid_file = pid_path,
    };
    install_mock_with_tracking(&m, &dt, lock_path);
    m.regs[I2C_CONF_DST_OFFSET] = 0;
    struct tm valid_tm = {.tm_year = 2026 - 1900, .tm_mon = 5, .tm_mday = 15,
                          .tm_hour = 12, .tm_min = 0, .tm_sec = 0, .tm_wday = 1};
    mock_wp5_set_rtc_from_tm(&m, &valid_tm);

    Wp5dConfig cfg = {
        .pid_file = pid_path,
        .disable_socket = true,
        .poll_sleep_fn = test_sleep_fn,
        .shutdown_fn = test_shutdown_fn,
        .ctx = &dt,
        .max_iterations = 10,
    };
    char *argv[] = {"wp5d"};
    assert(wp5d_main_impl(1, argv, &cfg) == 0);
    assert(dt.pid_seen_while_running);
    assert(dt.sleep_count == 2);
    assert(!dt.shutdown_called);
    assert(!file_exists(pid_path));
    mock_wp5_uninstall();
}

/* Verify boot RTC sync directions and single-fd reuse across poll iterations. */
static void test_boot_rtc_sync_and_fd_reuse(const char *lock_path, const char *pid_path) {
    unlink(pid_path);

    /* Case A: valid RTC -> rtc_to_system() */
    MockWp5 m;
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    m.regs[I2C_CONF_DST_OFFSET] = 0;
    struct tm valid_tm = {.tm_year = 2026 - 1900, .tm_mon = 5, .tm_mday = 15,
                          .tm_hour = 12, .tm_min = 0, .tm_sec = 0, .tm_wday = 1};
    mock_wp5_set_rtc_from_tm(&m, &valid_tm);

    DaemonTestCtx dt = {.mock = &m, .pid_file = pid_path, .ntp_synced = false};
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);

    Wp5dConfig cfg = {
        .pid_file = pid_path,
        .disable_socket = true,
        .poll_sleep_fn = test_sleep_fn,
        .shutdown_fn = test_shutdown_fn,
        .ntp_synced_fn = test_ntp_synced_fn,
        .wall_time_fn = test_wall_time_fn,
        .ctx = &dt,
        .max_iterations = 4,
    };
    char *argv[] = {"wp5d"};
    assert(wp5d_main_impl(1, argv, &cfg) == 0);
    assert(m.set_clock_called);
    assert(!file_exists(pid_path));
    mock_wp5_uninstall();

    /* Case B: invalid RTC (year 2000) + NTP synced -> system_to_rtc() writes RTC registers */
    unlink(pid_path);
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    m.regs[I2C_CONF_DST_OFFSET] = 0;
    m.regs[I2C_VREG_RX8025_YEAR] = dec_to_bcd(0);
    struct tm sys_tm = {.tm_year = 2026 - 1900, .tm_mon = 6, .tm_mday = 20,
                        .tm_hour = 9, .tm_min = 15, .tm_sec = 0, .tm_isdst = -1};
    m.wall_time_sec = mktime(&sys_tm);
    m.set_clock_called = false;
    m.reg_writes[I2C_VREG_RX8025_YEAR] = 0;

    dt = (DaemonTestCtx){.mock = &m, .pid_file = pid_path, .ntp_synced = true};
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);
    assert(wp5d_main_impl(1, argv, &cfg) == 0);
    assert(!m.set_clock_called);
    assert(m.reg_writes[I2C_VREG_RX8025_YEAR] == 1);
    assert(bcd_to_dec(m.regs[I2C_VREG_RX8025_YEAR]) == 26);
    assert(!file_exists(pid_path));
    mock_wp5_uninstall();
}

/* Verify polling 0x47 == ADMIN_TURN_RPI_OFF clears 0x47, calls shutdown_fn, and unlinks PID. */
static void test_shutdown_handshake(const char *lock_path, const char *pid_path) {
    unlink(pid_path);

    MockWp5 m;
    DaemonTestCtx dt = {.mock = &m, .pid_file = pid_path};
    install_mock_with_tracking(&m, &dt, lock_path);
    m.regs[I2C_CONF_DST_OFFSET] = 0;
    struct tm valid_tm = {.tm_year = 2026 - 1900, .tm_mon = 5, .tm_mday = 15,
                          .tm_hour = 12, .tm_min = 0, .tm_sec = 0, .tm_wday = 1};
    mock_wp5_set_rtc_from_tm(&m, &valid_tm);
    m.regs[I2C_ADMIN_SHUTDOWN] = ADMIN_TURN_RPI_OFF;
    m.regs[I2C_ACTION_REASON] = ACTION_REASON_ALARM2;

    Wp5dConfig cfg = {
        .pid_file = pid_path,
        .disable_socket = true,
        .poll_sleep_fn = test_sleep_fn,
        .shutdown_fn = test_shutdown_fn,
        .ctx = &dt,
        .max_iterations = 5,
    };
    char *argv[] = {"wp5d"};
    assert(wp5d_main_impl(1, argv, &cfg) == 0);
    assert(dt.sleep_count == 1);
    assert(dt.shutdown_called);
    assert(m.regs[I2C_ADMIN_SHUTDOWN] == 0);
    assert(!file_exists(pid_path));
    mock_wp5_uninstall();
}

typedef struct {
    MockWp5 *mock;
    DaemonTestCtx *dt;
    unsigned int rtc_writes_after_iter1;
    unsigned int rtc_writes_after_iter2;
} DriftScenario;

static void catchup_on_sleep(void *ctx, int iter) {
    DriftScenario *s = (DriftScenario *)ctx;
    if (iter == 2) {
        assert(s->mock->reg_writes[I2C_VREG_RX8025_YEAR] == 0);
        assert(!s->mock->set_clock_called);
        s->dt->ntp_synced = true;
    }
}

static void periodic_drift_on_sleep(void *ctx, int iter) {
    DriftScenario *s = (DriftScenario *)ctx;
    if (iter == 2) {
        s->rtc_writes_after_iter1 = s->mock->reg_writes[I2C_VREG_RX8025_SEC];
        assert(s->rtc_writes_after_iter1 == 0);
        /* Advance mono past 60s interval, drift only 1s (< 2s threshold) -> skip */
        s->mock->now_monotonic_us += 61ULL * 1000000ULL;
        s->mock->wall_time_sec += 1;
    } else if (iter == 3) {
        s->rtc_writes_after_iter2 = s->mock->reg_writes[I2C_VREG_RX8025_SEC];
        assert(s->rtc_writes_after_iter2 == 0);
        /* Advance mono past 60s interval, drift +5s (total 6s >= 2s threshold) -> sync */
        s->mock->now_monotonic_us += 61ULL * 1000000ULL;
        s->mock->wall_time_sec += 5;
    }
}

static void disabled_drift_on_sleep(void *ctx, int iter) {
    DriftScenario *s = (DriftScenario *)ctx;
    if (iter == 2) {
        assert(s->mock->reg_writes[I2C_VREG_RX8025_SEC] == 0);
        s->mock->now_monotonic_us += 100000ULL * 1000000ULL;
        s->mock->wall_time_sec += 30;
    }
}

typedef struct {
    bool saw_rtc_write;
    bool saw_shutdown_write;
    bool rtc_before_shutdown;
} OrderProbe;

static void order_io_hook(void *ctx, bool is_write, uint8_t reg) {
    OrderProbe *p = (OrderProbe *)ctx;
    if (!is_write) return;
    if (reg == I2C_VREG_RX8025_SEC) {
        p->saw_rtc_write = true;
    } else if (reg == I2C_ADMIN_SHUTDOWN) {
        p->saw_shutdown_write = true;
        if (p->saw_rtc_write) {
            p->rtc_before_shutdown = true;
        }
    }
}

static void test_ntp_boot_drift_and_shutdown_sync(const char *lock_path, const char *pid_path) {
    assert(setenv("TZ", "UTC", 1) == 0);
    tzset();
    char *argv[] = {"wp5d"};

    /* 1. Boot with already-synced NTP and valid drifted RTC (10s behind):
     *    must NOT call rtc_to_system(), must update RTC via system_to_rtc(). */
    unlink(pid_path);
    MockWp5 m;
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    m.regs[I2C_CONF_DST_OFFSET] = 0;
    struct tm sys_tm = {.tm_year = 2026 - 1900, .tm_mon = 6, .tm_mday = 20,
                        .tm_hour = 9, .tm_min = 15, .tm_sec = 30, .tm_isdst = 0};
    m.wall_time_sec = mktime(&sys_tm);
    struct tm rtc_tm = sys_tm;
    rtc_tm.tm_sec = 20;
    mock_wp5_set_rtc_from_tm(&m, &rtc_tm);
    DaemonTestCtx dt = {.mock = &m, .pid_file = pid_path, .ntp_synced = true};
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);
    Wp5dConfig cfg = {
        .pid_file = pid_path,
        .disable_socket = true,
        .poll_sleep_fn = test_sleep_fn,
        .shutdown_fn = test_shutdown_fn,
        .ntp_synced_fn = test_ntp_synced_fn,
        .mono_ms_fn = test_mono_ms_fn,
        .wall_time_fn = test_wall_time_fn,
        .ctx = &dt,
        .max_iterations = 1,
    };
    assert(wp5d_main_impl(1, argv, &cfg) == 0);
    assert(!m.set_clock_called);
    assert(m.reg_writes[I2C_VREG_RX8025_YEAR] >= 1);
    assert(bcd_to_dec(m.regs[I2C_VREG_RX8025_SEC]) == 30);
    mock_wp5_uninstall();

    /* 2. Invalid RTC at boot before NTP -> defer; once NTP locks -> catch up */
    unlink(pid_path);
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    m.regs[I2C_CONF_DST_OFFSET] = 0;
    m.regs[I2C_VREG_RX8025_YEAR] = dec_to_bcd(0);
    m.wall_time_sec = mktime(&sys_tm);
    DriftScenario sc = {.mock = &m, .dt = &dt};
    dt = (DaemonTestCtx){.mock = &m, .pid_file = pid_path, .ntp_synced = false,
                         .on_sleep = catchup_on_sleep, .sub_ctx = &sc};
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);
    cfg.max_iterations = 2;
    assert(wp5d_main_impl(1, argv, &cfg) == 0);
    assert(!m.set_clock_called);
    assert(m.reg_writes[I2C_VREG_RX8025_YEAR] >= 1);
    assert(bcd_to_dec(m.regs[I2C_VREG_RX8025_YEAR]) == 26);
    mock_wp5_uninstall();

    /* 3a. Periodic drift check: < threshold skipped, >= threshold synced */
    unlink(pid_path);
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    m.regs[I2C_CONF_DST_OFFSET] = 0;
    m.wall_time_sec = mktime(&sys_tm);
    mock_wp5_set_rtc_from_tm(&m, &sys_tm);
    m.now_monotonic_us = 1000000ULL;
    sc = (DriftScenario){.mock = &m, .dt = &dt};
    dt = (DaemonTestCtx){.mock = &m, .pid_file = pid_path, .ntp_synced = true,
                         .on_sleep = periodic_drift_on_sleep, .sub_ctx = &sc};
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);
    cfg.has_rtc_sync_interval = true;
    cfg.rtc_sync_interval_sec = 60;
    cfg.has_rtc_drift_threshold = true;
    cfg.rtc_drift_threshold_sec = 2;
    cfg.max_iterations = 3;
    assert(wp5d_main_impl(1, argv, &cfg) == 0);
    assert(m.reg_writes[I2C_VREG_RX8025_SEC] == 1);
    assert(bcd_to_dec(m.regs[I2C_VREG_RX8025_SEC]) == 36);
    mock_wp5_uninstall();

    /* 3b. Periodic drift check disabled when interval == 0 */
    unlink(pid_path);
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    m.regs[I2C_CONF_DST_OFFSET] = 0;
    m.wall_time_sec = mktime(&sys_tm);
    mock_wp5_set_rtc_from_tm(&m, &sys_tm);
    m.now_monotonic_us = 1000000ULL;
    sc = (DriftScenario){.mock = &m, .dt = &dt};
    dt = (DaemonTestCtx){.mock = &m, .pid_file = pid_path, .ntp_synced = true,
                         .on_sleep = disabled_drift_on_sleep, .sub_ctx = &sc};
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);
    cfg.rtc_sync_interval_sec = 0;
    cfg.max_iterations = 2;
    assert(wp5d_main_impl(1, argv, &cfg) == 0);
    assert(m.reg_writes[I2C_VREG_RX8025_SEC] == 0);
    mock_wp5_uninstall();

    /* 4a. power.notify syncs RTC before writing 0x47=2 and updates daemon.ping */
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    m.regs[I2C_CONF_DST_OFFSET] = 0;
    m.wall_time_sec = mktime(&sys_tm);
    mock_wp5_set_rtc_from_tm(&m, &rtc_tm);
    OrderProbe probe = {0};
    m.hook_ctx = &probe;
    m.on_io_hook = order_io_hook;
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);

    dt = (DaemonTestCtx){.mock = &m, .ntp_synced = true};
    Wp5dRuntime rt = {0};
    rt.i2c_dev = -1;
    rt.cur_model = MODEL_WITTYPI_5;
    rt.ntp_synced_fn = test_ntp_synced_fn;
    rt.wall_time_fn = test_wall_time_fn;
    rt.mono_ms_fn = test_mono_ms_fn;
    rt.ctx = &dt;
    Wp5dAuthConfig auth = {.write_group_enabled = false, .write_gid = 0};
    Wp5PeerCred root_cred = {.pid = 1, .uid = 0, .gid = 0};
    Wp5JsonBuf out;
    wp5_json_init(&out);
    const char *req_po = "{\"id\":1,\"method\":\"power.notify\",\"params\":{\"action\":\"poweroff\"}}";
    assert(wp5d_api_dispatch_line(req_po, strlen(req_po), &auth, &root_cred, &rt, &out) == 0);
    assert(strstr(out.data, "\"ok\":true") != NULL);
    assert(probe.rtc_before_shutdown);
    assert(m.regs[I2C_ADMIN_SHUTDOWN] == ADMIN_RPI_POWERING_OFF);
    assert(rt.has_last_rtc_sync && rt.last_rtc_sync_epoch == (int64_t)m.wall_time_sec);
    wp5_json_free(&out);

    wp5_json_init(&out);
    const char *req_ping = "{\"id\":2,\"method\":\"daemon.ping\"}";
    assert(wp5d_api_dispatch_line(req_ping, strlen(req_ping), &auth, &root_cred, &rt, &out) == 0);
    assert(strstr(out.data, "\"ntp_synced\":true") != NULL);
    assert(strstr(out.data, "\"last_rtc_sync_epoch\":null") == NULL);
    wp5_json_free(&out);

    /* 4b. power.notify (reboot) still writes 0x47=3 even if RTC write fails */
    m.fail_write_reg = I2C_VREG_RX8025_SEC;
    m.fail_write_after_n = 0;
    m.fail_write_errno = ENXIO;
    m.regs[I2C_ADMIN_SHUTDOWN] = 0;
    wp5_json_init(&out);
    const char *req_rb = "{\"id\":3,\"method\":\"power.notify\",\"params\":{\"action\":\"reboot\"}}";
    assert(wp5d_api_dispatch_line(req_rb, strlen(req_rb), &auth, &root_cred, &rt, &out) == 0);
    assert(strstr(out.data, "\"ok\":true") != NULL);
    assert(m.regs[I2C_ADMIN_SHUTDOWN] == ADMIN_RPI_REBOOTING);
    wp5_json_free(&out);
    mock_wp5_uninstall();

    /* 4c. Direct-I2C --poweroff fallback syncs RTC before writing 0x47=2 */
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    m.regs[I2C_CONF_DST_OFFSET] = 0;
    m.wall_time_sec = mktime(&sys_tm);
    mock_wp5_set_rtc_from_tm(&m, &rtc_tm);
    probe = (OrderProbe){0};
    m.hook_ctx = &probe;
    m.on_io_hook = order_io_hook;
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);
    dt = (DaemonTestCtx){.mock = &m, .ntp_synced = true};
    Wp5dConfig fb_cfg = {
        .pid_file = pid_path,
        .disable_socket = true,
        .ntp_synced_fn = test_ntp_synced_fn,
        .wall_time_fn = test_wall_time_fn,
        .ctx = &dt,
    };
    char *argv_po[] = {"wp5d", "--poweroff"};
    assert(wp5d_main_impl(2, argv_po, &fb_cfg) == 0);
    assert(probe.rtc_before_shutdown);
    assert(m.regs[I2C_ADMIN_SHUTDOWN] == ADMIN_RPI_POWERING_OFF);
    mock_wp5_uninstall();
}

static void test_fw_id_glitch_recovers_and_does_not_rerun_boot_sync(const char *lock_path) {
    MockWp5 m;
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    m.regs[I2C_CONF_DST_OFFSET] = 0;
    struct tm valid_tm = {.tm_year = 2026 - 1900, .tm_mon = 5, .tm_mday = 15,
                          .tm_hour = 12, .tm_min = 0, .tm_sec = 0, .tm_wday = 1};
    mock_wp5_set_rtc_from_tm(&m, &valid_tm);
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);

    DaemonTestCtx dt = {.mock = &m, .ntp_synced = false};
    Wp5dRuntime rt = {
        .i2c_dev = -1,
        .cur_model = MODEL_UNKNOWN,
        .rtc_sync_interval_sec = 0,
        .rtc_drift_threshold_sec = 2,
        .ntp_synced_fn = test_ntp_synced_fn,
        .wall_time_fn = test_wall_time_fn,
        .mono_ms_fn = test_mono_ms_fn,
        .ctx = &dt,
    };

    bool should_exit = false;
    run_hardware_tick(&rt, &should_exit);
    assert(!should_exit);
    assert(rt.cur_model == MODEL_WITTYPI_5);
    assert(m.set_clock_called);

    /* Clear boot-sync markers and inject a single corrupted I2C_FW_ID read on tick 2 */
    m.set_clock_called = false;
    unsigned int rtc_writes_before = m.reg_writes[I2C_VREG_RX8025_SEC];
    m.glitch_read_reg = I2C_FW_ID;
    m.glitch_read_count = 1;
    m.glitch_read_value = 0xFF;

    run_hardware_tick(&rt, &should_exit);
    assert(!should_exit);
    assert(rt.cur_model == MODEL_WITTYPI_5);
    assert(!m.set_clock_called);
    assert(m.reg_writes[I2C_VREG_RX8025_SEC] == rtc_writes_before);

    if (rt.i2c_dev >= 0) close_i2c_device(rt.i2c_dev);
    mock_wp5_uninstall();
}

static volatile sig_atomic_t g_test_child_got_sigint = 0;

static void test_child_sigint_handler(int signum) {
    (void)signum;
    g_test_child_got_sigint = 1;
}

static void overwrite_pid_on_sleep(void *ctx, int iter) {
    const char *pid_path = (const char *)ctx;
    if (iter == 1) {
        FILE *fp = fopen(pid_path, "w");
        assert(fp != NULL);
        fprintf(fp, "%d", 999999);
        fclose(fp);
        raise(SIGTERM);
    }
}

/* Verify exiting wp5d does NOT unlink a PID file that has been replaced by
 * a newer daemon instance. */
static void test_pid_file_ownership_on_exit(const char *lock_path, const char *pid_path) {
    unlink(pid_path);

    MockWp5 m;
    DaemonTestCtx dt = {
        .on_sleep = overwrite_pid_on_sleep,
        .sub_ctx = (void *)pid_path,
    };
    install_mock_with_tracking(&m, &dt, lock_path);
    Wp5dConfig cfg = {
        .pid_file = pid_path,
        .disable_socket = true,
        .poll_sleep_fn = test_sleep_fn,
        .shutdown_fn = test_shutdown_fn,
        .ctx = &dt,
        .max_iterations = 5,
    };

    char *argv[] = {"wp5d"};
    assert(wp5d_main_impl(1, argv, &cfg) == 0);
    assert(file_exists(pid_path));

    FILE *fp = fopen(pid_path, "r");
    assert(fp != NULL);
    char line[32] = {0};
    assert(fgets(line, sizeof(line), fp) != NULL);
    fclose(fp);
    assert(atoi(line) == 999999);

    unlink(pid_path);
    mock_wp5_uninstall();
}

typedef struct {
    const char *pid_path;
    pid_t old_pid;
    bool checked;
} RestartTestCtx;

static void check_prior_exited_on_sleep(void *ctx, int iter) {
    RestartTestCtx *r = (RestartTestCtx *)ctx;
    if (iter == 1) {
        /* Prior daemon must already have exited before new daemon reaches loop. */
        assert(kill(r->old_pid, 0) != 0);
        FILE *fp = fopen(r->pid_path, "r");
        assert(fp != NULL);
        char line[32] = {0};
        assert(fgets(line, sizeof(line), fp) != NULL);
        fclose(fp);
        assert((pid_t)atoi(line) == getpid());
        r->checked = true;
    }
}

/* Verify a new wp5d waits for a signalled prior instance to exit before
 * replacing the PID file (avoiding premature unlink by the old daemon). */
static void test_daemon_waits_for_prior_instance_on_restart(const char *lock_path, const char *pid_path) {
    int pfd[2];
    assert(pipe(pfd) == 0);

    pid_t mid = fork();
    assert(mid >= 0);
    if (mid == 0) {
        close(pfd[0]);
        pid_t grand = fork();
        if (grand < 0) {
            _exit(2);
        }
        if (grand == 0) {
            close(pfd[1]);
            g_test_child_got_sigint = 0;
            struct sigaction sa;
            memset(&sa, 0, sizeof(sa));
            sa.sa_handler = test_child_sigint_handler;
            sigemptyset(&sa.sa_mask);
            sigaction(SIGINT, &sa, NULL);

            /* Wait for SIGINT, simulate ~100 ms shutdown, unlink only if owned. */
            while (!g_test_child_got_sigint) {
                pause();
            }
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 100000000L };
            nanosleep(&ts, NULL);
            remove_pid_file_if_owned(pid_path, getpid());
            _exit(0);
        }
        ssize_t r = write(pfd[1], &grand, sizeof(grand));
        close(pfd[1]);
        _exit(r == (ssize_t)sizeof(grand) ? 0 : 3);
    }

    close(pfd[1]);
    pid_t old_pid = -1;
    assert(read(pfd[0], &old_pid, sizeof(old_pid)) == (ssize_t)sizeof(old_pid));
    close(pfd[0]);
    int mid_status = 0;
    assert(waitpid(mid, &mid_status, 0) == mid);
    assert(WIFEXITED(mid_status) && WEXITSTATUS(mid_status) == 0);
    assert(old_pid > 0);

    /* Give grandchild a moment to install its SIGINT handler. */
    struct timespec settle = { .tv_sec = 0, .tv_nsec = 50000000L };
    nanosleep(&settle, NULL);
    assert(kill(old_pid, 0) == 0);

    FILE *fp = fopen(pid_path, "w");
    assert(fp != NULL);
    fprintf(fp, "%d", (int)old_pid);
    fclose(fp);

    MockWp5 m;
    RestartTestCtx rctx = { .pid_path = pid_path, .old_pid = old_pid, .checked = false };
    DaemonTestCtx dt = {
        .on_sleep = check_prior_exited_on_sleep,
        .sub_ctx = &rctx,
    };
    install_mock_with_tracking(&m, &dt, lock_path);
    Wp5dConfig cfg = {
        .pid_file = pid_path,
        .disable_socket = true,
        .poll_sleep_fn = test_sleep_fn,
        .shutdown_fn = test_shutdown_fn,
        .ctx = &dt,
        .max_iterations = 1,
    };

    char *argv[] = {"wp5d"};
    assert(wp5d_main_impl(1, argv, &cfg) == 0);
    assert(rctx.checked);
    assert(!file_exists(pid_path));

    mock_wp5_uninstall();
}

int main(void) {
    char lock_path[64];
    char pid_path[64];
    make_temp_path(lock_path, sizeof(lock_path), "/tmp/wp5d_lock_XXXXXX");
    make_temp_path(pid_path, sizeof(pid_path), "/tmp/wp5d_pid_XXXXXX");

    test_poweroff_and_reboot_preserve_daemon(lock_path, pid_path);
    test_signal_cleanup(lock_path, pid_path, SIGTERM);
    test_signal_cleanup(lock_path, pid_path, SIGINT);
    test_pid_file_ownership_on_exit(lock_path, pid_path);
    test_daemon_waits_for_prior_instance_on_restart(lock_path, pid_path);
    test_boot_rtc_sync_and_fd_reuse(lock_path, pid_path);
    test_shutdown_handshake(lock_path, pid_path);
    test_ntp_boot_drift_and_shutdown_sync(lock_path, pid_path);
    test_fw_id_glitch_recovers_and_does_not_rerun_boot_sync(lock_path);

    unlink(pid_path);
    unlink(lock_path);
    puts("All wp5d daemon tests passed");
    return 0;
}
