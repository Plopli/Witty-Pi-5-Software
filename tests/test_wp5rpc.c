#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define WP5D_TEST_BUILD
#include "../wp5d.c"
#include "tests/mock_wp5.h"
#include "wp5rpc.h"

static bool approx_eq(float a, float b, float eps) {
    float d = a - b;
    return (d < 0.0f ? -d : d) <= eps;
}

static void set_zone(const char *name) {
    assert(setenv("TZ", name, 1) == 0);
    tzset();
}

static void make_temp_path(char *buf, size_t size, const char *tmpl) {
    snprintf(buf, size, "%s", tmpl);
    int fd = mkstemp(buf);
    assert(fd >= 0);
    close(fd);
}

typedef struct {
    const char *sock_path;
    const char *pid_path;
    const char *lock_path;
    MockWp5 *mock;
    Wp5dAuthConfig auth;
    bool has_auth;
    int tick_ms;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool ready;
    int rc;
} ServerThreadArg;

static void on_server_ready(void *ctx) {
    ServerThreadArg *a = (ServerThreadArg *)ctx;
    pthread_mutex_lock(&a->mu);
    a->ready = true;
    pthread_cond_broadcast(&a->cv);
    pthread_mutex_unlock(&a->mu);
}

static void *server_thread_fn(void *arg) {
    ServerThreadArg *a = (ServerThreadArg *)arg;
    Wp5dConfig cfg = {
        .pid_file = a->pid_path,
        .socket_path = a->sock_path,
        .tick_interval_ms = a->tick_ms > 0 ? a->tick_ms : 5000,
        .on_ready_fn = on_server_ready,
        .ctx = a,
        .has_auth_override = a->has_auth,
        .auth_override = a->auth,
    };
    char *argv[] = {"wp5d"};
    a->rc = wp5d_main_impl(1, argv, &cfg);
    return NULL;
}

static void start_server(pthread_t *th, ServerThreadArg *a) {
    pthread_mutex_init(&a->mu, NULL);
    pthread_cond_init(&a->cv, NULL);
    a->ready = false;
    a->rc = -1;
    assert(pthread_create(th, NULL, server_thread_fn, a) == 0);
    pthread_mutex_lock(&a->mu);
    while (!a->ready) {
        pthread_cond_wait(&a->cv, &a->mu);
    }
    pthread_mutex_unlock(&a->mu);
}

static void stop_server(pthread_t th, ServerThreadArg *a) {
    wp5d_request_stop();
    assert(pthread_join(th, NULL) == 0);
    assert(a->rc == 0);
    pthread_mutex_destroy(&a->mu);
    pthread_cond_destroy(&a->cv);
}

static int connect_raw_unix(const char *sock_path) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(fd >= 0);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    assert(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    return fd;
}

/* --------------------------------------------------------------------------
 * Auth override context for testing SO_PEERCRED write-group matrix
 * -------------------------------------------------------------------------- */

typedef struct {
    Wp5PeerCred next_cred;
    uid_t supp_uid;
    gid_t supp_gid;
} AuthTestCtx;

static bool override_peer_cred(void *ctx, int client_fd, Wp5PeerCred *out) {
    (void)client_fd;
    AuthTestCtx *ac = (AuthTestCtx *)ctx;
    *out = ac->next_cred;
    return true;
}

static bool override_group_member(void *ctx, uid_t uid, gid_t target_gid) {
    AuthTestCtx *ac = (AuthTestCtx *)ctx;
    return (uid == ac->supp_uid && target_gid == ac->supp_gid);
}

/* --------------------------------------------------------------------------
 * Tests 1-3: Full RPC matrix over live Unix socket
 * -------------------------------------------------------------------------- */

static void test_full_rpc_lifecycle(const char *sock_path, const char *pid_path, const char *lock_path) {
    set_zone("Europe/Amsterdam");
    MockWp5 m;
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    m.download_chunk_size = 16;
    mock_wp5_set_temperature_c(&m, 24.5f);
    mock_wp5_set_adc(&m, I2C_VUSB_MV_MSB, 5050);
    mock_wp5_set_adc(&m, I2C_VIN_MV_MSB, 12200);
    mock_wp5_set_adc(&m, I2C_VOUT_MV_MSB, 5100);
    mock_wp5_set_adc(&m, I2C_IOUT_MA_MSB, 750);
    struct tm t = {.tm_year = 2026 - 1900, .tm_mon = 10, .tm_mday = 14,
                   .tm_hour = 14, .tm_min = 15, .tm_sec = 0, .tm_isdst = 0};
    m.wall_time_sec = mktime(&t);
    mock_wp5_set_rtc_from_tm(&m, &t);
    m.regs[I2C_CONF_DST_OFFSET] = 0;
    m.regs[I2C_CONF_DST_APPLIED] = 0;

    const char *log_data = "[2026-12-20] Daemon started\n[2026-12-20] Heartbeat OK\n";
    assert(mock_wp5_add_file_in_dir(&m, DIRECTORY_LOG, "WittyPi5.log",
                                    (const uint8_t *)log_data, strlen(log_data), false));
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);

    ServerThreadArg arg = {
        .sock_path = sock_path,
        .pid_path = pid_path,
        .lock_path = lock_path,
        .mock = &m,
        .tick_ms = 60000, /* Keep tick quiet during client assertions */
        .has_auth = true,
        .auth = {.write_group_enabled = false, .write_gid = 0},
    };
    /* Allow root override for full functional matrix */
    AuthTestCtx ac = {.next_cred = {.pid = 1, .uid = 0, .gid = 0}};
    arg.auth.auth_ctx = &ac;
    arg.auth.peer_cred_override_fn = override_peer_cred;

    pthread_t th;
    start_server(&th, &arg);

    Wp5RpcError err;
    char *json = NULL;

    /* 1. ping + status (cached vs fresh) */
    assert(wp5rpc_ping(sock_path, &json, &err) == 0);
    assert(strstr(json, "\"connected\":true") != NULL);
    free(json);

    assert(wp5rpc_get_status(sock_path, false, &json, &err) == 0);
    assert(strstr(json, "24.500") != NULL);
    free(json);

    /* Mutate hardware state; cached status stays 24.500, fresh:true sees 31.250 */
    mock_wp5_set_temperature_c(&m, 31.25f);
    assert(wp5rpc_get_status(sock_path, false, &json, &err) == 0);
    assert(strstr(json, "24.500") != NULL);
    free(json);

    assert(wp5rpc_get_status(sock_path, true, &json, &err) == 0);
    assert(strstr(json, "31.250") != NULL);
    free(json);

    /* Single corrupted I2C_FW_ID glitch retries cleanly and keeps connected:true */
    m.glitch_read_reg = I2C_FW_ID;
    m.glitch_read_count = 1;
    m.glitch_read_value = 0xFF;
    assert(wp5rpc_get_status(sock_path, true, &json, &err) == 0);
    free(json);
    assert(wp5rpc_ping(sock_path, &json, &err) == 0);
    assert(strstr(json, "\"connected\":true") != NULL);
    free(json);

    /* Unknown I2C_FW_ID fails status.get with -EIO and never drops cur_model */
    uint8_t saved_fw_id = m.regs[I2C_FW_ID];
    m.regs[I2C_FW_ID] = 0xFF;
    assert(wp5rpc_get_status(sock_path, true, &json, &err) == -EIO);
    assert(strcmp(err.code, "EIO") == 0);
    m.regs[I2C_FW_ID] = saved_fw_id;
    assert(wp5rpc_ping(sock_path, &json, &err) == 0);
    assert(strstr(json, "\"connected\":true") != NULL);
    free(json);

    /* 2. config, alarm, dst, rtc */
    Wp5ConfigValue cv = {.type = WP5_CFG_INT, .int_val = 33};
    assert(wp5rpc_set_config(sock_path, "power_cut_delay", &cv, &err) == 0);
    assert(wp5rpc_get_config(sock_path, "power_cut_delay", &json, &err) == 0);
    assert(strstr(json, "33") != NULL);
    free(json);
    assert(wp5rpc_get_config(sock_path, NULL, &json, &err) == 0);
    assert(strstr(json, "\"power_cut_delay\":33") != NULL);
    free(json);

    assert(wp5rpc_set_alarm(sock_path, "startup", 20, 7, 15, 0, &err) == 0);
    assert(wp5rpc_set_alarm(sock_path, "shutdown", 20, 21, 45, 0, &err) == 0);
    Wp5AlarmState su = {0}, sd = {0};
    assert(wp5rpc_get_alarms(sock_path, &su, &sd, &err) == 0);
    assert(su.valid && su.day == 20 && su.hour == 7 && su.minute == 15);
    assert(sd.valid && sd.day == 20 && sd.hour == 21 && sd.minute == 45);
    assert(wp5rpc_clear_alarm(sock_path, "both", &err) == 0);
    assert(wp5rpc_get_alarms(sock_path, &su, &sd, &err) == 0);
    assert(!su.valid && !sd.valid);

    /* DST set preset, get, disable */
    assert(wp5rpc_set_dst(sock_path, "cet", NULL, &err) == 0);
    Wp5DstRule dst_rule = {0};
    bool dst_applied = true;
    assert(wp5rpc_get_dst(sock_path, &dst_rule, &dst_applied, &err) == 0);
    assert(dst_rule.offset_minutes == 60 && !dst_applied);
    assert(wp5rpc_disable_dst(sock_path, &err) == 0);
    assert(wp5rpc_get_dst(sock_path, &dst_rule, &dst_applied, &err) == 0);
    assert(dst_rule.offset_minutes == 0);

    /* RTC get + sync to-rtc + to-sys */
    assert(wp5rpc_sync_rtc(sock_path, "to-rtc", &err) == 0);
    DateTime dt = {0};
    bool rtc_valid = false;
    assert(wp5rpc_get_rtc(sock_path, &dt, &rtc_valid, &err) == 0);
    assert(rtc_valid && dt.year == 2026 && dt.month == 11 && dt.day == 14);
    m.set_clock_called = false;
    assert(wp5rpc_sync_rtc(sock_path, "to-sys", &err) == 0);
    assert(m.set_clock_called);

    /* 3. schedule list/upload/activate/download/delete/purge + log.download + admin.exec */
    const char *script = "BEGIN 2026-01-01 00:00:00\nON M5\nOFF M15\n";
    assert(wp5rpc_upload_schedule(sock_path, "job1.wpi", (const uint8_t *)script, strlen(script), &err) == 0);

    char **names = NULL;
    size_t ncount = 0;
    assert(wp5rpc_list_schedules(sock_path, &names, &ncount, &err) == 0);
    assert(ncount == 1 && strcmp(names[0], "job1.wpi") == 0);
    wp5_free_string_list(names, ncount);

    assert(wp5rpc_activate_schedule(sock_path, "job1.wpi", &err) == 0);
    assert(wp5rpc_delete_schedule(sock_path, "job1.wpi", &err) == -EBUSY);
    assert(strcmp(err.code, "EBUSY") == 0);

    uint8_t *dl = NULL;
    size_t dl_len = 0;
    assert(wp5rpc_download_schedule(sock_path, "job1.wpi", &dl, &dl_len, &err) == 0);
    assert(dl_len == strlen(script) && memcmp(dl, script, dl_len) == 0);
    free(dl);

    assert(wp5rpc_purge_schedule(sock_path, &err) == 0);
    assert(wp5rpc_delete_schedule(sock_path, "job1.wpi", &err) == 0);

    assert(wp5rpc_download_log(sock_path, NULL, &dl, &dl_len, &err) == 0);
    assert(dl_len == strlen(log_data) && memcmp(dl, log_data, dl_len) == 0);
    free(dl);

    /* Persistent mid-stream corruption during log.download returns EIO with descriptive non-"OK" message */
    m.glitch_read_reg = I2C_ADMIN_DOWNLOAD;
    m.glitch_read_count = 100;
    m.glitch_read_value = 0xFF;
    assert(wp5rpc_download_log(sock_path, NULL, &dl, &dl_len, &err) == -EIO);
    assert(strcmp(err.code, "EIO") == 0);
    assert(strcmp(err.message, "OK") != 0);
    assert(strstr(err.message, "CRC") != NULL);
    m.glitch_read_count = 0;

    assert(wp5rpc_exec_admin(sock_path, "sync_conf", &err) == 0);

    /* 5. Robustness: concurrent clients, malformed JSON, unknown method, oversized line, abrupt EOF */
    int c1 = connect_raw_unix(sock_path);
    int c2 = connect_raw_unix(sock_path);
    assert(wp5_proto_write_line(c1, "{not json", 9) == 0);
    assert(wp5_proto_write_line(c2, "{\"id\":99,\"method\":\"no.such\"}", 28) == 0);

    char *resp = NULL; size_t rlen = 0;
    assert(wp5_proto_read_line(c1, &resp, &rlen, 4096) == 0);
    assert(strstr(resp, "\"EINVAL\"") != NULL);
    free(resp);

    assert(wp5_proto_read_line(c2, &resp, &rlen, 4096) == 0);
    assert(strstr(resp, "\"ENOSYS\"") != NULL);
    free(resp);

    /* Abrupt disconnect mid-line on c1 */
    const char *partial = "{\"id\":100,\"meth";
    assert(write(c1, partial, strlen(partial)) == (ssize_t)strlen(partial));
    close(c1);
    close(c2);

    /* Oversized >64 KiB request returns EMSGSIZE and server stays alive */
    int c3 = connect_raw_unix(sock_path);
    size_t big_len = WP5_PROTO_MAX_REQ_BYTES + 100;
    char *big = (char *)malloc(big_len);
    assert(big != NULL);
    memset(big, 'x', big_len);
    assert(wp5_proto_write_line(c3, big, big_len) == 0);
    free(big);
    assert(wp5_proto_read_line(c3, &resp, &rlen, 4096) == 0);
    assert(strstr(resp, "\"EMSGSIZE\"") != NULL);
    free(resp);
    close(c3);

    /* Daemon still serves healthy requests */
    assert(wp5rpc_ping(sock_path, &json, &err) == 0);
    free(json);

    /* 6a. wp5d --poweroff / --reboot socket-first delivery while daemon is live */
    Wp5dConfig cli_cfg = {.socket_path = sock_path, .pid_file = pid_path};
    char *argv_off[] = {"wp5d", "--poweroff"};
    assert(wp5d_main_impl(2, argv_off, &cli_cfg) == 0);
    assert(m.regs[I2C_ADMIN_SHUTDOWN] == ADMIN_RPI_POWERING_OFF);

    char *argv_reb[] = {"wp5d", "--reboot"};
    assert(wp5d_main_impl(2, argv_reb, &cli_cfg) == 0);
    assert(m.regs[I2C_ADMIN_SHUTDOWN] == ADMIN_RPI_REBOOTING);

    stop_server(th, &arg);
    mock_wp5_uninstall();

    /* 6b. wp5d --poweroff / --reboot direct-I2C fallback when socket is gone */
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);
    assert(wp5d_main_impl(2, argv_off, &cli_cfg) == 0);
    assert(m.regs[I2C_ADMIN_SHUTDOWN] == ADMIN_RPI_POWERING_OFF);
    assert(wp5d_main_impl(2, argv_reb, &cli_cfg) == 0);
    assert(m.regs[I2C_ADMIN_SHUTDOWN] == ADMIN_RPI_REBOOTING);
    mock_wp5_uninstall();
    (void)approx_eq;
}

/* --------------------------------------------------------------------------
 * Test 4: SO_PEERCRED write-group resolution and authorization matrix
 * -------------------------------------------------------------------------- */

static void test_auth_matrix(const char *sock_path, const char *pid_path, const char *lock_path) {
    /* Resolve tests */
    Wp5dAuthConfig resolved = {0};
    char ebuf[128] = "";
    assert(wp5d_auth_resolve_write_group("12345", NULL, &resolved, ebuf, sizeof(ebuf)) == 0);
    assert(resolved.write_group_enabled && resolved.write_gid == 12345);

    struct group *mygr = getgrgid(getgid());
    if (mygr != NULL) {
        assert(wp5d_auth_resolve_write_group(mygr->gr_name, NULL, &resolved, ebuf, sizeof(ebuf)) == 0);
        assert(resolved.write_group_enabled && resolved.write_gid == mygr->gr_gid);
    }

    assert(wp5d_auth_resolve_write_group("none", "12345", &resolved, ebuf, sizeof(ebuf)) == 0);
    assert(!resolved.write_group_enabled);

    assert(wp5d_auth_resolve_write_group("wp5_definitely_no_such_group_99", NULL, &resolved, ebuf, sizeof(ebuf)) == -ENOENT);
    assert(ebuf[0] != '\0');

    /* Live socket auth matrix with write_gid = 12345 */
    MockWp5 m;
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);

    AuthTestCtx ac = {
        .next_cred = {.pid = 10, .uid = 1000, .gid = 1000},
        .supp_uid = 1001,
        .supp_gid = 12345,
    };
    ServerThreadArg arg = {
        .sock_path = sock_path,
        .pid_path = pid_path,
        .lock_path = lock_path,
        .mock = &m,
        .tick_ms = 60000,
        .has_auth = true,
        .auth = {
            .write_group_enabled = true,
            .write_gid = 12345,
            .auth_ctx = &ac,
            .peer_cred_override_fn = override_peer_cred,
            .group_member_fn = override_group_member,
        },
    };
    pthread_t th;
    start_server(&th, &arg);

    Wp5RpcError err;
    char *json = NULL;
    Wp5ConfigValue cv = {.type = WP5_CFG_INT, .int_val = 20};

    /* Unprivileged user: read OK, write EACCES */
    ac.next_cred = (Wp5PeerCred){.pid = 10, .uid = 1000, .gid = 1000};
    assert(wp5rpc_ping(sock_path, &json, &err) == 0);
    free(json);
    assert(wp5rpc_get_status(sock_path, false, &json, &err) == 0);
    free(json);
    assert(wp5rpc_set_config(sock_path, "power_cut_delay", &cv, &err) == -EACCES);
    assert(strcmp(err.code, "EACCES") == 0);

    /* Non-root matching primary GID: write OK */
    ac.next_cred = (Wp5PeerCred){.pid = 11, .uid = 1002, .gid = 12345};
    cv.int_val = 21;
    assert(wp5rpc_set_config(sock_path, "power_cut_delay", &cv, &err) == 0);

    /* Non-root matching supplementary group: write OK */
    ac.next_cred = (Wp5PeerCred){.pid = 12, .uid = 1001, .gid = 1001};
    cv.int_val = 22;
    assert(wp5rpc_set_config(sock_path, "power_cut_delay", &cv, &err) == 0);

    /* Root always succeeds */
    ac.next_cred = (Wp5PeerCred){.pid = 1, .uid = 0, .gid = 0};
    cv.int_val = 23;
    assert(wp5rpc_set_config(sock_path, "power_cut_delay", &cv, &err) == 0);

    stop_server(th, &arg);
    mock_wp5_uninstall();

    /* Root succeeds even with write_group = none */
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    mock_wp5_install(&m);
    arg.auth.write_group_enabled = false;
    arg.auth.write_gid = 0;
    start_server(&th, &arg);

    ac.next_cred = (Wp5PeerCred){.pid = 10, .uid = 1000, .gid = 1000};
    assert(wp5rpc_set_config(sock_path, "power_cut_delay", &cv, &err) == -EACCES);
    ac.next_cred = (Wp5PeerCred){.pid = 1, .uid = 0, .gid = 0};
    assert(wp5rpc_set_config(sock_path, "power_cut_delay", &cv, &err) == 0);

    stop_server(th, &arg);
    mock_wp5_uninstall();
}

typedef struct {
    int fd;
    const char *payload;
    size_t len;
    int rc;
} BigWriterArg;

static void *big_writer_thread(void *p) {
    BigWriterArg *a = (BigWriterArg *)p;
    a->rc = wp5_proto_write_line(a->fd, a->payload, a->len);
    close(a->fd);
    return NULL;
}

static void test_large_log_download_256kib(const char *sock_path, const char *pid_path, const char *lock_path) {
    /* 1. Direct non-blocking AF_UNIX write/read across small SO_SNDBUF (384 KiB payload) */
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    int flags = fcntl(sv[0], F_GETFL, 0);
    assert(flags >= 0 && fcntl(sv[0], F_SETFL, flags | O_NONBLOCK) == 0);
    int sndbuf = 16384;
    (void)setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    const size_t wire_len = 384 * 1024;
    char *wire_buf = (char *)malloc(wire_len + 1);
    assert(wire_buf != NULL);
    for (size_t i = 0; i < wire_len; ++i) {
        wire_buf[i] = (char)('A' + (i % 26));
    }
    wire_buf[wire_len] = '\0';

    BigWriterArg wa = {.fd = sv[0], .payload = wire_buf, .len = wire_len, .rc = -999};
    pthread_t wth;
    assert(pthread_create(&wth, NULL, big_writer_thread, &wa) == 0);

    char *got_line = NULL;
    size_t got_len = 0;
    assert(wp5_proto_read_line(sv[1], &got_line, &got_len, WP5_PROTO_MAX_RESP_BYTES) == 0);
    close(sv[1]);
    assert(pthread_join(wth, NULL) == 0);
    assert(wa.rc == 0);
    assert(got_len == wire_len && memcmp(got_line, wire_buf, wire_len) == 0);
    free(got_line);
    free(wire_buf);

    /* 2. End-to-end 256 KiB /log/WittyPi5.log download (~350 KiB base64 JSON > SO_SNDBUF) */
    const size_t log_size = 256 * 1024;
    uint8_t *big_log = (uint8_t *)malloc(log_size);
    assert(big_log != NULL);
    size_t pos = 0;
    unsigned int seq = 0;
    while (pos < log_size) {
        char line[64];
        int n = snprintf(line, sizeof(line), "[2026-12-20 20:00:%02u] Soak line #%06u OK\n",
                         seq % 60u, seq);
        seq++;
        size_t copy = (size_t)n;
        if (pos + copy > log_size) copy = log_size - pos;
        memcpy(big_log + pos, line, copy);
        pos += copy;
    }

    MockWp5 m;
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    m.download_chunk_size = 4000;
    assert(mock_wp5_add_ext_file_in_dir(&m, DIRECTORY_LOG, "WittyPi5.log", big_log, log_size, false));
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);

    ServerThreadArg arg = {
        .sock_path = sock_path,
        .pid_path = pid_path,
        .lock_path = lock_path,
        .mock = &m,
        .tick_ms = 60000,
        .has_auth = true,
        .auth = {.write_group_enabled = false, .write_gid = 0},
    };
    pthread_t th;
    start_server(&th, &arg);

    Wp5RpcError err;
    uint8_t *dl = NULL;
    size_t dl_len = 0;
    assert(wp5rpc_download_log(sock_path, NULL, &dl, &dl_len, &err) == 0);
    assert(dl_len == log_size && memcmp(dl, big_log, log_size) == 0);
    free(dl);

    stop_server(th, &arg);
    mock_wp5_uninstall();
    free(big_log);
}

static void test_log_ext_rpc_and_stock_v18_fallback(const char *sock_path, const char *pid_path, const char *lock_path) {
    MockWp5 m;
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    m.download_chunk_size = 4000;
    m.ram_log_len = 4200;
    for (size_t i = 0; i < m.ram_log_len; ++i) m.ram_log[i] = (uint8_t)('0' + (i % 10));
    uint8_t *big_log = (uint8_t *)malloc(10000);
    assert(big_log != NULL);
    for (size_t i = 0; i < 10000; ++i) big_log[i] = (uint8_t)('A' + (i % 26));
    assert(mock_wp5_add_ext_file_in_dir(&m, DIRECTORY_LOG, "WittyPi5.log", big_log, 10000, false));
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);

    ServerThreadArg arg = {
        .sock_path = sock_path,
        .pid_path = pid_path,
        .lock_path = lock_path,
        .mock = &m,
        .tick_ms = 60000,
        .has_auth = true,
        .auth = {.write_group_enabled = false, .write_gid = 0},
    };
    AuthTestCtx ac = {.next_cred = {.pid = 1, .uid = 0, .gid = 0}};
    arg.auth.auth_ctx = &ac;
    arg.auth.peer_cred_override_fn = override_peer_cred;
    pthread_t th;
    start_server(&th, &arg);

    Wp5RpcError err;
    char *ping_json = NULL;
    assert(wp5rpc_ping(sock_path, &ping_json, &err) == 0);
    Wp5PingResult pr;
    assert(wp5rpc_parse_ping_json(ping_json, &pr));
    assert(pr.ext_caps == (WP5_CAP_LOG_EXT | WP5_CAP_TRANSFER_EXT | WP5_CAP_TELEMETRY_EXT | WP5_CAP_OTA_EXT));
    free(ping_json);

    /* Missing ext_caps in an older daemon response defaults to 0 */
    assert(wp5rpc_parse_ping_json("{\"version\":\"5.4.0\",\"pid\":1,\"connected\":true}", &pr));
    assert(pr.ext_caps == 0);

    uint8_t *dl = NULL; size_t dl_len = 0;
    assert(wp5rpc_log_live(sock_path, &dl, &dl_len, &err) == 0);
    assert(dl_len == m.ram_log_len && memcmp(dl, m.ram_log, dl_len) == 0);
    free(dl);

    assert(wp5rpc_log_tail(sock_path, 1, &dl, &dl_len, &err) == 0);
    assert(dl_len == 1024 && memcmp(dl, big_log + (10000 - 1024), 1024) == 0);
    free(dl);

    /* Unprivileged peer cannot truncate log */
    ac.next_cred = (Wp5PeerCred){.pid = 42, .uid = 1000, .gid = 1000};
    assert(wp5rpc_log_truncate(sock_path, &err) == -EACCES);
    assert(strcmp(err.code, "EACCES") == 0);

    ac.next_cred = (Wp5PeerCred){.pid = 1, .uid = 0, .gid = 0};
    assert(wp5rpc_log_truncate(sock_path, &err) == 0);
    assert(mock_wp5_find_file_in_dir(&m, DIRECTORY_LOG, "WittyPi5.log")->size == 0);

    /* Transient chunk CRC fault during log.tail recovers cleanly via 0xA964 */
    assert(mock_wp5_add_ext_file_in_dir(&m, DIRECTORY_LOG, "WittyPi5.log", big_log, 10000, false));
    m.download_resend_count = 0;
    m.fault_dl_chunk_index = 0;
    m.fault_dl_remaining = 1;
    m.fault_dl_nack = false;
    assert(wp5rpc_log_tail(sock_path, 1, &dl, &dl_len, &err) == 0);
    assert(m.download_resend_count == 1);
    assert(dl_len == 1024 && memcmp(dl, big_log + (10000 - 1024), 1024) == 0);
    free(dl);

    /* Extended telemetry in status.get + extended power config keys */
    m.ext_status_flags = WP5_EXT_FLAG_RPI_3V3 | WP5_EXT_FLAG_VIN_RECOVERABLE;
    m.ext_failover_count = 7;
    m.ext_watchdog_resets = 1;
    char *stat_json = NULL;
    assert(wp5rpc_get_status(sock_path, true, &stat_json, &err) == 0);
    Wp5StatusSnapshot ext_snap;
    assert(wp5rpc_parse_status_ext_json(stat_json, &ext_snap));
    assert(ext_snap.ext_caps == (WP5_CAP_LOG_EXT | WP5_CAP_TRANSFER_EXT | WP5_CAP_TELEMETRY_EXT | WP5_CAP_OTA_EXT));
    assert(ext_snap.ext_telemetry_valid);
    assert(ext_snap.rpi_3v3_present && !ext_snap.hw_watchdog_reboot && ext_snap.vin_recoverable && !ext_snap.usb_msc_mounted);
    assert(ext_snap.failover_count == 7 && ext_snap.watchdog_resets == 1);
    free(stat_json);

    Wp5ConfigValue cv = {.type = WP5_CFG_INT, .int_val = 4};
    assert(wp5rpc_set_config(sock_path, "low_voltage_debounce", &cv, &err) == 0);
    cv.int_val = 1;
    assert(wp5rpc_set_config(sock_path, "early_power_cut", &cv, &err) == 0);
    cv.int_val = 61;
    assert(wp5rpc_set_config(sock_path, "low_voltage_debounce", &cv, &err) == -EINVAL);
    cv.int_val = -1;
    assert(wp5rpc_set_config(sock_path, "low_voltage_debounce", &cv, &err) == -EINVAL);
    cv.int_val = 2;
    assert(wp5rpc_set_config(sock_path, "early_power_cut", &cv, &err) == -EINVAL);

    /* Missing ext_telemetry in older daemon JSON parses as invalid */
    assert(wp5rpc_parse_status_ext_json("{\"model\":\"Witty Pi 5\"}", &ext_snap));
    assert(ext_snap.ext_caps == 0 && !ext_snap.ext_telemetry_valid);

    /* Stock v1.8 returns ENOSYS for log ext & power ext config, and ext_telemetry: null */
    mock_wp5_set_stock_v18(&m);
    assert(wp5rpc_ping(sock_path, &ping_json, &err) == 0);
    assert(wp5rpc_parse_ping_json(ping_json, &pr) && pr.ext_caps == 0);
    free(ping_json);

    assert(wp5rpc_get_status(sock_path, true, &stat_json, &err) == 0);
    assert(strstr(stat_json, "\"ext_telemetry\":null") != NULL);
    assert(wp5rpc_parse_status_ext_json(stat_json, &ext_snap));
    assert(ext_snap.ext_caps == 0 && !ext_snap.ext_telemetry_valid);
    free(stat_json);

    cv.int_val = 3;
    assert(wp5rpc_set_config(sock_path, "low_voltage_debounce", &cv, &err) == -ENOSYS);
    assert(strcmp(err.code, "ENOSYS") == 0);
    assert(wp5rpc_set_config(sock_path, "early_power_cut", &cv, &err) == -ENOSYS);
    assert(strcmp(err.code, "ENOSYS") == 0);
    char *cfg_json = NULL;
    assert(wp5rpc_get_config(sock_path, "low_voltage_debounce", &cfg_json, &err) == -ENOSYS);
    assert(wp5rpc_get_config(sock_path, "early_power_cut", &cfg_json, &err) == -ENOSYS);
    assert(wp5rpc_get_config(sock_path, NULL, &cfg_json, &err) == 0);
    assert(strstr(cfg_json, "low_voltage_debounce") == NULL);
    assert(strstr(cfg_json, "early_power_cut") == NULL);
    free(cfg_json);

    assert(wp5rpc_log_live(sock_path, &dl, &dl_len, &err) == -ENOSYS);
    assert(strcmp(err.code, "ENOSYS") == 0);
    assert(wp5rpc_log_tail(sock_path, 8, &dl, &dl_len, &err) == -ENOSYS);
    assert(strcmp(err.code, "ENOSYS") == 0);
    assert(wp5rpc_log_truncate(sock_path, &err) == -ENOSYS);
    assert(strcmp(err.code, "ENOSYS") == 0);

    stop_server(th, &arg);
    mock_wp5_uninstall();
    free(big_log);
}

static void test_firmware_ota_rpc_e2e_and_auth(const char *sock_path, const char *pid_path, const char *lock_path) {
    MockWp5 m;
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    m.download_chunk_size = 32;
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);

    ServerThreadArg arg = {
        .sock_path = sock_path,
        .pid_path = pid_path,
        .lock_path = lock_path,
        .mock = &m,
        .has_auth = true,
        .tick_ms = 60000,
    };
    AuthTestCtx ac = {.next_cred = {.pid = 1, .uid = 1000, .gid = 1000}};
    arg.auth.auth_ctx = &ac;
    arg.auth.peer_cred_override_fn = override_peer_cred;
    pthread_t th;
    start_server(&th, &arg);

    Wp5RpcError err;
    Wp5OtaInfo info;

    /* Synthetic valid 2-page TBYB image */
    const size_t img_size = WP5_OTA_PAGE_SIZE + 512u;
    uint8_t img[2 * WP5_OTA_PAGE_SIZE];
    for (size_t i = 0; i < img_size; ++i) img[i] = (uint8_t)((i * 13u + 5u) & 0xFFu);
    img[0] = 0x00; img[1] = 0x20; img[2] = 0x08; img[3] = 0x20;
    img[4] = 0x5D; img[5] = 0x01; img[6] = 0x00; img[7] = 0x10;
    uint32_t words[5] = {
        WP5_PICOBIN_BLOCK_MARKER_START,
        (0x9021u << 16) | (1u << 8) | WP5_PICOBIN_ITEM_1BS_IMAGE_TYPE,
        (1u << 8) | WP5_PICOBIN_ITEM_2BS_LAST,
        0x0002B514u,
        WP5_PICOBIN_BLOCK_MARKER_END,
    };
    memcpy(img + 0x138u, words, sizeof(words));
    uint8_t sha[WP5_SHA256_DIGEST_SIZE];
    char sha_hex[65];
    wp5_sha256_bytes(img, img_size, sha);
    wp5_sha256_to_hex(sha, sha_hex);

    /* Unprivileged peer: firmware.info allowed; all 6 mutating OTA RPCs denied with EACCES */
    assert(wp5rpc_firmware_info(sock_path, &info, NULL, &err) == 0);
    assert(info.partitioned && info.active_slot == 0 && info.target_slot == 1 && !info.tbyb_pending);
    assert(wp5rpc_firmware_ota_begin(sock_path, FW_ID_WITTYPI_5, (uint32_t)img_size, sha_hex, true, &err) == -EACCES);
    assert(wp5rpc_firmware_ota_write_page(sock_path, 0, img, 128, &err) == -EACCES);
    assert(wp5rpc_firmware_ota_verify(sock_path, &err) == -EACCES);
    assert(wp5rpc_firmware_ota_apply(sock_path, &err) == -EACCES);
    assert(wp5rpc_firmware_ota_commit(sock_path, NULL, NULL, &err) == -EACCES);
    assert(wp5rpc_firmware_ota_abort(sock_path, &err) == -EACCES);

    /* Privileged peer: full E2E OTA lifecycle */
    ac.next_cred = (Wp5PeerCred){.pid = 1, .uid = 0, .gid = 0};
    assert(wp5rpc_firmware_ota_begin(sock_path, FW_ID_WITTYPI_5, (uint32_t)img_size, sha_hex, true, &err) == 0);
    assert(wp5rpc_firmware_ota_write_page(sock_path, 0, img, WP5_OTA_PAGE_SIZE, &err) == 0);
    assert(wp5rpc_firmware_ota_write_page(sock_path, 1, img + WP5_OTA_PAGE_SIZE, 512u, &err) == 0);
    assert(wp5rpc_firmware_ota_verify(sock_path, &err) == 0);
    assert(wp5rpc_firmware_ota_apply(sock_path, &err) == 0);

    assert(wp5rpc_firmware_info(sock_path, &info, NULL, &err) == 0);
    assert(info.active_slot == 1 && info.target_slot == 0 && info.tbyb_pending);

    char *ping_json = NULL;
    Wp5PingResult pr;
    assert(wp5rpc_ping(sock_path, &ping_json, &err) == 0);
    assert(wp5rpc_parse_ping_json(ping_json, &pr) && pr.has_fw_version && strcmp(pr.fw_version, "1.8") == 0);
    free(ping_json);
    ping_json = NULL;

    assert(wp5rpc_firmware_ota_commit(sock_path, &info, NULL, &err) == 0);
    assert(info.active_slot == 1 && !info.tbyb_pending);

    assert(wp5rpc_ping(sock_path, &ping_json, &err) == 0);
    assert(wp5rpc_parse_ping_json(ping_json, &pr) && pr.has_fw_version && strcmp(pr.fw_version, "1.8") == 0);
    free(ping_json);
    ping_json = NULL;

    /* Abort path */
    assert(wp5rpc_firmware_ota_begin(sock_path, FW_ID_WITTYPI_5, (uint32_t)img_size, sha_hex, true, &err) == 0);
    assert(wp5rpc_firmware_ota_abort(sock_path, &err) == 0);
    assert(wp5rpc_firmware_info(sock_path, &info, NULL, &err) == 0);
    assert(strcmp(info.ota_state, "idle") == 0);

    /* Pre-OTA firmware (ext_caps = 0x07) returns ENOSYS */
    m.ext_caps = WP5_CAP_LOG_EXT | WP5_CAP_TRANSFER_EXT | WP5_CAP_TELEMETRY_EXT;
    assert(wp5rpc_firmware_info(sock_path, &info, NULL, &err) == -ENOSYS);
    assert(strcmp(err.code, "ENOSYS") == 0);
    assert(wp5rpc_firmware_ota_begin(sock_path, FW_ID_WITTYPI_5, (uint32_t)img_size, sha_hex, true, &err) == -ENOSYS);

    stop_server(th, &arg);
    mock_wp5_uninstall();
}

int main(void) {
    char sock_path[64], pid_path[64], lock_path[64];
    make_temp_path(sock_path, sizeof(sock_path), "/tmp/wp5rpc_sock_XXXXXX");
    unlink(sock_path);
    make_temp_path(pid_path, sizeof(pid_path), "/tmp/wp5rpc_pid_XXXXXX");
    make_temp_path(lock_path, sizeof(lock_path), "/tmp/wp5rpc_lock_XXXXXX");

    test_full_rpc_lifecycle(sock_path, pid_path, lock_path);
    test_auth_matrix(sock_path, pid_path, lock_path);
    test_large_log_download_256kib(sock_path, pid_path, lock_path);
    test_log_ext_rpc_and_stock_v18_fallback(sock_path, pid_path, lock_path);
    test_firmware_ota_rpc_e2e_and_auth(sock_path, pid_path, lock_path);

    unlink(sock_path);
    unlink(pid_path);
    unlink(lock_path);
    puts("All wp5rpc integration tests passed");
    return 0;
}
