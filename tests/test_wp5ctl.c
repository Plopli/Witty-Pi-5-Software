#define _GNU_SOURCE
#include <assert.h>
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

extern int wp5ctl_main_impl(int argc, char *argv[], FILE *out, FILE *err);
extern int wp5ctl_default_timeout_for_method(const char *method);

static void make_temp_path(char *buf, size_t size, const char *tmpl) {
    snprintf(buf, size, "%s", tmpl);
    int fd = mkstemp(buf);
    assert(fd >= 0);
    close(fd);
}

static char *read_file_all(const char *path, size_t *len_out) {
    FILE *fp = fopen(path, "rb");
    assert(fp != NULL);
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    assert(sz >= 0);
    fseek(fp, 0, SEEK_SET);
    char *buf = (char *)malloc((size_t)sz + 1);
    assert(buf != NULL);
    if (sz > 0) assert(fread(buf, 1, (size_t)sz, fp) == (size_t)sz);
    buf[sz] = '\0';
    fclose(fp);
    if (len_out) *len_out = (size_t)sz;
    return buf;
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
    bool ntp_synced;
    Wp5dAuthConfig auth;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool ready;
    int rc;
} ServerArg;

static bool srv_ntp_fn(void *ctx) {
    ServerArg *a = (ServerArg *)ctx;
    return a->ntp_synced;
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

static int run_ctl(int argc, char **argv, char **out_str, char **err_str) {
    size_t olen = 0, elen = 0;
    *out_str = NULL;
    *err_str = NULL;
    FILE *fout = open_memstream(out_str, &olen);
    FILE *ferr = open_memstream(err_str, &elen);
    assert(fout && ferr);
    int rc = wp5ctl_main_impl(argc, argv, fout, ferr);
    fclose(fout);
    fclose(ferr);
    return rc;
}

int main(void) {
    assert(setenv("TZ", "Europe/Amsterdam", 1) == 0);
    tzset();

    char sock_path[64], pid_path[64], lock_path[64], up_path[64], dl_path[64], log_path[64];
    make_temp_path(sock_path, sizeof(sock_path), "/tmp/wp5ctl_sock_XXXXXX");
    unlink(sock_path);
    make_temp_path(pid_path, sizeof(pid_path), "/tmp/wp5ctl_pid_XXXXXX");
    make_temp_path(lock_path, sizeof(lock_path), "/tmp/wp5ctl_lock_XXXXXX");
    make_temp_path(up_path, sizeof(up_path), "/tmp/wp5ctl_up_XXXXXX");
    make_temp_path(dl_path, sizeof(dl_path), "/tmp/wp5ctl_dl_XXXXXX");
    make_temp_path(log_path, sizeof(log_path), "/tmp/wp5ctl_log_XXXXXX");

    MockWp5 m;
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    m.download_chunk_size = 16;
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
    const char *log_data = "[2026-12-20] wp5ctl log test line 1\nLine 2 OK\n";
    assert(mock_wp5_add_file_in_dir(&m, DIRECTORY_LOG, "WittyPi5.log",
                                    (const uint8_t *)log_data, strlen(log_data), false));
    mock_wp5_install(&m);
    set_log_mode(LOG_NONE);

    AuthTestCtx ac = {.next_cred = {.pid = 1, .uid = 0, .gid = 0}};
    ServerArg arg = {
        .sock_path = sock_path,
        .pid_path = pid_path,
        .mock = &m,
        .ntp_synced = true,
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

    char *out = NULL, *err = NULL;

    /* 0. --help and --version and bad usage */
    char *a_help[] = {"wp5ctl", "--help"};
    assert(run_ctl(2, a_help, &out, &err) == 0);
    assert(strstr(out, "Usage: wp5ctl") != NULL);
    free(out); free(err);

    char *a_ver[] = {"wp5ctl", "--version"};
    assert(run_ctl(2, a_ver, &out, &err) == 0);
    assert(strstr(out, SOFTWARE_VERSION_STR) != NULL);
    free(out); free(err);

    char *a_bad[] = {"wp5ctl", "no_such_cmd"};
    assert(run_ctl(2, a_bad, &out, &err) == 2);
    free(out); free(err);

    /* 1. ping, status, status --fresh (human + --json) */
    char *a_ping[] = {"wp5ctl", "--socket", sock_path, "ping"};
    assert(run_ctl(4, a_ping, &out, &err) == 0);
    assert(strstr(out, "ntp_synced=true") != NULL);
    free(out); free(err);

    char *a_ping_j[] = {"wp5ctl", "--socket", sock_path, "--json", "ping"};
    assert(run_ctl(5, a_ping_j, &out, &err) == 0);
    assert(strstr(out, "\"ntp_synced\":true") != NULL);
    free(out); free(err);

    char *a_stat[] = {"wp5ctl", "--socket", sock_path, "status"};
    assert(run_ctl(4, a_stat, &out, &err) == 0);
    assert(strstr(out, "22.500 C") != NULL);
    free(out); free(err);

    mock_wp5_set_temperature_c(&m, 29.75f);
    m.ext_status_flags = WP5_EXT_FLAG_RPI_3V3 | WP5_EXT_FLAG_HW_WDT_REBOOT;
    m.ext_failover_count = 4;
    m.ext_watchdog_resets = 2;
    char *a_stat_f[] = {"wp5ctl", "--socket", sock_path, "--json", "status", "--fresh"};
    assert(run_ctl(6, a_stat_f, &out, &err) == 0);
    assert(strstr(out, "29.750") != NULL);
    assert(strstr(out, "\"failover_count\":4") != NULL);
    assert(strstr(out, "\"watchdog_resets\":2") != NULL);
    assert(strstr(out, "\"hw_watchdog_reboot\":true") != NULL);
    free(out); free(err);

    char *a_stat_fh[] = {"wp5ctl", "--socket", sock_path, "status", "--fresh"};
    assert(run_ctl(5, a_stat_fh, &out, &err) == 0);
    assert(strstr(out, "Telemetry: 3v3=on hw_wdt_reboot=yes vin_recoverable=no usb_msc=no failovers=4 wdt_resets=2") != NULL);
    free(out); free(err);

    /* Stock v1.8 omits Telemetry line in human output and emits ext_telemetry:null in JSON */
    mock_wp5_set_stock_v18(&m);
    assert(run_ctl(5, a_stat_fh, &out, &err) == 0);
    assert(strstr(out, "Telemetry:") == NULL);
    free(out); free(err);
    assert(run_ctl(6, a_stat_f, &out, &err) == 0);
    assert(strstr(out, "\"ext_telemetry\":null") != NULL);
    free(out); free(err);
    m.ext_magic = WP5_EXT_MAGIC;
    m.ext_caps = WP5_CAP_LOG_EXT | WP5_CAP_TRANSFER_EXT | WP5_CAP_TELEMETRY_EXT | WP5_CAP_OTA_EXT;
    m.ext_burst_max = WP5_UPLOAD_BURST_MAX;

    /* 2. rtc get/sync, alarm get/set (both forms)/clear */
    char *a_rtc_g[] = {"wp5ctl", "--socket", sock_path, "rtc", "get"};
    assert(run_ctl(5, a_rtc_g, &out, &err) == 0);
    assert(strstr(out, "2026-11-14") != NULL);
    free(out); free(err);

    char *a_rtc_s[] = {"wp5ctl", "--socket", sock_path, "rtc", "sync", "to-rtc"};
    assert(run_ctl(6, a_rtc_s, &out, &err) == 0);
    assert(strstr(out, "succeeded") != NULL);
    free(out); free(err);

    char *a_alm1[] = {"wp5ctl", "--socket", sock_path, "alarm", "set", "startup", "15", "08:30:00"};
    assert(run_ctl(8, a_alm1, &out, &err) == 0);
    free(out); free(err);

    char *a_alm2[] = {"wp5ctl", "--socket", sock_path, "alarm", "set", "shutdown", "16", "21", "45", "10"};
    assert(run_ctl(10, a_alm2, &out, &err) == 0);
    free(out); free(err);

    char *a_alm_g[] = {"wp5ctl", "--socket", sock_path, "alarm", "get"};
    assert(run_ctl(5, a_alm_g, &out, &err) == 0);
    assert(strstr(out, "startup: day 15 08:30:00") != NULL);
    assert(strstr(out, "shutdown: day 16 21:45:10") != NULL);
    free(out); free(err);

    char *a_alm_c[] = {"wp5ctl", "--socket", sock_path, "alarm", "clear", "both"};
    assert(run_ctl(6, a_alm_c, &out, &err) == 0);
    free(out); free(err);

    /* 3. config get/set (int + float + errors) */
    char *a_cfg_si[] = {"wp5ctl", "--socket", sock_path, "config", "set", "power_cut_delay", "9"};
    assert(run_ctl(7, a_cfg_si, &out, &err) == 0);
    free(out); free(err);

    char *a_cfg_sf[] = {"wp5ctl", "--socket", sock_path, "config", "set", "low_voltage_threshold", "11.5"};
    assert(run_ctl(7, a_cfg_sf, &out, &err) == 0);
    free(out); free(err);

    char *a_cfg_g1[] = {"wp5ctl", "--socket", sock_path, "config", "get", "power_cut_delay"};
    assert(run_ctl(6, a_cfg_g1, &out, &err) == 0);
    assert(strstr(out, "power_cut_delay=9") != NULL);
    free(out); free(err);

    char *a_cfg_ga[] = {"wp5ctl", "--socket", sock_path, "config", "get"};
    assert(run_ctl(5, a_cfg_ga, &out, &err) == 0);
    assert(strstr(out, "low_voltage_threshold=11.5") != NULL);
    free(out); free(err);

    char *a_cfg_badv[] = {"wp5ctl", "--socket", sock_path, "config", "set", "power_cut_delay", "notanumber"};
    assert(run_ctl(7, a_cfg_badv, &out, &err) == 2);
    free(out); free(err);

    char *a_cfg_unk[] = {"wp5ctl", "--socket", sock_path, "config", "set", "unknown_key_xyz", "5"};
    assert(run_ctl(7, a_cfg_unk, &out, &err) == 1);
    assert(strstr(err, "ENOENT") != NULL);
    free(out); free(err);

    /* 4. dst get / set preset / set custom / disable */
    char *a_dst_p[] = {"wp5ctl", "--socket", sock_path, "dst", "set", "preset", "cet"};
    assert(run_ctl(7, a_dst_p, &out, &err) == 0);
    free(out); free(err);

    char *a_dst_g[] = {"wp5ctl", "--socket", sock_path, "dst", "get"};
    assert(run_ctl(5, a_dst_g, &out, &err) == 0);
    assert(strstr(out, "DST: enabled") != NULL);
    free(out); free(err);

    char *a_dst_c[] = {"wp5ctl", "--socket", sock_path, "dst", "set", "custom",
                       "--offset", "60", "--begin", "3:0:0:02:00", "--end", "10:0:0:03:00"};
    assert(run_ctl(12, a_dst_c, &out, &err) == 0);
    free(out); free(err);

    char *a_dst_d[] = {"wp5ctl", "--socket", sock_path, "dst", "disable"};
    assert(run_ctl(5, a_dst_d, &out, &err) == 0);
    free(out); free(err);

    /* 5. schedule upload --activate / list / download (-o and stdout) / delete / purge */
    const char *sched_txt = "BEGIN 2026-12-01 00:00:00\nEND 2026-12-31 23:59:59\nON M5\nOFF M5\n";
    FILE *fp = fopen(up_path, "wb");
    assert(fp != NULL);
    assert(fwrite(sched_txt, 1, strlen(sched_txt), fp) == strlen(sched_txt));
    fclose(fp);

    char *a_sup[] = {"wp5ctl", "--socket", sock_path, "schedule", "upload", up_path,
                     "--name", "cli_test.wpi", "--activate"};
    assert(run_ctl(9, a_sup, &out, &err) == 0);
    assert(strstr(out, "and activated") != NULL);
    free(out); free(err);

    char *a_sl[] = {"wp5ctl", "--socket", sock_path, "schedule", "list"};
    assert(run_ctl(5, a_sl, &out, &err) == 0);
    assert(strstr(out, "cli_test.wpi") != NULL);
    free(out); free(err);

    char *a_sdl_f[] = {"wp5ctl", "--socket", sock_path, "schedule", "download", "cli_test.wpi", "-o", dl_path};
    assert(run_ctl(8, a_sdl_f, &out, &err) == 0);
    free(out); free(err);
    size_t dlen = 0;
    char *dl_buf = read_file_all(dl_path, &dlen);
    assert(dlen == strlen(sched_txt) && memcmp(dl_buf, sched_txt, dlen) == 0);
    free(dl_buf);

    char *a_sdl_s[] = {"wp5ctl", "--socket", sock_path, "schedule", "download", "cli_test.wpi"};
    assert(run_ctl(6, a_sdl_s, &out, &err) == 0);
    assert(strcmp(out, sched_txt) == 0);
    free(out); free(err);

    char *a_sp[] = {"wp5ctl", "--socket", sock_path, "schedule", "purge"};
    assert(run_ctl(5, a_sp, &out, &err) == 0);
    free(out); free(err);

    char *a_sdel[] = {"wp5ctl", "--socket", sock_path, "schedule", "delete", "cli_test.wpi"};
    assert(run_ctl(6, a_sdel, &out, &err) == 0);
    free(out); free(err);

    /* 6. log download (-o and stdout) */
    char *a_log_f[] = {"wp5ctl", "--socket", sock_path, "log", "download", "-o", log_path};
    assert(run_ctl(7, a_log_f, &out, &err) == 0);
    free(out); free(err);
    char *log_buf = read_file_all(log_path, &dlen);
    assert(dlen == strlen(log_data) && memcmp(log_buf, log_data, dlen) == 0);
    free(log_buf);

    char *a_log_s[] = {"wp5ctl", "--socket", sock_path, "log", "download"};
    assert(run_ctl(5, a_log_s, &out, &err) == 0);
    assert(strcmp(out, log_data) == 0);
    free(out); free(err);

    /* Verify log.download and log.tail default to 180 s while schedule.download stays 20 s */
    assert(wp5ctl_default_timeout_for_method("log.download") == WP5RPC_LOG_DOWNLOAD_TIMEOUT_MS);
    assert(wp5ctl_default_timeout_for_method("log.tail") == WP5RPC_LOG_DOWNLOAD_TIMEOUT_MS);
    assert(WP5RPC_LOG_DOWNLOAD_TIMEOUT_MS == 180000);
    assert(wp5ctl_default_timeout_for_method("log.live") == 20000);
    assert(wp5ctl_default_timeout_for_method("log.truncate") == 20000);
    assert(wp5ctl_default_timeout_for_method("schedule.download") == 20000);

    char *a_log_tmo[] = {"wp5ctl", "--socket", sock_path, "--timeout", "60000", "log", "download"};
    assert(run_ctl(7, a_log_tmo, &out, &err) == 0);
    assert(strcmp(out, log_data) == 0);
    free(out); free(err);

    /* log live / tail / truncate */
    memcpy(m.ram_log, "LIVE-RAM-DATA\n", 14);
    m.ram_log_len = 14;
    char *a_live[] = {"wp5ctl", "--socket", sock_path, "log", "live"};
    assert(run_ctl(5, a_live, &out, &err) == 0);
    assert(strcmp(out, "LIVE-RAM-DATA\n") == 0);
    free(out); free(err);

    char *a_tail[] = {"wp5ctl", "--socket", sock_path, "log", "tail", "--kb", "1"};
    assert(run_ctl(7, a_tail, &out, &err) == 0);
    assert(strcmp(out, log_data) == 0);
    free(out); free(err);

    char *a_tail_bad0[] = {"wp5ctl", "--socket", sock_path, "log", "tail", "--kb", "0"};
    assert(run_ctl(7, a_tail_bad0, &out, &err) == 2);
    free(out); free(err);

    char *a_tail_bad256[] = {"wp5ctl", "--socket", sock_path, "log", "tail", "--kb", "256"};
    assert(run_ctl(7, a_tail_bad256, &out, &err) == 2);
    free(out); free(err);

    /* Unprivileged peer cannot truncate log */
    ac.next_cred = (Wp5PeerCred){.pid = 42, .uid = 1000, .gid = 1000};
    char *a_trunc[] = {"wp5ctl", "--socket", sock_path, "log", "truncate"};
    assert(run_ctl(5, a_trunc, &out, &err) == 1);
    assert(strstr(err, "EACCES") != NULL);
    free(out); free(err);

    ac.next_cred = (Wp5PeerCred){.pid = 42, .uid = 0, .gid = 0};
    assert(run_ctl(5, a_trunc, &out, &err) == 0);
    free(out); free(err);

    /* 7. admin sync_conf + invalid admin op */
    char *a_adm[] = {"wp5ctl", "--socket", sock_path, "admin", "sync_conf"};
    assert(run_ctl(5, a_adm, &out, &err) == 0);
    free(out); free(err);

    char *a_adm_bad[] = {"wp5ctl", "--socket", sock_path, "admin", "rm_rf_root"};
    assert(run_ctl(5, a_adm_bad, &out, &err) == 2);
    free(out); free(err);

    /* 8. Unprivileged peer: read succeeds, write returns exit 1 with EACCES */
    ac.next_cred = (Wp5PeerCred){.pid = 42, .uid = 1000, .gid = 1000};
    assert(run_ctl(4, a_stat, &out, &err) == 0);
    free(out); free(err);

    assert(run_ctl(7, a_cfg_si, &out, &err) == 1);
    assert(strstr(err, "EACCES") != NULL);
    free(out); free(err);

    /* 9. wp5ctl firmware {status|update|commit|abort} */
    ac.next_cred = (Wp5PeerCred){.pid = 42, .uid = 0, .gid = 0};
    char *a_fw_st[] = {"wp5ctl", "--socket", sock_path, "firmware", "status"};
    assert(run_ctl(5, a_fw_st, &out, &err) == 0);
    assert(strstr(out, "Partitioned:      yes") != NULL);
    assert(strstr(out, "Active slot:      A (0)") != NULL);
    assert(strstr(out, "Target slot:      B (1)") != NULL);
    free(out); free(err);

    char *a_fw_stj[] = {"wp5ctl", "--socket", sock_path, "--json", "firmware", "status"};
    assert(run_ctl(6, a_fw_stj, &out, &err) == 0);
    assert(strstr(out, "\"partitioned\":true") != NULL);
    assert(strstr(out, "\"active_slot\":0") != NULL);
    free(out); free(err);

    /* Create temporary synthetic firmware image files */
    char bin_path[64], uf2_path[64], fac_path[64], nontbyb_path[64], mini_path[64];
    make_temp_path(bin_path, sizeof(bin_path), "/tmp/wp5ctl_fw_XXXXXX");
    make_temp_path(uf2_path, sizeof(uf2_path), "/tmp/wp5ctl_uf2_XXXXXX");
    make_temp_path(fac_path, sizeof(fac_path), "/tmp/wp5ctl_fac_XXXXXX");
    make_temp_path(nontbyb_path, sizeof(nontbyb_path), "/tmp/wp5ctl_nt_XXXXXX");
    make_temp_path(mini_path, sizeof(mini_path), "/tmp/wp5ctl_mi_XXXXXX");

    uint8_t fw[WP5_OTA_PAGE_SIZE + 512u];
    for (size_t i = 0; i < sizeof(fw); ++i) fw[i] = (uint8_t)((i * 23u + 11u) & 0xFFu);
    fw[0] = 0x00; fw[1] = 0x20; fw[2] = 0x08; fw[3] = 0x20;
    fw[4] = 0x5D; fw[5] = 0x01; fw[6] = 0x00; fw[7] = 0x10;
    uint32_t imd_tbyb[5] = {
        WP5_PICOBIN_BLOCK_MARKER_START,
        (0x9021u << 16) | (1u << 8) | WP5_PICOBIN_ITEM_1BS_IMAGE_TYPE,
        (1u << 8) | WP5_PICOBIN_ITEM_2BS_LAST, 0x0002B514u, WP5_PICOBIN_BLOCK_MARKER_END,
    };
    memcpy(fw + 0x138u, imd_tbyb, sizeof(imd_tbyb));
    memcpy(fw + 0x180u, "Witty Pi 5 HAT+", 16u);
    fp = fopen(bin_path, "wb"); assert(fp); assert(fwrite(fw, 1, sizeof(fw), fp) == sizeof(fw)); fclose(fp);

    /* Reject non-TBYB without --allow-non-tbyb */
    uint32_t imd_notbyb = (0x1021u << 16) | (1u << 8) | WP5_PICOBIN_ITEM_1BS_IMAGE_TYPE;
    memcpy(fw + 0x13Cu, &imd_notbyb, 4u);
    fp = fopen(nontbyb_path, "wb"); assert(fp); assert(fwrite(fw, 1, sizeof(fw), fp) == sizeof(fw)); fclose(fp);
    char *a_fw_nt[] = {"wp5ctl", "--socket", sock_path, "firmware", "update", nontbyb_path};
    assert(run_ctl(6, a_fw_nt, &out, &err) == 1);
    assert(strstr(err, "TBYB") != NULL);
    free(out); free(err);

    /* Reject Mini image on HAT+ */
    memcpy(fw + 0x138u, imd_tbyb, sizeof(imd_tbyb));
    memcpy(fw + 0x180u, "Witty Pi 5 Mini", 16u);
    fp = fopen(mini_path, "wb"); assert(fp); assert(fwrite(fw, 1, sizeof(fw), fp) == sizeof(fw)); fclose(fp);
    char *a_fw_mi[] = {"wp5ctl", "--socket", sock_path, "firmware", "update", mini_path};
    assert(run_ctl(6, a_fw_mi, &out, &err) == 1);
    assert(strstr(err, "Mini") != NULL);
    free(out); free(err);

    /* Build rp2350-arm-s UF2 (with E10 dummy block) and absolute factory UF2 */
    memcpy(fw + 0x180u, "Witty Pi 5 HAT+", 16u);
    size_t nblk = (sizeof(fw) + 255u) / 256u;
    uint8_t *uf2 = (uint8_t *)calloc(nblk + 1u, 512u); assert(uf2);
    uint8_t *fac = (uint8_t *)calloc(nblk, 512u); assert(fac);
    for (int is_fac = 0; is_fac < 2; ++is_fac) {
        uint8_t *dst = is_fac ? fac : uf2;
        size_t pos = 0;
        if (!is_fac) {
            uint32_t h[8] = {WP5_UF2_MAGIC_START0, WP5_UF2_MAGIC_START1, 0xA000u, WP5_UF2_E10_ERRATA_ADDR, 256u, 0u, 2u, WP5_UF2_FAMILY_ABSOLUTE};
            memcpy(dst, h, sizeof(h));
            uint32_t mend = WP5_UF2_MAGIC_END; memcpy(dst + 508u, &mend, 4u);
            pos += 512u;
        }
        for (size_t i = 0; i < nblk; ++i) {
            size_t off = i * 256u;
            size_t take = (sizeof(fw) - off < 256u) ? (sizeof(fw) - off) : 256u;
            uint32_t h[8] = {WP5_UF2_MAGIC_START0, WP5_UF2_MAGIC_START1, WP5_UF2_FLAG_FAMILY_ID_PRESENT,
                             WP5_XIP_BOOT_BASE + (uint32_t)off, (uint32_t)take, (uint32_t)i, (uint32_t)nblk,
                             is_fac ? WP5_UF2_FAMILY_ABSOLUTE : WP5_UF2_FAMILY_RP2350_ARM_S};
            memcpy(dst + pos, h, sizeof(h));
            memcpy(dst + pos + 32u, fw + off, take);
            uint32_t mend = WP5_UF2_MAGIC_END; memcpy(dst + pos + 508u, &mend, 4u);
            pos += 512u;
        }
    }
    fp = fopen(uf2_path, "wb"); assert(fp); assert(fwrite(uf2, 512u, nblk + 1u, fp) == nblk + 1u); fclose(fp);
    fp = fopen(fac_path, "wb"); assert(fp); assert(fwrite(fac, 512u, nblk, fp) == nblk); fclose(fp);
    free(uf2); free(fac);

    /* Reject factory UF2 (absolute) */
    char *a_fw_fac[] = {"wp5ctl", "--socket", sock_path, "firmware", "update", fac_path};
    assert(run_ctl(6, a_fw_fac, &out, &err) == 1);
    assert(strstr(err, "BOOTSEL") != NULL);
    free(out); free(err);

    /* --stage-only + abort */
    char *a_fw_stg[] = {"wp5ctl", "--socket", sock_path, "--json", "firmware", "update", bin_path, "--stage-only"};
    assert(run_ctl(8, a_fw_stg, &out, &err) == 0);
    assert(strstr(out, "\"staged\":true") != NULL && strstr(out, "\"verified\":true") != NULL);
    free(out); free(err);

    char *a_fw_ab[] = {"wp5ctl", "--socket", sock_path, "firmware", "abort"};
    assert(run_ctl(5, a_fw_ab, &out, &err) == 0);
    free(out); free(err);

    /* Full update .bin: Slot A (0) -> Slot B (1) + auto-commit */
    char *a_fw_up[] = {"wp5ctl", "--socket", sock_path, "--json", "firmware", "update", bin_path};
    assert(run_ctl(7, a_fw_up, &out, &err) == 0);
    assert(strstr(out, "\"from_slot\":0") != NULL && strstr(out, "\"to_slot\":1") != NULL && strstr(out, "\"committed\":true") != NULL);
    free(out); free(err);

    /* --no-commit update .uf2: Slot B (1) -> Slot A (0), then manual commit */
    char *a_fw_nc[] = {"wp5ctl", "--socket", sock_path, "--json", "firmware", "update", uf2_path, "--no-commit"};
    assert(run_ctl(8, a_fw_nc, &out, &err) == 0);
    assert(strstr(out, "\"from_slot\":1") != NULL && strstr(out, "\"to_slot\":0") != NULL && strstr(out, "\"tbyb_pending\":true") != NULL);
    free(out); free(err);

    /* Unprivileged peer denied on commit and abort */
    ac.next_cred = (Wp5PeerCred){.pid = 42, .uid = 1000, .gid = 1000};
    char *a_fw_cm[] = {"wp5ctl", "--socket", sock_path, "firmware", "commit"};
    assert(run_ctl(5, a_fw_cm, &out, &err) == 1);
    assert(strstr(err, "EACCES") != NULL);
    free(out); free(err);
    assert(run_ctl(5, a_fw_ab, &out, &err) == 1);
    assert(strstr(err, "EACCES") != NULL);
    free(out); free(err);

    ac.next_cred = (Wp5PeerCred){.pid = 42, .uid = 0, .gid = 0};
    assert(run_ctl(5, a_fw_cm, &out, &err) == 0);
    assert(strstr(out, "TBYB pending: no") != NULL);
    free(out); free(err);

    unlink(bin_path);
    unlink(uf2_path);
    unlink(fac_path);
    unlink(nontbyb_path);
    unlink(mini_path);

    /* Missing socket fails cleanly with exit 1 */
    char *a_nosock[] = {"wp5ctl", "--socket", "/tmp/does_not_exist_wp5ctl.sock", "ping"};
    assert(run_ctl(4, a_nosock, &out, &err) == 1);
    free(out); free(err);

    wp5d_request_stop();
    assert(pthread_join(th, NULL) == 0);
    assert(arg.rc == 0);
    pthread_mutex_destroy(&arg.mu);
    pthread_cond_destroy(&arg.cv);

    mock_wp5_uninstall();
    unlink(sock_path);
    unlink(pid_path);
    unlink(lock_path);
    unlink(up_path);
    unlink(dl_path);
    unlink(log_path);

    puts("All wp5ctl CLI tests passed");
    return 0;
}
