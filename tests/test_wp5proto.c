#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "wp5proto.h"

static void test_base64(void) {
    static const struct { const char *plain; const char *enc; } vecs[] = {
        {"", ""},
        {"f", "Zg=="},
        {"fo", "Zm8="},
        {"foo", "Zm9v"},
        {"foobar", "Zm9vYmFy"},
        {"BEGIN\nON M5\n", "QkVHSU4KT04gTTUK"},
    };
    for (size_t i = 0; i < sizeof(vecs) / sizeof(vecs[0]); ++i) {
        char *enc = NULL;
        size_t enc_len = 0;
        assert(wp5_base64_encode((const uint8_t *)vecs[i].plain, strlen(vecs[i].plain), &enc, &enc_len) == 0);
        assert(enc_len == strlen(vecs[i].enc) && strcmp(enc, vecs[i].enc) == 0);

        uint8_t *dec = NULL;
        size_t dec_len = 0;
        assert(wp5_base64_decode(enc, enc_len, &dec, &dec_len) == 0);
        assert(dec_len == strlen(vecs[i].plain) && memcmp(dec, vecs[i].plain, dec_len) == 0);
        free(enc);
        free(dec);
    }

    /* Binary round-trip (0x00..0xFF) */
    uint8_t bin[256];
    for (int i = 0; i < 256; ++i) bin[i] = (uint8_t)i;
    char *benc = NULL;
    size_t benc_len = 0;
    assert(wp5_base64_encode(bin, sizeof(bin), &benc, &benc_len) == 0);
    uint8_t *bdec = NULL;
    size_t bdec_len = 0;
    assert(wp5_base64_decode(benc, benc_len, &bdec, &bdec_len) == 0);
    assert(bdec_len == sizeof(bin) && memcmp(bdec, bin, sizeof(bin)) == 0);
    free(benc);
    free(bdec);

    /* Invalid inputs */
    uint8_t *bad = NULL;
    size_t bad_len = 0;
    assert(wp5_base64_decode("abc", 3, &bad, &bad_len) == -EINVAL);
    assert(wp5_base64_decode("ab!=", 4, &bad, &bad_len) == -EINVAL);
    assert(wp5_base64_decode("a=bc", 4, &bad, &bad_len) == -EINVAL);
    assert(wp5_base64_decode("Zh==", 4, &bad, &bad_len) == -EINVAL); /* non-zero padding bits */
    assert(wp5_base64_decode("Zg==Zg==", 8, &bad, &bad_len) == -EINVAL); /* padding mid-stream */
}

static void test_json(void) {
    Wp5JsonBuf jb;
    wp5_json_init(&jb);
    assert(wp5_json_append_cstr(&jb, "{\"id\":1,\"msg\":"));
    assert(wp5_json_append_str(&jb, "hello \"world\"\nline2\t\x01"));
    assert(wp5_json_append_cstr(&jb, ",\"num\":"));
    assert(wp5_json_append_int(&jb, -42));
    assert(wp5_json_append_cstr(&jb, ",\"flt\":"));
    assert(wp5_json_append_double(&jb, 12.345, 3));
    assert(wp5_json_append_cstr(&jb, ",\"ok\":"));
    assert(wp5_json_append_bool(&jb, true));
    assert(wp5_json_append_cstr(&jb, ",\"nil\":"));
    assert(wp5_json_append_null(&jb));
    assert(wp5_json_append_cstr(&jb, ",\"arr\":[\"a\",\"b\"]}"));

    assert(wp5_json_validate(jb.data, jb.len));

    const char *v = NULL;
    size_t vl = 0;
    char *s = NULL;
    int64_t iv = 0;
    double dv = 0.0;
    bool bv = false;

    assert(wp5_json_obj_get(jb.data, jb.len, "msg", &v, &vl));
    assert(wp5_json_parse_string(v, vl, &s));
    assert(strcmp(s, "hello \"world\"\nline2\t\x01") == 0);
    free(s);

    assert(wp5_json_obj_get(jb.data, jb.len, "num", &v, &vl) && wp5_json_parse_int64(v, vl, &iv) && iv == -42);
    assert(wp5_json_obj_get(jb.data, jb.len, "flt", &v, &vl) && wp5_json_parse_double(v, vl, &dv) && dv > 12.34 && dv < 12.35);
    assert(wp5_json_obj_get(jb.data, jb.len, "ok", &v, &vl) && wp5_json_parse_bool(v, vl, &bv) && bv);
    assert(wp5_json_obj_get(jb.data, jb.len, "nil", &v, &vl) && wp5_json_is_null(v, vl));

    assert(wp5_json_obj_get(jb.data, jb.len, "arr", &v, &vl) && wp5_json_is_array(v, vl));
    size_t cur = 0;
    const char *el = NULL;
    size_t el_len = 0;
    assert(wp5_json_array_next(v, vl, &cur, &el, &el_len) && wp5_json_parse_string(el, el_len, &s) && strcmp(s, "a") == 0);
    free(s);
    assert(wp5_json_array_next(v, vl, &cur, &el, &el_len) && wp5_json_parse_string(el, el_len, &s) && strcmp(s, "b") == 0);
    free(s);
    assert(!wp5_json_array_next(v, vl, &cur, &el, &el_len));

    wp5_json_free(&jb);

    /* Reject malformed JSON */
    assert(!wp5_json_validate("", 0));
    assert(!wp5_json_validate("{bad}", 5));
    assert(!wp5_json_validate("{\"a\":1,}", 8));
    assert(!wp5_json_validate("{\"a\":1} trailing", 16));
    assert(!wp5_json_validate("\"raw\nnewline\"", 13));
}

static void test_ndjson_framing(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    const char *msg = "{\"id\":7,\"method\":\"daemon.ping\"}";
    assert(wp5_proto_write_line(sv[0], msg, strlen(msg)) == 0);

    char *line = NULL;
    size_t len = 0;
    assert(wp5_proto_read_line(sv[1], &line, &len, 1024) == 0);
    assert(len == strlen(msg) && strcmp(line, msg) == 0);
    free(line);

    /* Oversized line rejected with -EMSGSIZE */
    const char *big = "{\"data\":\"0123456789abcdefghijklmnopqrstuvwxyz\"}";
    assert(wp5_proto_write_line(sv[0], big, strlen(big)) == 0);
    assert(wp5_proto_read_line(sv[1], &line, &len, 16) == -EMSGSIZE);

    close(sv[0]);
    close(sv[1]);

    /* Clean EOF */
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    close(sv[0]);
    assert(wp5_proto_read_line(sv[1], &line, &len, 1024) == 1);
    close(sv[1]);
}

static void test_method_table(void) {
    static const char *ro[] = {
        "daemon.ping", "status.get", "rtc.get", "alarm.get", "config.get",
        "dst.get", "schedule.list", "schedule.download", "log.download",
        "log.live", "log.tail", "firmware.info",
    };
    static const char *rw[] = {
        "rtc.sync", "alarm.set", "alarm.clear", "config.set", "dst.set",
        "dst.disable", "schedule.upload", "schedule.activate",
        "schedule.delete", "schedule.purge", "log.truncate", "admin.exec",
        "power.notify",
        "firmware.ota_begin", "firmware.ota_write_page", "firmware.ota_verify",
        "firmware.ota_apply", "firmware.ota_commit", "firmware.ota_abort",
    };

    assert(wp5_proto_method_count() == (sizeof(ro) / sizeof(ro[0])) + (sizeof(rw) / sizeof(rw[0])));
    assert(wp5_proto_method_count() == 31);
    for (size_t i = 0; i < sizeof(ro) / sizeof(ro[0]); ++i) {
        const Wp5RpcMethodSpec *m = wp5_proto_find_method(ro[i]);
        assert(m != NULL && !m->requires_write);
    }
    for (size_t i = 0; i < sizeof(rw) / sizeof(rw[0]); ++i) {
        const Wp5RpcMethodSpec *m = wp5_proto_find_method(rw[i]);
        assert(m != NULL && m->requires_write);
    }
    assert(wp5_proto_find_method("no.such.method") == NULL);

    /* Error code round-trip */
    assert(strcmp(wp5_proto_errno_code(-EACCES), "EACCES") == 0);
    assert(wp5_proto_code_to_errno("EACCES") == EACCES);
    assert(strcmp(wp5_proto_errno_code(EMSGSIZE), "EMSGSIZE") == 0);
    assert(wp5_proto_code_to_errno("EMSGSIZE") == EMSGSIZE);
    assert(strcmp(wp5_proto_errno_code(-ENOTSUP), "ENOSYS") == 0);
    assert(strcmp(wp5_proto_errno_code(-ENOSYS), "ENOSYS") == 0);
}

int main(void) {
    test_base64();
    test_json();
    test_ndjson_framing();
    test_method_table();
    puts("All wp5proto tests passed");
    return 0;
}
