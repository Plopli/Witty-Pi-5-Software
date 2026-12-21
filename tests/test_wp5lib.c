#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "tests/mock_wp5.h"
#include "wp5dst.h"
#include "wp5lib.h"

static void set_zone(const char *name) {
    assert(setenv("TZ", name, 1) == 0);
    tzset();
}

static bool approx_eq(float a, float b, float eps) {
    float diff = a - b;
    if (diff < 0.0f) diff = -diff;
    return diff <= eps;
}

static void make_temp_lock_path(char *buf, size_t size) {
    snprintf(buf, size, "/tmp/wp5_lock_test_XXXXXX");
    int fd = mkstemp(buf);
    assert(fd >= 0);
    close(fd);
}

static void setup_mock(MockWp5 *m, const char *lock_path) {
    mock_wp5_init(m);
    m->lock_file_path = lock_path;
    mock_wp5_install(m);
    set_log_mode(LOG_NONE);
}

/* --------------------------------------------------------------------------
 * Group 1: Pure helpers
 * -------------------------------------------------------------------------- */

static uint8_t ref_crc8(const uint8_t *data, size_t len) {
    uint8_t crc = 0x00;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

static void test_pure_helpers(void) {
    /* CRC-8: empty, single/multi-byte vectors, single-bit errors, 4000-byte payload */
    assert(calculate_crc8((const uint8_t *)"", 0) == 0x00);

    const uint8_t vec1[] = {0x00};
    assert(calculate_crc8(vec1, sizeof(vec1)) == 0x00);

    const uint8_t vec2[] = {0x01};
    assert(calculate_crc8(vec2, sizeof(vec2)) == 0x31);

    const uint8_t pkt[] = "<schedule.wpi|ON M5|";
    uint8_t pkt_crc = calculate_crc8(pkt, sizeof(pkt) - 1);
    assert(pkt_crc == ref_crc8(pkt, sizeof(pkt) - 1));

    for (size_t i = 0; i < sizeof(pkt) - 1; ++i) {
        uint8_t flipped[sizeof(pkt)];
        memcpy(flipped, pkt, sizeof(pkt));
        flipped[i] ^= 0x01;
        assert(calculate_crc8(flipped, sizeof(pkt) - 1) != pkt_crc);
    }

    uint8_t big[4000];
    for (size_t i = 0; i < sizeof(big); ++i) {
        big[i] = (uint8_t)('A' + (i % 26));
    }
    uint8_t big_crc = calculate_crc8(big, sizeof(big));
    assert(big_crc == ref_crc8(big, sizeof(big)));
    big[2000] ^= 0x08;
    assert(calculate_crc8(big, sizeof(big)) != big_crc);

    /* BCD round-trip 0..99 */
    for (uint8_t d = 0; d < 100; ++d) {
        uint8_t b = dec_to_bcd(d);
        assert((b & 0x0F) <= 9);
        assert(((b >> 4) & 0x0F) <= 9);
        assert(bcd_to_dec(b) == d);
    }

    /* is_time_valid() */
    assert(!is_time_valid(NULL));

    DateTime valid = {.year = 2026, .month = 6, .day = 15, .hour = 12, .min = 30, .sec = 45, .wday = 1};
    assert(is_time_valid(&valid));

    DateTime bad;
    bad = valid; bad.year = 2024; assert(!is_time_valid(&bad));
    bad = valid; bad.year = 2000; assert(!is_time_valid(&bad));
    bad = valid; bad.month = 0;   assert(!is_time_valid(&bad));
    bad = valid; bad.month = 13;  assert(!is_time_valid(&bad));
    bad = valid; bad.day = 0;     assert(!is_time_valid(&bad));
    bad = valid; bad.day = 32;    assert(!is_time_valid(&bad));
    bad = valid; bad.hour = 24;   assert(!is_time_valid(&bad));
    bad = valid; bad.min = 60;    assert(!is_time_valid(&bad));
    bad = valid; bad.sec = 60;    assert(!is_time_valid(&bad));

    DateTime bad_cal = {.year = 2026, .month = 2, .day = 30, .hour = 12, .min = 0, .sec = 0};
    assert(!is_time_valid(&bad_cal));

    bad_cal = (DateTime){.year = 2026, .month = 4, .day = 31, .hour = 12, .min = 0, .sec = 0};
    assert(!is_time_valid(&bad_cal));

    bad_cal = (DateTime){.year = 2026, .month = 2, .day = 29, .hour = 12, .min = 0, .sec = 0};
    assert(!is_time_valid(&bad_cal));

    DateTime leap_ok = {.year = 2028, .month = 2, .day = 29, .hour = 12, .min = 0, .sec = 0};
    assert(is_time_valid(&leap_ok));

    bad_cal = (DateTime){.year = 2100, .month = 1, .day = 1, .hour = 0, .min = 0, .sec = 0};
    assert(!is_time_valid(&bad_cal));
}

/* --------------------------------------------------------------------------
 * Group 2: I2C transport & fault injection
 * -------------------------------------------------------------------------- */

static void test_i2c_transport(const char *lock_path) {
    MockWp5 m;
    setup_mock(&m, lock_path);

    /* i2c_get(): recovers from 1 glitchy read via 2-identical-read validation */
    m.regs[I2C_CONF_POWER_CUT_DELAY] = 25;
    m.glitch_read_reg = I2C_CONF_POWER_CUT_DELAY;
    m.glitch_read_count = 1;
    m.glitch_read_value = 99;
    assert(i2c_get(-1, I2C_CONF_POWER_CUT_DELAY) == 25);
    assert(m.reg_reads[I2C_CONF_POWER_CUT_DELAY] == 3);

    /* i2c_get(): survives simulated 20 ms RP2350 flash-write NACK window */
    m.now_monotonic_us = 1000000ULL;
    m.nack_until_us = m.now_monotonic_us + 20000ULL;
    m.nack_window_errno = EREMOTEIO;
    m.reg_reads[I2C_CONF_POWER_CUT_DELAY] = 0;
    assert(i2c_get(-1, I2C_CONF_POWER_CUT_DELAY) == 25);
    assert(m.now_monotonic_us >= 1020000ULL);
    assert(m.reg_reads[I2C_CONF_POWER_CUT_DELAY] >= 3);

    /* i2c_get(): fails cleanly after 3000 ms virtual timeout */
    m.now_monotonic_us = 2000000ULL;
    m.nack_until_us = m.now_monotonic_us + 5000000ULL;
    assert(i2c_get(-1, I2C_CONF_POWER_CUT_DELAY) == -1);
    assert(m.now_monotonic_us - 2000000ULL >= 3000000ULL);

    /* i2c_set(): normal write + readback verification */
    m.nack_until_us = 0;
    m.reg_writes[I2C_CONF_BLINK_LED] = 0;
    assert(i2c_set(-1, I2C_CONF_BLINK_LED, 150));
    assert(m.regs[I2C_CONF_BLINK_LED] == 150);
    assert(m.reg_writes[I2C_CONF_BLINK_LED] == 1);

    /* i2c_set(): replays write after 2 consecutive mismatched readbacks */
    m.glitch_read_reg = I2C_CONF_BLINK_LED;
    m.glitch_read_count = 2;
    m.glitch_read_value = 0xAA;
    m.reg_writes[I2C_CONF_BLINK_LED] = 0;
    assert(i2c_set(-1, I2C_CONF_BLINK_LED, 77));
    assert(m.regs[I2C_CONF_BLINK_LED] == 77);
    assert(m.reg_writes[I2C_CONF_BLINK_LED] == 2);

    /* i2c_set(): transient readback NACK retries readback without replaying write */
    m.read_nack_count = 2;
    m.read_nack_errno = ENXIO;
    m.reg_writes[I2C_CONF_BLINK_LED] = 0;
    assert(i2c_set(-1, I2C_CONF_BLINK_LED, 88));
    assert(m.regs[I2C_CONF_BLINK_LED] == 88);
    assert(m.reg_writes[I2C_CONF_BLINK_LED] == 1);

    /* i2c_set(): timeout failure */
    m.now_monotonic_us = 3000000ULL;
    m.nack_until_us = m.now_monotonic_us + 5000000ULL;
    assert(!i2c_set(-1, I2C_CONF_BLINK_LED, 99));
    assert(m.now_monotonic_us - 3000000ULL >= 3000000ULL);

    /* i2c_get_once(): single attempt, zero retries, preserves errno */
    m.nack_until_us = 0;
    m.read_nack_count = 1;
    m.read_nack_errno = ENXIO;
    m.reg_reads[I2C_ADMIN_DOWNLOAD] = 0;
    errno = 0;
    assert(i2c_get_once(0x4000, I2C_ADMIN_DOWNLOAD) == -1);
    assert(errno == ENXIO);
    assert(m.reg_reads[I2C_ADMIN_DOWNLOAD] == 1);

    m.read_nack_count = 1;
    m.read_nack_errno = EREMOTEIO;
    m.reg_reads[I2C_ADMIN_DOWNLOAD] = 0;
    errno = 0;
    assert(i2c_get_once(0x4000, I2C_ADMIN_DOWNLOAD) == -1);
    assert(errno == EREMOTEIO);
    assert(m.reg_reads[I2C_ADMIN_DOWNLOAD] == 1);

    /* i2c_set_impl(..., false): retries transient 20 ms NACK window without
     * readback validation, and fails cleanly after 3000 ms virtual timeout. */
    m.now_monotonic_us = 4000000ULL;
    m.nack_until_us = m.now_monotonic_us + 20000ULL;
    m.nack_window_errno = EREMOTEIO;
    m.reg_reads[I2C_ADMIN_UPLOAD] = 0;
    m.reg_writes[I2C_ADMIN_UPLOAD] = 0;
    m.upload_len = 0;
    assert(i2c_set_impl(-1, I2C_ADMIN_UPLOAD, 'A', false));
    assert(m.now_monotonic_us >= 4020000ULL);
    assert(m.reg_writes[I2C_ADMIN_UPLOAD] >= 2);
    assert(m.reg_reads[I2C_ADMIN_UPLOAD] == 0);
    assert(m.upload_len == 1 && m.upload_buf[0] == 'A');

    m.now_monotonic_us = 5000000ULL;
    m.nack_until_us = m.now_monotonic_us + 5000000ULL;
    m.reg_reads[I2C_ADMIN_UPLOAD] = 0;
    assert(!i2c_set_impl(-1, I2C_ADMIN_UPLOAD, 'B', false));
    assert(m.now_monotonic_us - 5000000ULL >= 3000000ULL);
    assert(m.reg_reads[I2C_ADMIN_UPLOAD] == 0);

    mock_wp5_uninstall();
}

/* --------------------------------------------------------------------------
 * Group 3: Advisory locking (recursion, cross-process exclusion, EINTR retry)
 * -------------------------------------------------------------------------- */

static volatile sig_atomic_t g_got_sigalrm = 0;

static void on_sigalrm(int sig) {
    (void)sig;
    g_got_sigalrm = 1;
}

static bool probe_lock_busy_from_child(const char *lock_path) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int fd = open(lock_path, O_RDWR);
        if (fd < 0) _exit(2);
        int rc = flock(fd, LOCK_EX | LOCK_NB);
        int busy = (rc < 0 && errno == EWOULDBLOCK) ? 1 : 0;
        if (rc == 0) flock(fd, LOCK_UN);
        close(fd);
        _exit(busy);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status));
    int code = WEXITSTATUS(status);
    assert(code == 0 || code == 1);
    return code == 1;
}

static void test_locking(const char *lock_path) {
    MockWp5 m;
    setup_mock(&m, lock_path);

    /* Thread-local recursive nesting & invalid-fd safety */
    int fd1 = lock_file();
    assert(fd1 >= 0);
    int fd2 = lock_file();
    assert(fd2 == fd1);

    /* Negative and mismatched descriptors are ignored */
    unlock_file(-1);
    unlock_file(fd1 + 100);
    assert(probe_lock_busy_from_child(lock_path));

    /* Inner release keeps lock held */
    unlock_file(fd2);
    assert(probe_lock_busy_from_child(lock_path));

    /* Outer release frees lock */
    unlock_file(fd1);
    assert(!probe_lock_busy_from_child(lock_path));

    /* Cross-process mutual exclusion via fork() + pipe handshake.
     * Fork BEFORE acquiring the lock so parent and child have independent
     * _Thread_local recursion counters and separate open file descriptions. */
    int pfd[2];
    int gofd[2];
    assert(pipe(pfd) == 0);
    assert(pipe(gofd) == 0);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(pfd[0]);
        close(gofd[1]);
        char go = 0;
        if (read(gofd[0], &go, 1) != 1) _exit(2);
        close(gofd[0]);
        char ready = 'R';
        if (write(pfd[1], &ready, 1) != 1) _exit(3);
        /* Must block until parent releases the lock */
        int cfd = lock_file();
        if (cfd < 0) _exit(4);
        char acquired = 'A';
        if (write(pfd[1], &acquired, 1) != 1) _exit(5);
        unlock_file(cfd);
        close(pfd[1]);
        _exit(0);
    }

    close(pfd[1]);
    close(gofd[0]);
    fd1 = lock_file();
    assert(fd1 >= 0);
    char go = 'G';
    assert(write(gofd[1], &go, 1) == 1);
    close(gofd[1]);

    char ch = 0;
    assert(read(pfd[0], &ch, 1) == 1 && ch == 'R');
    usleep(30000);
    /* Child must still be blocked while parent holds lock */
    assert(probe_lock_busy_from_child(lock_path));
    unlock_file(fd1);
    assert(read(pfd[0], &ch, 1) == 1 && ch == 'A');
    close(pfd[0]);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* EINTR retry loop: SIGALRM without SA_RESTART interrupts blocked flock() */
    int spfd[2];
    int sgofd[2];
    assert(pipe(spfd) == 0);
    assert(pipe(sgofd) == 0);

    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(spfd[0]);
        close(sgofd[1]);
        g_got_sigalrm = 0;
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_sigalrm;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0; /* No SA_RESTART -> flock() returns EINTR */
        if (sigaction(SIGALRM, &sa, NULL) != 0) _exit(2);

        char sgo = 0;
        if (read(sgofd[0], &sgo, 1) != 1) _exit(3);
        close(sgofd[0]);

        struct itimerval it;
        memset(&it, 0, sizeof(it));
        it.it_value.tv_usec = 20000;
        if (setitimer(ITIMER_REAL, &it, NULL) != 0) _exit(4);

        char r = 'R';
        if (write(spfd[1], &r, 1) != 1) _exit(5);

        int cfd = lock_file();
        if (cfd < 0) _exit(6);
        unlock_file(cfd);
        close(spfd[1]);
        _exit(g_got_sigalrm ? 0 : 7);
    }

    close(spfd[1]);
    close(sgofd[0]);
    fd1 = lock_file();
    assert(fd1 >= 0);
    assert(write(sgofd[1], &go, 1) == 1);
    close(sgofd[1]);
    assert(read(spfd[0], &ch, 1) == 1 && ch == 'R');
    close(spfd[0]);
    usleep(60000);
    unlock_file(fd1);
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    mock_wp5_uninstall();
}

/* --------------------------------------------------------------------------
 * Group 4: Telemetry
 * -------------------------------------------------------------------------- */

static void test_telemetry(const char *lock_path) {
    MockWp5 m;
    setup_mock(&m, lock_path);

    /* TMP112 temperatures */
    static const float temps[] = {25.0f, 0.0f, -0.0625f, -10.25f, -30.0f};
    for (size_t i = 0; i < sizeof(temps) / sizeof(temps[0]); ++i) {
        mock_wp5_set_temperature_c(&m, temps[i]);
        assert(approx_eq(get_temperature(), temps[i], 0.0001f));
    }

    /* ADC channels & msb bit-7 masking */
    mock_wp5_set_adc(&m, I2C_VUSB_MV_MSB, 5050);
    mock_wp5_set_adc(&m, I2C_VIN_MV_MSB, 12345);
    mock_wp5_set_adc(&m, I2C_VOUT_MV_MSB, 5120);
    mock_wp5_set_adc(&m, I2C_IOUT_MA_MSB, 1450);
    assert(approx_eq(get_vusb(), 5.050f, 0.0001f));
    assert(approx_eq(get_vin(), 12.345f, 0.0001f));
    assert(approx_eq(get_vout(), 5.120f, 0.0001f));
    assert(approx_eq(get_iout(), 1.450f, 0.0001f));

    m.regs[I2C_VUSB_MV_MSB] |= 0x80;
    assert(approx_eq(get_vusb(), 5.050f, 0.0001f));

    /* Model, power mode, action reasons */
    mock_wp5_set_model(&m, FW_ID_WITTYPI_5);
    assert(get_wittypi_model() == MODEL_WITTYPI_5);
    mock_wp5_set_model(&m, FW_ID_WITTYPI_5_MINI);
    assert(get_wittypi_model() == MODEL_WITTYPI_5_MINI);
    mock_wp5_set_model(&m, FW_ID_WITTYPI_5_L3V7);
    assert(get_wittypi_model() == MODEL_WITTYPI_5_L3V7);
    mock_wp5_set_model(&m, 0x99);
    assert(get_wittypi_model() == MODEL_UNKNOWN);

    m.regs[I2C_POWER_MODE] = POWER_VIA_VIN;
    assert(get_power_mode() == POWER_VIA_VIN);

    m.regs[I2C_ACTION_REASON] = (ACTION_REASON_ALARM1 << 4) | ACTION_REASON_VIN_DROP;
    assert(get_startup_reason() == ACTION_REASON_ALARM1);
    assert(get_shutdown_reason() == ACTION_REASON_VIN_DROP);

    mock_wp5_uninstall();
}

/* --------------------------------------------------------------------------
 * Group 5: RTC & DST sync
 * -------------------------------------------------------------------------- */

static void test_rtc_and_dst_sync(const char *lock_path) {
    MockWp5 m;
    setup_mock(&m, lock_path);
    set_zone("Europe/Amsterdam");

    /* Sun..Sat round-trip for all calendar fields including one-hot WEEKDAY */
    for (int d = 0; d < 7; ++d) {
        struct tm t = {.tm_year = 2026 - 1900, .tm_mon = 10, .tm_mday = 1 + d,
                       .tm_hour = 10, .tm_min = 20, .tm_sec = 30, .tm_isdst = 0};
        time_t epoch = mktime(&t);
        assert(epoch != (time_t)-1);
        struct tm local;
        localtime_r(&epoch, &local);
        m.wall_time_sec = epoch;
        m.regs[I2C_CONF_DST_OFFSET] = 0;
        assert(system_to_rtc());

        DateTime dt;
        assert(get_rtc_time(&dt));
        assert(dt.year == 2026 && dt.month == 11 && dt.day == 1 + d);
        assert(dt.hour == 10 && dt.min == 20 && dt.sec == 30);
        assert(m.regs[I2C_VREG_RX8025_WEEKDAY] == (uint8_t)BIT_VALUE(local.tm_wday));
        assert(dt.wday == local.tm_wday);
    }

    /* Invalid/zero RX8025 WEEKDAY masks decode safely to 0 */
    DateTime dt_mask;
    m.regs[I2C_VREG_RX8025_WEEKDAY] = 0x00;
    assert(get_rtc_time(&dt_mask) && dt_mask.wday == 0);
    m.regs[I2C_VREG_RX8025_WEEKDAY] = 0x80;
    assert(get_rtc_time(&dt_mask) && dt_mask.wday == 0);

    /* Second rollover mid-read (23:59:59 -> 00:00:00) triggers retry and returns coherent time */
    struct tm pre_roll = {.tm_year = 2026 - 1900, .tm_mon = 5, .tm_mday = 15,
                          .tm_hour = 23, .tm_min = 59, .tm_sec = 59, .tm_wday = 1};
    mock_wp5_set_rtc_from_tm(&m, &pre_roll);
    m.rollover_rtc_on_min_read = true;
    DateTime dt_roll;
    assert(get_rtc_time(&dt_roll));
    assert(dt_roll.year == 2026 && dt_roll.month == 6 && dt_roll.day == 16);
    assert(dt_roll.hour == 0 && dt_roll.min == 0 && dt_roll.sec == 0);
    assert(dt_roll.wday == 2);

    /* system_to_rtc(): rejects year < 2025 */
    struct tm y2024 = {.tm_year = 2024 - 1900, .tm_mon = 5, .tm_mday = 1, .tm_hour = 12, .tm_isdst = -1};
    m.wall_time_sec = mktime(&y2024);
    assert(!system_to_rtc());

    /* system_to_rtc(): fw 1.8 DST_APPLIED flip (suspend -> flip -> write -> restore) */
    Wp5DstRule eu;
    wp5_dst_central_europe_rule(&eu);
    uint8_t eu_regs[9];
    assert(wp5_dst_encode(&eu, eu_regs));
    for (int i = 0; i < 9; ++i) {
        m.regs[I2C_CONF_DST_OFFSET + i] = eu_regs[i];
    }
    m.regs[I2C_CONF_DST_APPLIED] = 0;

    struct tm summer = {.tm_year = 2026 - 1900, .tm_mon = 6, .tm_mday = 15,
                        .tm_hour = 14, .tm_min = 30, .tm_sec = 0, .tm_isdst = 1};
    m.wall_time_sec = mktime(&summer);
    assert(system_to_rtc());
    assert(m.regs[I2C_CONF_DST_OFFSET] == eu_regs[0]);
    assert(m.regs[I2C_CONF_DST_APPLIED] == 1);

    /* system_to_rtc(): mid-write failure leaves DST_OFFSET (0x2C) disabled for safety */
    m.regs[I2C_CONF_DST_APPLIED] = 0;
    m.fail_write_reg = I2C_VREG_RX8025_HOUR;
    m.fail_write_after_n = 0;
    m.fail_write_seen = 0;
    assert(!system_to_rtc());
    assert(m.regs[I2C_CONF_DST_OFFSET] == 0);
    m.fail_write_reg = -1;

    /* rtc_to_system(): happy path + autumn fallback disambiguation */
    for (int i = 0; i < 9; ++i) {
        m.regs[I2C_CONF_DST_OFFSET + i] = eu_regs[i];
    }
    struct tm fall = {.tm_year = 2027 - 1900, .tm_mon = 9, .tm_mday = 31,
                      .tm_hour = 2, .tm_min = 30, .tm_sec = 15, .tm_isdst = 1};
    time_t fall_first = mktime(&fall);
    fall.tm_isdst = 0;
    time_t fall_second = mktime(&fall);
    assert(fall_second - fall_first == 3600);

    mock_wp5_set_rtc_from_tm(&m, &fall);
    m.regs[I2C_CONF_DST_APPLIED] = 1;
    m.set_clock_called = false;
    assert(rtc_to_system());
    assert(m.set_clock_called && m.set_clock_value == fall_first);

    /* Retry succeeds when DST_APPLIED flips mid-first-snapshot */
    m.regs[I2C_CONF_DST_APPLIED] = 1;
    m.flip_dst_applied_on_rtc_read = true;
    m.set_clock_called = false;
    assert(rtc_to_system());
    assert(m.set_clock_called && m.set_clock_value == fall_second);

    /* wp5_set_dst_settings(): disable fast path */
    assert(m.regs[I2C_CONF_DST_OFFSET] != 0);
    Wp5DstRule disabled = {0};
    assert(wp5_set_dst_settings(&disabled));
    assert(m.regs[I2C_CONF_DST_OFFSET] == 0);

    /* wp5_set_dst_settings(): enable happy path */
    struct tm now_tm = {.tm_year = 2026 - 1900, .tm_mon = 10, .tm_mday = 14,
                        .tm_hour = 14, .tm_min = 15, .tm_sec = 0, .tm_isdst = 0};
    time_t now_t = mktime(&now_tm);
    m.wall_time_sec = now_t;
    mock_wp5_set_rtc_from_tm(&m, &now_tm);
    m.regs[I2C_CONF_DST_APPLIED] = 0;
    assert(wp5_set_dst_settings(&eu));
    for (int i = 0; i < 9; ++i) {
        assert(m.regs[I2C_CONF_DST_OFFSET + i] == eu_regs[i]);
    }

    /* wp5_set_dst_settings(): rollback restores previous registers on write failure */
    Wp5DstRule prev_rule = eu;
    prev_rule.begin.minute = 5;
    uint8_t prev_regs[9];
    assert(wp5_dst_encode(&prev_rule, prev_regs));
    for (int i = 0; i < 9; ++i) {
        m.regs[I2C_CONF_DST_OFFSET + i] = prev_regs[i];
    }
    m.regs[I2C_CONF_DST_APPLIED] = 0;

    /* wp5_set_dst_settings(): rollback runs on write failure; since the injected
     * fault on DST_END_HOUR persists during restore_dst_regs(), prior bytes
     * in 0x2D..0x35 (except DST_END_HOUR) are restored and DST_OFFSET (0x2C)
     * is safely left disabled (0). */
    m.fail_write_reg = I2C_CONF_DST_END_HOUR;
    m.fail_write_after_n = 0;
    m.fail_write_seen = 0;
    assert(!wp5_set_dst_settings(&eu));
    assert(m.regs[I2C_CONF_DST_OFFSET] == 0);
    assert(m.regs[I2C_CONF_DST_BEGIN_MIN] == prev_regs[4]);
    assert(m.regs[I2C_CONF_DST_APPLIED] == 0);
    m.fail_write_reg = -1;

    mock_wp5_uninstall();
}

/* --------------------------------------------------------------------------
 * Group 6: Admin commands & stream helpers
 * -------------------------------------------------------------------------- */

static size_t build_packet(const char *name, const uint8_t *content, size_t content_len,
                           bool has_content, uint8_t *out, size_t out_size) {
    static const char hex[] = "0123456789ABCDEF";
    size_t pos = 0;
    size_t nlen = strlen(name);
    assert(pos + nlen + content_len + 8 < out_size);
    out[pos++] = PACKET_BEGIN;
    memcpy(out + pos, name, nlen);
    pos += nlen;
    out[pos++] = PACKET_DELIMITER;
    if (has_content) {
        if (content_len > 0) {
            memcpy(out + pos, content, content_len);
            pos += content_len;
        }
        out[pos++] = PACKET_DELIMITER;
    }
    uint8_t crc = calculate_crc8(out, pos);
    out[pos++] = (uint8_t)hex[(crc >> 4) & 0x0F];
    out[pos++] = (uint8_t)hex[crc & 0x0F];
    out[pos++] = PACKET_END;
    return pos;
}

static void test_admin_and_streams(const char *lock_path) {
    MockWp5 m;
    setup_mock(&m, lock_path);

    /* Busy polls (0xFE) -> 0xFF pending -> 0x00 OK */
    m.admin_busy_polls_remaining = 3;
    uint8_t status = ADMIN_STATUS_UNKNOWN;
    assert(run_admin_command_wait(I2C_ADMIN_PWD_CMD_SYNC_CONF, &status));
    assert(status == ADMIN_STATUS_OK);

    /* Error status propagation (0x04 invalid packet) */
    m.admin_override_status_enabled = true;
    m.admin_override_status = ADMIN_STATUS_INVALID_PACKET;
    assert(run_admin_command_wait(I2C_ADMIN_PWD_CMD_SYNC_CONF, &status));
    assert(status == ADMIN_STATUS_INVALID_PACKET);
    m.admin_override_status_enabled = false;

    /* Virtual 8000 ms timeout while device remains BUSY */
    m.now_monotonic_us = 5000000ULL;
    m.admin_busy_polls_remaining = 2000;
    status = ADMIN_STATUS_OK;
    assert(!run_admin_command_wait(I2C_ADMIN_PWD_CMD_SYNC_CONF, &status));
    assert(status == ADMIN_STATUS_BUSY);
    assert(m.now_monotonic_us - 5000000ULL >= 8000000ULL);
    m.admin_busy_polls_remaining = 0;

    /* Stream upload (0xA355) */
    uint8_t pkt[512];
    const char *content = "BEGIN 2026-01-01 00:00:00\nON M5\nOFF M5\n";
    size_t plen = build_packet("demo.wpi", (const uint8_t *)content, strlen(content), true, pkt, sizeof(pkt));
    assert(i2c_set(-1, I2C_ADMIN_DIR, DIRECTORY_SCHEDULE));
    assert(i2c_write_stream_util(-1, I2C_ADMIN_UPLOAD, pkt, (int)plen, PACKET_END) == (int)plen);
    assert(run_admin_command_wait(I2C_ADMIN_PWD_CMD_FILE_UPLOAD, &status));
    assert(status == ADMIN_STATUS_OK);

    const MockWp5File *stored = mock_wp5_find_file(&m, "demo.wpi");
    assert(stored != NULL && stored->size == strlen(content));
    assert(memcmp(stored->data, content, stored->size) == 0);

    /* Add active file and test list (0xA0F1) */
    assert(mock_wp5_add_file(&m, "schedule.wpi", (const uint8_t *)"ON H1\n", 6, true));
    assert(run_admin_command_wait(I2C_ADMIN_PWD_CMD_LIST_FILES, &status));
    assert(status == ADMIN_STATUS_OK);
    uint8_t list_buf[256];
    int list_len = i2c_read_stream_util(-1, I2C_ADMIN_DOWNLOAD, list_buf, sizeof(list_buf) - 1, PACKET_END);
    assert(list_len > 4);
    list_buf[list_len] = '\0';
    assert(strstr((const char *)list_buf, "demo.wpi|") != NULL);
    assert(strstr((const char *)list_buf, "schedule.wpi|") != NULL);

    /* Multi-chunk download (0xA456 + 0xA560) + EOF <0000||HH> */
    m.download_chunk_size = 16;
    plen = build_packet("demo.wpi", NULL, 0, false, pkt, sizeof(pkt));
    assert(i2c_write_stream_util(-1, I2C_ADMIN_UPLOAD, pkt, (int)plen, PACKET_END) == (int)plen);
    assert(run_admin_command_wait(I2C_ADMIN_PWD_CMD_FILE_DOWNLOAD, &status));
    assert(status == ADMIN_STATUS_OK);

    char reassembled[128];
    size_t reassembled_len = 0;
    bool got_eof = false;
    for (int round = 0; round < 10; ++round) {
        uint8_t chunk[128];
        int clen = i2c_read_stream_util(-1, I2C_ADMIN_DOWNLOAD, chunk, sizeof(chunk), PACKET_END);
        assert(clen >= 10);
        assert(chunk[0] == '<' && chunk[5] == '|' && chunk[clen - 1] == '>');
        chunk[5] = '\0';
        unsigned int payload_len = (unsigned int)strtoul((const char *)&chunk[1], NULL, 16);
        if (payload_len == 0) {
            got_eof = true;
            break;
        }
        assert(reassembled_len + payload_len < sizeof(reassembled));
        memcpy(reassembled + reassembled_len, chunk + 6, payload_len);
        reassembled_len += payload_len;
        assert(run_admin_command_wait(I2C_ADMIN_PWD_CMD_FILE_DOWNLOAD_NEXT, &status));
        assert(status == ADMIN_STATUS_OK);
    }
    assert(got_eof);
    assert(reassembled_len == strlen(content));
    assert(memcmp(reassembled, content, reassembled_len) == 0);

    /* Delete inactive file succeeds; delete active file returns 0x02 */
    plen = build_packet("demo.wpi", NULL, 0, false, pkt, sizeof(pkt));
    assert(i2c_write_stream_util(-1, I2C_ADMIN_UPLOAD, pkt, (int)plen, PACKET_END) == (int)plen);
    assert(run_admin_command_wait(I2C_ADMIN_PWD_CMD_FILE_DELETE, &status));
    assert(status == ADMIN_STATUS_OK);
    assert(mock_wp5_find_file(&m, "demo.wpi") == NULL);

    plen = build_packet("schedule.wpi", NULL, 0, false, pkt, sizeof(pkt));
    assert(i2c_write_stream_util(-1, I2C_ADMIN_UPLOAD, pkt, (int)plen, PACKET_END) == (int)plen);
    assert(run_admin_command_wait(I2C_ADMIN_PWD_CMD_FILE_DELETE, &status));
    assert(status == ADMIN_STATUS_CANNOT_DELETE_ACTIVE);

    mock_wp5_uninstall();
}

/* --------------------------------------------------------------------------
 * Group 7: Lock cohesion across multi-register, admin, and stream sequences
 * -------------------------------------------------------------------------- */

typedef struct {
    int probe_fd;
    unsigned int io_calls;
    unsigned int sleep_calls;
    bool all_locked;
} LockProbeState;

static bool is_probe_locked(int probe_fd) {
    int rc = flock(probe_fd, LOCK_EX | LOCK_NB);
    if (rc == 0) {
        flock(probe_fd, LOCK_UN);
        return false;
    }
    return errno == EWOULDBLOCK;
}

static void on_io_check_lock(void *ctx, bool is_write, uint8_t reg) {
    (void)is_write;
    (void)reg;
    LockProbeState *st = (LockProbeState *)ctx;
    st->io_calls++;
    if (!is_probe_locked(st->probe_fd)) {
        st->all_locked = false;
    }
}

static void on_sleep_check_lock(void *ctx, unsigned int usec) {
    (void)usec;
    LockProbeState *st = (LockProbeState *)ctx;
    st->sleep_calls++;
    if (!is_probe_locked(st->probe_fd)) {
        st->all_locked = false;
    }
}

static void test_lock_cohesion(const char *lock_path) {
    MockWp5 m;
    setup_mock(&m, lock_path);

    int probe_fd = open(lock_path, O_RDWR);
    assert(probe_fd >= 0);

    LockProbeState st = {.probe_fd = probe_fd, .io_calls = 0, .sleep_calls = 0, .all_locked = true};
    m.hook_ctx = &st;
    m.on_io_hook = on_io_check_lock;
    m.on_sleep_hook = on_sleep_check_lock;

    /* get_temperature(): lock held continuously across MSB + retry sleep + LSB */
    mock_wp5_set_temperature_c(&m, 23.5f);
    m.read_nack_count = 1;
    st.io_calls = 0; st.sleep_calls = 0; st.all_locked = true;
    assert(approx_eq(get_temperature(), 23.5f, 0.0001f));
    assert(st.io_calls >= 3 && st.sleep_calls >= 1 && st.all_locked);
    assert(!is_probe_locked(probe_fd));

    /* get_vusb() (get_thousandth): lock held across MSB + retry sleep + LSB */
    mock_wp5_set_adc(&m, I2C_VUSB_MV_MSB, 5012);
    m.read_nack_count = 1;
    st.io_calls = 0; st.sleep_calls = 0; st.all_locked = true;
    assert(approx_eq(get_vusb(), 5.012f, 0.0001f));
    assert(st.io_calls >= 3 && st.sleep_calls >= 1 && st.all_locked);
    assert(!is_probe_locked(probe_fd));

    /* set_startup_time(): lock held across all 4 writes including NACK retry */
    m.write_nack_count = 1;
    st.io_calls = 0; st.sleep_calls = 0; st.all_locked = true;
    assert(set_startup_time(15, 8, 30, 0));
    assert(st.io_calls >= 5 && st.sleep_calls >= 1 && st.all_locked);
    assert(!is_probe_locked(probe_fd));

    /* run_admin_command_wait(): lock held across busy polls, pending, pwd, cmd, poll */
    m.admin_busy_polls_remaining = 2;
    uint8_t status = ADMIN_STATUS_UNKNOWN;
    st.io_calls = 0; st.sleep_calls = 0; st.all_locked = true;
    assert(run_admin_command_wait(I2C_ADMIN_PWD_CMD_SYNC_CONF, &status));
    assert(status == ADMIN_STATUS_OK);
    assert(st.sleep_calls >= 2 && st.all_locked);
    assert(!is_probe_locked(probe_fd));

    /* i2c_write_stream_util(): lock held across all bytes + retry sleep */
    uint8_t pkt[] = "<test|12>";
    m.write_nack_count = 1;
    st.io_calls = 0; st.sleep_calls = 0; st.all_locked = true;
    assert(i2c_write_stream_util(-1, I2C_ADMIN_UPLOAD, pkt, (int)sizeof(pkt) - 1, '>') == (int)sizeof(pkt) - 1);
    assert(st.io_calls >= (unsigned int)sizeof(pkt) && st.sleep_calls >= 1 && st.all_locked);
    assert(!is_probe_locked(probe_fd));

    /* i2c_read_stream_util(): lock held across all bytes (and released on error) */
    memcpy(m.download_buf, "<ok|00>", 7);
    m.download_len = 7;
    m.download_pos = 0;
    uint8_t rbuf[16];
    st.io_calls = 0; st.sleep_calls = 0; st.all_locked = true;
    assert(i2c_read_stream_util(-1, I2C_ADMIN_DOWNLOAD, rbuf, sizeof(rbuf), '>') == 7);
    assert(st.io_calls == 7 && st.all_locked);
    assert(!is_probe_locked(probe_fd));

    m.download_pos = 0;
    m.read_nack_count = 1;
    assert(i2c_read_stream_util(-1, I2C_ADMIN_DOWNLOAD, rbuf, sizeof(rbuf), '>') == -1);
    assert(!is_probe_locked(probe_fd));

    close(probe_fd);
    mock_wp5_uninstall();
}

static void test_ext_caps_and_burst_write(const char *lock_path) {
    MockWp5 m;
    mock_wp5_init(&m);
    m.lock_file_path = lock_path;
    mock_wp5_install(&m);

    uint8_t caps = 0xFF, bmax = 0xFF;

    /* Extended firmware (0xA5 / 0x0F / 32) */
    assert(wp5_probe_ext_caps(-1, &caps, &bmax) == 0);
    assert(caps == (WP5_CAP_LOG_EXT | WP5_CAP_TRANSFER_EXT | WP5_CAP_TELEMETRY_EXT | WP5_CAP_OTA_EXT));
    assert(bmax == WP5_UPLOAD_BURST_MAX);

    /* Burst max clamped to 32 if firmware reports higher */
    m.ext_burst_max = 64;
    assert(wp5_probe_ext_caps(-1, &caps, &bmax) == 0);
    assert(bmax == WP5_UPLOAD_BURST_MAX);
    m.ext_burst_max = WP5_UPLOAD_BURST_MAX;

    /* Partial caps without TRANSFER_EXT leaves burst_max = 0 */
    m.ext_caps = WP5_CAP_LOG_EXT;
    assert(wp5_probe_ext_caps(-1, &caps, &bmax) == 0);
    assert(caps == WP5_CAP_LOG_EXT && bmax == 0);
    m.ext_caps = WP5_CAP_LOG_EXT | WP5_CAP_TRANSFER_EXT | WP5_CAP_TELEMETRY_EXT;

    /* Stock v1.8 (0x00 and 0xFF) returns 0 with caps=0, bmax=0 */
    mock_wp5_set_stock_v18(&m);
    assert(wp5_probe_ext_caps(-1, &caps, &bmax) == 0);
    assert(caps == 0 && bmax == 0);
    m.ext_magic = 0xFF;
    assert(wp5_probe_ext_caps(-1, &caps, &bmax) == 0);
    assert(caps == 0 && bmax == 0);

    /* Persistent read NACK returns -EIO */
    m.ext_magic = WP5_EXT_MAGIC;
    m.read_nack_count = 1000;
    assert(wp5_probe_ext_caps(-1, &caps, &bmax) == -EIO);
    m.read_nack_count = 0;

    /* Burst upload helper: invalid lengths rejected */
    const uint8_t payload[] = "<a|bc|00>";
    uint8_t too_big[WP5_UPLOAD_BURST_MAX + 1];
    memset(too_big, 'x', sizeof(too_big));
    assert(i2c_write_upload_burst(-1, NULL, 4) == -EINVAL);
    assert(i2c_write_upload_burst(-1, payload, 0) == -EINVAL);
    assert(i2c_write_upload_burst(-1, too_big, sizeof(too_big)) == -EINVAL);

    /* Burst upload succeeds and retries transient NACK */
    m.ext_caps = WP5_CAP_LOG_EXT | WP5_CAP_TRANSFER_EXT | WP5_CAP_TELEMETRY_EXT;
    m.ext_burst_max = WP5_UPLOAD_BURST_MAX;
    m.write_nack_count = 2;
    assert(i2c_write_upload_burst(-1, payload, (uint8_t)strlen((const char *)payload)) == 0);
    assert(m.burst_writes == 1);
    assert(m.upload_len == strlen((const char *)payload));
    assert(memcmp(m.upload_buf, payload, m.upload_len) == 0);

    mock_wp5_uninstall();
}

int main(void) {
    char lock_path[64];
    make_temp_lock_path(lock_path, sizeof(lock_path));

    test_pure_helpers();
    test_i2c_transport(lock_path);
    test_locking(lock_path);
    test_telemetry(lock_path);
    test_rtc_and_dst_sync(lock_path);
    test_admin_and_streams(lock_path);
    test_lock_cohesion(lock_path);
    test_ext_caps_and_burst_write(lock_path);

    unlink(lock_path);
    puts("All wp5lib unit and characterization tests passed");
    return 0;
}
