#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define WP5D_TEST_BUILD
#include "../wp5d.c"
#include "tests/mock_wp5.h"

extern void wp5_set_test_options(const char *app_lock_path, bool no_delay);
extern int wp5_main_impl(int argc, char *argv[]);

static void make_temp_path(char *buf, size_t size, const char *tmpl) {
    snprintf(buf, size, "%s", tmpl);
    int fd = mkstemp(buf);
    assert(fd >= 0);
    close(fd);
}

static char *read_fd_all(int fd) {
    assert(lseek(fd, 0, SEEK_SET) == 0);
    off_t sz = lseek(fd, 0, SEEK_END);
    assert(sz >= 0);
    assert(lseek(fd, 0, SEEK_SET) == 0);
    char *buf = (char *)malloc((size_t)sz + 1);
    assert(buf != NULL);
    size_t got = 0;
    while (got < (size_t)sz) {
        ssize_t n = read(fd, buf + got, (size_t)sz - got);
        assert(n > 0);
        got += (size_t)n;
    }
    buf[sz] = '\0';
    return buf;
}

static int run_wp5_interactive(int argc, char **argv, const char *stdin_text,
                               char **out_buf, char **err_buf) {
    char in_p[64], out_p[64], err_p[64];
    make_temp_path(in_p, sizeof(in_p), "/tmp/wp5_in_XXXXXX");
    make_temp_path(out_p, sizeof(out_p), "/tmp/wp5_out_XXXXXX");
    make_temp_path(err_p, sizeof(err_p), "/tmp/wp5_err_XXXXXX");

    int in_fd = open(in_p, O_RDWR);
    int out_fd = open(out_p, O_RDWR);
    int err_fd = open(err_p, O_RDWR);
    assert(in_fd >= 0 && out_fd >= 0 && err_fd >= 0);

    if (stdin_text && *stdin_text) {
        size_t len = strlen(stdin_text);
        assert(write(in_fd, stdin_text, len) == (ssize_t)len);
    }
    assert(lseek(in_fd, 0, SEEK_SET) == 0);

    fflush(stdout);
    fflush(stderr);
    int saved_in = dup(STDIN_FILENO);
    int saved_out = dup(STDOUT_FILENO);
    int saved_err = dup(STDERR_FILENO);
    assert(saved_in >= 0 && saved_out >= 0 && saved_err >= 0);

    assert(dup2(in_fd, STDIN_FILENO) >= 0);
    assert(dup2(out_fd, STDOUT_FILENO) >= 0);
    assert(dup2(err_fd, STDERR_FILENO) >= 0);
    clearerr(stdin);
    clearerr(stdout);
    clearerr(stderr);
    (void)fflush(stdin);
    (void)fseek(stdin, 0, SEEK_SET);

    int rc = wp5_main_impl(argc, argv);

    fflush(stdout);
    fflush(stderr);
    assert(dup2(saved_in, STDIN_FILENO) >= 0);
    assert(dup2(saved_out, STDOUT_FILENO) >= 0);
    assert(dup2(saved_err, STDERR_FILENO) >= 0);
    clearerr(stdin);
    clearerr(stdout);
    clearerr(stderr);
    close(saved_in);
    close(saved_out);
    close(saved_err);

    *out_buf = read_fd_all(out_fd);
    *err_buf = read_fd_all(err_fd);

    close(in_fd);
    close(out_fd);
    close(err_fd);
    unlink(in_p);
    unlink(out_p);
    unlink(err_p);
    return rc;
}

typedef struct {
    Wp5PeerCred next_cred;
} AuthTestCtx;

static bool override_peer_cred(void *ctx, int client_fd, Wp5PeerCred *out) {
    (void)client_fd;
    AuthTestCtx *ac = (AuthTestCtx *)ctx;
    *out = ac->next_cred;
    return true;
}

typedef struct {
    const char *sock_path;
    const char *pid_path;
    MockWp5 *mock;
    Wp5dAuthConfig auth;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool ready;
    int rc;
} ServerArg;

static bool srv_ntp_fn(void *ctx) {
    (void)ctx;
    return true;
}

static time_t srv_wall_fn(void *ctx) {
    ServerArg *a = (ServerArg *)ctx;
    return a->mock->wall_time_sec;
}

static void on_srv_ready(void *ctx) {
    ServerArg *a = (ServerArg *)ctx;
    pthread_mutex_lock(&a->mu);
    a->ready = true;
    pthread_cond_broadcast(&a->cv);
    pthread_mutex_unlock(&a->mu);
}

static void *srv_thread(void *arg) {
    ServerArg *a = (ServerArg *)arg;
    Wp5dConfig cfg = {
        .pid_file = a->pid_path,
        .socket_path = a->sock_path,
        .tick_interval_ms = 60000,
        .on_ready_fn = on_srv_ready,
        .ntp_synced_fn = srv_ntp_fn,
        .wall_time_fn = srv_wall_fn,
        .ctx = a,
        .has_auth_override = true,
        .auth_override = a->auth,
    };
    char *argv[] = {"wp5d"};
    a->rc = wp5d_main_impl(1, argv, &cfg);
    return NULL;
}

int main(void) {
    assert(setenv("TZ", "Europe/Amsterdam", 1) == 0);
    tzset();

    char sock_path[64], pid_path[64], lock_path[64], app_lock_path[64];
    make_temp_path(sock_path, sizeof(sock_path), "/tmp/wp5_ui_sock_XXXXXX");
    unlink(sock_path);
    make_temp_path(pid_path, sizeof(pid_path), "/tmp/wp5_ui_pid_XXXXXX");
    make_temp_path(lock_path, sizeof(lock_path), "/tmp/wp5_ui_lock_XXXXXX");
    make_temp_path(app_lock_path, sizeof(app_lock_path), "/tmp/wp5_ui_app_XXXXXX");

    wp5_set_test_options(app_lock_path, true);

    MockWp5 m;
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    mock_wp5_set_temperature_c(&m, 22.5f);
    mock_wp5_set_adc(&m, I2C_VUSB_MV_MSB, 5050);
    mock_wp5_set_adc(&m, I2C_VIN_MV_MSB, 12100);
    mock_wp5_set_adc(&m, I2C_VOUT_MV_MSB, 5080);
    mock_wp5_set_adc(&m, I2C_IOUT_MA_MSB, 640);
    struct tm t = {.tm_year = 2026 - 1900, .tm_mon = 10, .tm_mday = 14,
                   .tm_hour = 14, .tm_min = 15, .tm_sec = 0, .tm_isdst = 0};
    m.wall_time_sec = mktime(&t);
    mock_wp5_set_rtc_from_tm(&m, &t);
    m.regs[I2C_CONF_DST_OFFSET] = 0;
    m.regs[I2C_CONF_DST_APPLIED] = 0;
    m.regs[I2C_CONF_POWER_CUT_DELAY] = 3;
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);

    char *out = NULL, *err = NULL;

    /* 1. --help and --version exit 0 without touching mock or wp5d */
    char *a_help[] = {"wp5", "--help"};
    assert(run_wp5_interactive(2, a_help, "", &out, &err) == 0);
    assert(strstr(out, "--direct") != NULL);
    assert(m.total_reads == 0 && m.total_writes == 0);
    free(out); free(err);

    char *a_ver[] = {"wp5", "--version"};
    assert(run_wp5_interactive(2, a_ver, "", &out, &err) == 0);
    assert(strstr(out, SOFTWARE_VERSION_STR) != NULL);
    assert(m.total_reads == 0 && m.total_writes == 0);
    free(out); free(err);

    /* 2. Default RPC mode fails cleanly when socket does not exist */
    char *a_nosock[] = {"wp5", "--socket", "/tmp/wp5_missing_socket_xyz.sock"};
    assert(run_wp5_interactive(3, a_nosock, "14\n", &out, &err) == 1);
    assert(strstr(err, "Cannot connect to wp5d") != NULL);
    assert(strstr(err, "--direct") != NULL);
    assert(m.total_reads == 0 && m.total_writes == 0);
    free(out); free(err);

    /* Start live wp5d server thread */
    AuthTestCtx ac = {.next_cred = {.pid = 1, .uid = 0, .gid = 0}};
    ServerArg arg = {
        .sock_path = sock_path,
        .pid_path = pid_path,
        .mock = &m,
        .auth = {.write_group_enabled = false, .write_gid = 0, .auth_ctx = &ac,
                 .peer_cred_override_fn = override_peer_cred},
    };
    pthread_mutex_init(&arg.mu, NULL);
    pthread_cond_init(&arg.cv, NULL);
    pthread_t th;
    assert(pthread_create(&th, NULL, srv_thread, &arg) == 0);
    pthread_mutex_lock(&arg.mu);
    while (!arg.ready) pthread_cond_wait(&arg.cv, &arg.mu);
    pthread_mutex_unlock(&arg.mu);

    /* 3. Default RPC mode renders info bar and exits cleanly on choice 14 */
    char *a_rpc[] = {"wp5", "--socket", sock_path};
    assert(run_wp5_interactive(3, a_rpc, "14\n", &out, &err) == 0);
    assert(strstr(out, "Witty Pi 5") != NULL);
    assert(strstr(out, "22.500") != NULL);
    assert(strstr(out, "Exit now.") != NULL);
    free(out); free(err);

    /* 4. Authorized RPC write via menu (11 -> 2 -> 7 -> 14) */
    assert(run_wp5_interactive(3, a_rpc, "11\n2\n7\n14\n", &out, &err) == 0);
    if (!strstr(out, "Power cut delay is set to 7 seconds!")) {
        fprintf(stderr, "TEST4 OUT:\n%s\nTEST4 ERR:\n%s\n", out, err);
        abort();
    }
    assert(m.regs[I2C_CONF_POWER_CUT_DELAY] == 7);
    free(out); free(err);

    /* 5. Unprivileged peer: can view info bar, write denied cleanly */
    ac.next_cred = (Wp5PeerCred){.pid = 42, .uid = 1000, .gid = 1000};
    assert(run_wp5_interactive(3, a_rpc, "11\n2\n12\n14\n", &out, &err) == 0);
    assert(strstr(out, "22.500") != NULL);
    if (!strstr(out, "Permission denied")) {
        fprintf(stderr, "TEST5 OUT:\n%s\nTEST5 ERR:\n%s\n", out, err);
        abort();
    }
    assert(m.regs[I2C_CONF_POWER_CUT_DELAY] == 7);
    free(out); free(err);

    /* Stop wp5d server thread before testing --direct mode */
    wp5d_request_stop();
    assert(pthread_join(th, NULL) == 0);
    assert(arg.rc == 0);
    pthread_mutex_destroy(&arg.mu);
    pthread_cond_destroy(&arg.cv);

    /* 6. --direct mode works without wp5d running */
    char *a_direct[] = {"wp5", "--direct"};
    assert(run_wp5_interactive(2, a_direct, "14\n", &out, &err) == 0);
    assert(strstr(out, "Witty Pi 5") != NULL);
    assert(strstr(out, "22.500") != NULL);
    assert(strstr(out, "Exit now.") != NULL);
    free(out); free(err);

    mock_wp5_uninstall();
    unlink(sock_path);
    unlink(pid_path);
    unlink(lock_path);
    unlink(app_lock_path);

    puts("All wp5 interactive tests passed");
    return 0;
}
