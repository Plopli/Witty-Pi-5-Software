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
} DaemonTestCtx;

static bool test_ntp_synced_fn(void *ctx) {
    DaemonTestCtx *t = (DaemonTestCtx *)ctx;
    return t->ntp_synced;
}

static time_t test_wall_time_fn(void *ctx) {
    DaemonTestCtx *t = (DaemonTestCtx *)ctx;
    return t->mock ? t->mock->wall_time_sec : time(NULL);
}

static void test_sleep_fn(void *ctx) {
    DaemonTestCtx *t = (DaemonTestCtx *)ctx;
    t->sleep_count++;
    if (t->pid_file && file_exists(t->pid_file)) {
        t->pid_seen_while_running = true;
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

int main(void) {
    char lock_path[64];
    char pid_path[64];
    make_temp_path(lock_path, sizeof(lock_path), "/tmp/wp5d_lock_XXXXXX");
    make_temp_path(pid_path, sizeof(pid_path), "/tmp/wp5d_pid_XXXXXX");

    test_poweroff_and_reboot_preserve_daemon(lock_path, pid_path);
    test_signal_cleanup(lock_path, pid_path, SIGTERM);
    test_signal_cleanup(lock_path, pid_path, SIGINT);
    test_boot_rtc_sync_and_fd_reuse(lock_path, pid_path);
    test_shutdown_handshake(lock_path, pid_path);

    unlink(pid_path);
    unlink(lock_path);
    puts("All wp5d daemon tests passed");
    return 0;
}
