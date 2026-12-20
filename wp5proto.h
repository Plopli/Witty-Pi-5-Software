#ifndef WP5PROTO_H
#define WP5PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WP5_PROTO_MAX_REQ_BYTES     (64 * 1024)
#define WP5_PROTO_MAX_RESP_BYTES    (4 * 1024 * 1024)

/* Base64 (RFC 4648 strict) */
int wp5_base64_encode(const uint8_t *in, size_t in_len, char **out_str, size_t *out_len);
int wp5_base64_decode(const char *in, size_t in_len, uint8_t **out_buf, size_t *out_len);

/* Dynamic JSON builder */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
    bool oom;
} Wp5JsonBuf;

void wp5_json_init(Wp5JsonBuf *buf);
void wp5_json_free(Wp5JsonBuf *buf);
bool wp5_json_append_raw(Wp5JsonBuf *buf, const char *raw, size_t len);
bool wp5_json_append_cstr(Wp5JsonBuf *buf, const char *raw);
bool wp5_json_append_str(Wp5JsonBuf *buf, const char *str);
bool wp5_json_append_str_len(Wp5JsonBuf *buf, const char *str, size_t len);
bool wp5_json_append_int(Wp5JsonBuf *buf, int64_t val);
bool wp5_json_append_double(Wp5JsonBuf *buf, double val, int precision);
bool wp5_json_append_bool(Wp5JsonBuf *buf, bool val);
bool wp5_json_append_null(Wp5JsonBuf *buf);

/* Strict JSON validator & reader */
bool wp5_json_validate(const char *json, size_t len);
bool wp5_json_obj_get(const char *obj, size_t obj_len, const char *key,
                      const char **val_out, size_t *val_len_out);
bool wp5_json_parse_string(const char *val, size_t val_len, char **out_str);
bool wp5_json_parse_int64(const char *val, size_t val_len, int64_t *out);
bool wp5_json_parse_double(const char *val, size_t val_len, double *out);
bool wp5_json_parse_bool(const char *val, size_t val_len, bool *out);
bool wp5_json_is_null(const char *val, size_t val_len);
bool wp5_json_is_object(const char *val, size_t val_len);
bool wp5_json_is_array(const char *val, size_t val_len);
bool wp5_json_array_next(const char *arr, size_t arr_len, size_t *cursor,
                         const char **elem_out, size_t *elem_len_out);

/* Bounded NDJSON line I/O */
int wp5_proto_write_line(int fd, const char *json, size_t len);
int wp5_proto_read_line(int fd, char **out_line, size_t *out_len, size_t max_bytes);

/* Central RPC method authorization table */
typedef struct {
    const char *name;
    bool requires_write;
} Wp5RpcMethodSpec;

size_t wp5_proto_method_count(void);
const Wp5RpcMethodSpec *wp5_proto_method_at(size_t idx);
const Wp5RpcMethodSpec *wp5_proto_find_method(const char *name);

/* Canonical error codes & response builder */
const char *wp5_proto_errno_code(int err);
int wp5_proto_code_to_errno(const char *code);
bool wp5_proto_build_error(Wp5JsonBuf *out, const char *id_raw, size_t id_len,
                           const char *code, const char *message);

#endif /* WP5PROTO_H */
