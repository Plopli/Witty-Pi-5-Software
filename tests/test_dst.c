#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../wp5dst.h"

static void zone(const char *name) {
    assert(setenv("TZ", name, 1) == 0);
    tzset();
}

static void test_eu(void) {
    Wp5DstRule rule;
    wp5_dst_central_europe_rule(&rule);
    uint8_t encoded[9];
    assert(wp5_dst_encode(&rule, encoded));
    const uint8_t expected[9] = {0x3c, 0x03, 0x00, 0x02, 0x00, 0x10, 0x00, 0x03, 0x00};
    assert(memcmp(encoded, expected, sizeof(expected)) == 0);
    Wp5DstRule decoded;
    assert(wp5_dst_decode(encoded, &decoded));
    assert(decoded.begin.week == 0 && decoded.end.month == 10);
    zone("Europe/Amsterdam");
    assert(wp5_dst_matches_system_timezone(&rule, 1780000000));
    zone("Europe/London");
    assert(!wp5_dst_matches_system_timezone(&rule, 1780000000));
    Wp5DstRule west, east;
    wp5_dst_western_europe_rule(&west);
    wp5_dst_eastern_europe_rule(&east);
    assert(wp5_dst_matches_system_timezone(&west, 1780000000));
    zone("Europe/Lisbon");
    assert(wp5_dst_matches_system_timezone(&west, 1780000000));
    zone("Europe/Helsinki");
    assert(wp5_dst_matches_system_timezone(&east, 1780000000));
    zone("UTC");
    assert(!wp5_dst_matches_system_timezone(&rule, 1780000000));
    zone("America/New_York");
    assert(!wp5_dst_matches_system_timezone(&rule, 1780000000));
}

static void test_us(void) {
    Wp5DstRule rule;
    wp5_dst_us_rule(&rule);
    uint8_t encoded[9];
    assert(wp5_dst_encode(&rule, encoded));
    const uint8_t expected[9] = {0x3c, 0x03, 0x20, 0x02, 0x00, 0x11, 0x10, 0x02, 0x00};
    assert(memcmp(encoded, expected, sizeof(expected)) == 0);
    zone("America/New_York");
    assert(wp5_dst_matches_system_timezone(&rule, 1780000000));
    zone("America/Chicago");
    assert(wp5_dst_matches_system_timezone(&rule, 1780000000));
    zone("Europe/Amsterdam");
    assert(!wp5_dst_matches_system_timezone(&rule, 1780000000));
}

static void test_custom(void) {
    Wp5DstRule rule = {.offset_minutes = 60, .fixed_date = true,
        .begin = {.month = 4, .date = 6, .hour = 2, .minute = 15},
        .end = {.month = 10, .date = 6, .hour = 3, .minute = 15}};
    uint8_t encoded[9];
    assert(wp5_dst_encode(&rule, encoded));
    assert(encoded[0] == 0xbc && encoded[2] == 0x06 && encoded[6] == 0x06);
    Wp5DstRule decoded;
    assert(wp5_dst_decode(encoded, &decoded));
    assert(decoded.fixed_date && decoded.begin.date == 6 && decoded.end.hour == 3);
    encoded[4] = 0x6a;
    assert(!wp5_dst_decode(encoded, &decoded));
    rule.begin.month = 13;
    assert(!wp5_dst_encode(&rule, encoded));
}

static void test_disabled_and_southern(void) {
    Wp5DstRule disabled = {0};
    uint8_t regs[9] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    assert(wp5_dst_decode(regs, &disabled));
    assert(disabled.offset_minutes == 0);
    Wp5DstRule southern = {.offset_minutes = 60,
        .begin = {.month = 10, .week = 1, .weekday = 0, .hour = 2},
        .end = {.month = 4, .week = 1, .weekday = 0, .hour = 3}};
    zone("Australia/Sydney");
    assert(wp5_dst_matches_system_timezone(&southern, 1780000000));
    zone("Europe/Amsterdam");
    assert(!wp5_dst_matches_system_timezone(&southern, 1780000000));
}

static void test_fall_back(void) {
    zone("Europe/Amsterdam");
    struct tm t = {.tm_year = 2027 - 1900, .tm_mon = 9, .tm_mday = 31,
                   .tm_hour = 2, .tm_min = 30, .tm_isdst = 1};
    time_t first = mktime(&t);
    t = (struct tm){.tm_year = 2027 - 1900, .tm_mon = 9, .tm_mday = 31,
                   .tm_hour = 2, .tm_min = 30, .tm_isdst = 0};
    time_t second = mktime(&t);
    assert(first != (time_t)-1 && second - first == 3600);
    struct tm local;
    localtime_r(&first, &local);
    assert(local.tm_hour == 2 && local.tm_isdst > 0);
    localtime_r(&second, &local);
    assert(local.tm_hour == 2 && local.tm_isdst == 0);
}

static struct tm rtc_wall_from_epoch(time_t epoch) {
    struct tm wall;
    assert(localtime_r(&epoch, &wall));
    return wall;
}

static void test_rtc_clock_consistency(void) {
    zone("Europe/Amsterdam");
    struct tm current = {.tm_year = 2026 - 1900, .tm_mon = 10,
                         .tm_mday = 14, .tm_hour = 14,
                         .tm_min = 15, .tm_isdst = 0};
    time_t now = mktime(&current);
    assert(now != (time_t)-1);
    struct tm rtc = rtc_wall_from_epoch(now);
    bool dst = true;
    assert(wp5_dst_rtc_matches_system(&rtc, now - 1, now + 1, 3, &dst));
    assert(!dst);
    rtc.tm_hour -= 1;
    assert(!wp5_dst_rtc_matches_system(&rtc, now - 1, now + 1, 3, &dst));
    rtc.tm_hour += 1;
    rtc.tm_sec += 5;
    assert(!wp5_dst_rtc_matches_system(&rtc, now, now, 3, &dst));
    rtc.tm_sec -= 5;
    assert(!wp5_dst_rtc_matches_system(&rtc, now + 2, now, 3, &dst));
    assert(!wp5_dst_rtc_matches_system(&rtc, now - 20, now, 3, &dst));
    rtc.tm_mon = 1; rtc.tm_mday = 30;
    assert(!wp5_dst_rtc_matches_system(&rtc, now, now, 3, &dst));

    /* During the repeated autumn hour the two identical RTC clock readings
     * have different absolute meanings; the Linux DST flag distinguishes them. */
    struct tm fall = {.tm_year = 2027 - 1900, .tm_mon = 9, .tm_mday = 31,
                      .tm_hour = 2, .tm_min = 30, .tm_isdst = 1};
    time_t first = mktime(&fall);
    fall.tm_isdst = 0;
    time_t second = mktime(&fall);
    assert(second - first == 3600);
    rtc = rtc_wall_from_epoch(first);
    assert(wp5_dst_rtc_matches_system(&rtc, first, first + 1, 3, &dst) && dst);
    assert(wp5_dst_rtc_matches_system(&rtc, second, second + 1, 3, &dst) && !dst);
    /* Reject a snapshot that straddles an actual DST transition. */
    time_t transition = first + 1800;
    assert(!wp5_dst_rtc_matches_system(&rtc, transition - 1,
                                       transition + 1, 3, &dst));

    zone("Australia/Sydney");
    struct tm summer = {.tm_year = 2027 - 1900, .tm_mon = 0, .tm_mday = 15,
                        .tm_hour = 14, .tm_isdst = 1};
    time_t summer_now = mktime(&summer);
    rtc = rtc_wall_from_epoch(summer_now);
    assert(wp5_dst_rtc_matches_system(&rtc, summer_now, summer_now, 3, &dst));
    assert(dst);
}

static void test_spring_forward(void) {
    zone("Europe/Amsterdam");
    /* 2027-03-28 01:59:59 CET -> 03:00:00 CEST */
    struct tm before_tm = {.tm_year = 2027 - 1900, .tm_mon = 2, .tm_mday = 28,
                           .tm_hour = 1, .tm_min = 59, .tm_sec = 55, .tm_isdst = 0};
    struct tm after_tm = {.tm_year = 2027 - 1900, .tm_mon = 2, .tm_mday = 28,
                          .tm_hour = 3, .tm_min = 0, .tm_sec = 5, .tm_isdst = 1};
    time_t before_t = mktime(&before_tm);
    time_t after_t = mktime(&after_tm);
    assert(before_t != (time_t)-1 && after_t != (time_t)-1);
    assert(after_t - before_t == 10);

    bool dst = true;
    struct tm rtc = rtc_wall_from_epoch(before_t);
    assert(wp5_dst_rtc_matches_system(&rtc, before_t, before_t, 3, &dst));
    assert(!dst);

    dst = false;
    rtc = rtc_wall_from_epoch(after_t);
    assert(wp5_dst_rtc_matches_system(&rtc, after_t, after_t, 3, &dst));
    assert(dst);

    /* Reject a bracket straddling the spring-forward transition instant. */
    time_t transition = before_t + 5;
    rtc = rtc_wall_from_epoch(transition);
    assert(!wp5_dst_rtc_matches_system(&rtc, transition - 1, transition + 1, 3, &dst));

    /* Nonexistent local wall time 02:30:00 must not match either side. */
    struct tm gap_rtc = {.tm_year = 2027 - 1900, .tm_mon = 2, .tm_mday = 28,
                         .tm_hour = 2, .tm_min = 30, .tm_sec = 0};
    assert(!wp5_dst_rtc_matches_system(&gap_rtc, before_t, before_t, 3, &dst));
    assert(!wp5_dst_rtc_matches_system(&gap_rtc, after_t, after_t, 3, &dst));
}

static void test_leap_year_and_feb29(void) {
    struct tm june_2028_tm = {.tm_year = 2028 - 1900, .tm_mon = 5, .tm_mday = 1,
                              .tm_hour = 12, .tm_isdst = -1};
    Wp5DstRule eu, us;
    wp5_dst_central_europe_rule(&eu);
    wp5_dst_us_rule(&us);

    zone("Europe/Amsterdam");
    time_t june_2028 = mktime(&june_2028_tm);
    assert(june_2028 != (time_t)-1);
    assert(wp5_dst_matches_system_timezone(&eu, june_2028));

    zone("America/New_York");
    june_2028 = mktime(&june_2028_tm);
    assert(june_2028 != (time_t)-1);
    assert(wp5_dst_matches_system_timezone(&us, june_2028));

    Wp5DstRule feb28 = {.offset_minutes = 60, .fixed_date = true,
                        .begin = {.month = 2, .date = 28, .hour = 2, .minute = 0},
                        .end   = {.month = 10, .date = 28, .hour = 3, .minute = 0}};
    uint8_t encoded[9];
    assert(wp5_dst_rule_valid(&feb28));
    assert(wp5_dst_encode(&feb28, encoded));

    /* Fixed-date Feb 29 rejection is intentional to maintain parity with
     * firmware v1.8 (which validates fixed dates against non-leap year 2023). */
    Wp5DstRule feb29 = feb28;
    feb29.begin.date = 29;
    assert(!wp5_dst_rule_valid(&feb29));
    assert(!wp5_dst_encode(&feb29, encoded));
}

static void test_non_60min_offsets(void) {
    static const uint8_t offsets[] = {1, 30, 127};
    for (int mode = 0; mode <= 1; ++mode) {
        bool fixed = (mode == 1);
        for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); ++i) {
            Wp5DstRule rule = {
                .offset_minutes = offsets[i],
                .fixed_date = fixed,
                .begin = {.month = 4, .week = fixed ? 0 : 1, .weekday = 0,
                          .date = fixed ? 5 : 0, .hour = 2, .minute = 0},
                .end   = {.month = 10, .week = fixed ? 0 : 1, .weekday = 0,
                          .date = fixed ? 5 : 0, .hour = 3, .minute = 0},
            };
            uint8_t encoded[9];
            assert(wp5_dst_encode(&rule, encoded));
            uint8_t expected_r0 = (uint8_t)((fixed ? 0x80 : 0x00) | offsets[i]);
            assert(encoded[0] == expected_r0);

            Wp5DstRule decoded;
            assert(wp5_dst_decode(encoded, &decoded));
            assert(decoded.offset_minutes == offsets[i]);
            assert(decoded.fixed_date == fixed);
        }
    }

    /* Offset >= 128 is invalid (bit 7 is reserved for fixed_date). */
    Wp5DstRule too_large = {.offset_minutes = 128, .fixed_date = false,
                            .begin = {.month = 3, .week = 0, .weekday = 0, .hour = 2},
                            .end   = {.month = 10, .week = 0, .weekday = 0, .hour = 3}};
    uint8_t encoded[9];
    assert(!wp5_dst_rule_valid(&too_large));
    assert(!wp5_dst_encode(&too_large, encoded));

    /* Bit 7 set with offset 0 still decodes as disabled while preserving fixed_date. */
    uint8_t disabled_fixed[9] = {0x80, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    Wp5DstRule decoded = {0};
    assert(wp5_dst_decode(disabled_fixed, &decoded));
    assert(decoded.offset_minutes == 0);
    assert(decoded.fixed_date);

    /* Australia/Lord_Howe uses a 30-minute Southern Hemisphere DST shift. */
    Wp5DstRule lh = {
        .offset_minutes = 30,
        .fixed_date = false,
        .begin = {.month = 10, .week = 1, .weekday = 0, .hour = 2, .minute = 0},
        .end   = {.month = 4,  .week = 1, .weekday = 0, .hour = 2, .minute = 0},
    };
    zone("Australia/Lord_Howe");
    assert(wp5_dst_matches_system_timezone(&lh, 1780000000));
    Wp5DstRule lh_wrong = lh;
    lh_wrong.offset_minutes = 60;
    assert(!wp5_dst_matches_system_timezone(&lh_wrong, 1780000000));
    zone("Australia/Sydney");
    assert(!wp5_dst_matches_system_timezone(&lh, 1780000000));
}

static void test_invalid_inputs_and_bcd(void) {
    Wp5DstRule valid_rec;
    wp5_dst_central_europe_rule(&valid_rec);
    Wp5DstRule valid_fixed = {.offset_minutes = 60, .fixed_date = true,
                              .begin = {.month = 4, .date = 10, .hour = 2, .minute = 0},
                              .end   = {.month = 10, .date = 10, .hour = 3, .minute = 0}};
    uint8_t buf[9];
    bool dst = false;
    struct tm wall = {.tm_year = 2026 - 1900, .tm_mon = 5, .tm_mday = 1, .tm_hour = 12};

    /* NULL argument rejection */
    assert(!wp5_dst_rule_valid(NULL));
    assert(!wp5_dst_encode(NULL, buf));
    assert(!wp5_dst_encode(&valid_rec, NULL));
    assert(!wp5_dst_decode(NULL, &valid_rec));
    assert(!wp5_dst_decode(buf, NULL));
    assert(!wp5_dst_matches_system_timezone(NULL, 1780000000));
    assert(!wp5_dst_rtc_matches_system(NULL, 1780000000, 1780000000, 3, &dst));
    assert(!wp5_dst_rtc_matches_system(&wall, 1780000000, 1780000000, 3, NULL));

    /* Invalid recurring and fixed fields for both begin and end */
    for (int which = 0; which < 2; ++which) {
        Wp5DstRule r;
        Wp5DstTimeSpec *s = NULL;

        r = valid_rec; s = which ? &r.end : &r.begin; s->month = 0;
        assert(!wp5_dst_rule_valid(&r));
        r = valid_rec; s = which ? &r.end : &r.begin; s->month = 13;
        assert(!wp5_dst_rule_valid(&r));
        r = valid_rec; s = which ? &r.end : &r.begin; s->hour = 24;
        assert(!wp5_dst_rule_valid(&r));
        r = valid_rec; s = which ? &r.end : &r.begin; s->minute = 60;
        assert(!wp5_dst_rule_valid(&r));
        r = valid_rec; s = which ? &r.end : &r.begin; s->weekday = 7;
        assert(!wp5_dst_rule_valid(&r));
        r = valid_rec; s = which ? &r.end : &r.begin; s->week = 6;
        assert(!wp5_dst_rule_valid(&r));

        r = valid_fixed; s = which ? &r.end : &r.begin; s->date = 0;
        assert(!wp5_dst_rule_valid(&r));
        r = valid_fixed; s = which ? &r.end : &r.begin; s->date = 32;
        assert(!wp5_dst_rule_valid(&r));
        r = valid_fixed; s = which ? &r.end : &r.begin; s->month = 4; s->date = 31;
        assert(!wp5_dst_rule_valid(&r));
    }

    /* Invalid BCD nibbles rejected in every rule register 1..8 */
    static const uint8_t bad_bcd[] = {0x0a, 0xa0, 0x1f, 0xf1, 0xff};
    assert(wp5_dst_encode(&valid_rec, buf));
    for (int reg = 1; reg < 9; ++reg) {
        for (size_t j = 0; j < sizeof(bad_bcd); ++j) {
            uint8_t corrupt[9];
            memcpy(corrupt, buf, sizeof(corrupt));
            corrupt[reg] = bad_bcd[j];
            Wp5DstRule out;
            assert(!wp5_dst_decode(corrupt, &out));
        }
    }
}

int main(void) {
    test_eu();
    test_us();
    test_custom();
    test_disabled_and_southern();
    test_fall_back();
    test_rtc_clock_consistency();
    test_spring_forward();
    test_leap_year_and_feb29();
    test_non_60min_offsets();
    test_invalid_inputs_and_bcd();
    puts("All DST rule and fall-back tests passed");
    return 0;
}
