#define _GNU_SOURCE
#include "wp5proto.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define WP5_JSON_MAX_DEPTH         32
#define WP5_PROTO_WRITE_TIMEOUT_MS 10000

/* --------------------------------------------------------------------------
 * Base64 (RFC 4648 strict)
 * -------------------------------------------------------------------------- */

static int b64_decode_char(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

int wp5_base64_encode(const uint8_t *in, size_t in_len, char **out_str, size_t *out_len) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!out_str || (in_len > 0 && !in)) {
        return -EINVAL;
    }
    *out_str = NULL;
    if (out_len) *out_len = 0;

    size_t enc_len = ((in_len + 2) / 3) * 4;
    char *buf = (char *)malloc(enc_len + 1);
    if (!buf) {
        return -ENOMEM;
    }

    size_t i = 0, o = 0;
    while (i + 3 <= in_len) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | (uint32_t)in[i + 2];
        buf[o++] = tbl[(v >> 18) & 0x3F];
        buf[o++] = tbl[(v >> 12) & 0x3F];
        buf[o++] = tbl[(v >> 6) & 0x3F];
        buf[o++] = tbl[v & 0x3F];
        i += 3;
    }
    size_t rem = in_len - i;
    if (rem == 1) {
        uint32_t v = (uint32_t)in[i] << 16;
        buf[o++] = tbl[(v >> 18) & 0x3F];
        buf[o++] = tbl[(v >> 12) & 0x3F];
        buf[o++] = '=';
        buf[o++] = '=';
    } else if (rem == 2) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8);
        buf[o++] = tbl[(v >> 18) & 0x3F];
        buf[o++] = tbl[(v >> 12) & 0x3F];
        buf[o++] = tbl[(v >> 6) & 0x3F];
        buf[o++] = '=';
    }
    buf[o] = '\0';

    *out_str = buf;
    if (out_len) *out_len = o;
    return 0;
}

int wp5_base64_decode(const char *in, size_t in_len, uint8_t **out_buf, size_t *out_len) {
    if (!out_buf || !out_len || (in_len > 0 && !in)) {
        return -EINVAL;
    }
    *out_buf = NULL;
    *out_len = 0;

    if (in_len == 0) {
        uint8_t *empty = (uint8_t *)calloc(1, 1);
        if (!empty) return -ENOMEM;
        *out_buf = empty;
        return 0;
    }
    if ((in_len % 4) != 0) {
        return -EINVAL;
    }

    size_t max_out = (in_len / 4) * 3;
    uint8_t *buf = (uint8_t *)malloc(max_out + 1);
    if (!buf) {
        return -ENOMEM;
    }

    size_t o = 0;
    for (size_t i = 0; i < in_len; i += 4) {
        bool pad2 = (in[i + 2] == '=');
        bool pad3 = (in[i + 3] == '=');

        /* Padding is only allowed in the final quantum */
        if ((pad2 || pad3) && (i + 4 != in_len)) {
            free(buf);
            return -EINVAL;
        }
        if (pad2 && !pad3) {
            free(buf);
            return -EINVAL;
        }

        int v0 = b64_decode_char((unsigned char)in[i]);
        int v1 = b64_decode_char((unsigned char)in[i + 1]);
        int v2 = pad2 ? 0 : b64_decode_char((unsigned char)in[i + 2]);
        int v3 = pad3 ? 0 : b64_decode_char((unsigned char)in[i + 3]);
        if (v0 < 0 || v1 < 0 || v2 < 0 || v3 < 0) {
            free(buf);
            return -EINVAL;
        }

        /* Enforce canonical zero padding bits */
        if (pad2 && (v1 & 0x0F) != 0) {
            free(buf);
            return -EINVAL;
        }
        if (pad3 && !pad2 && (v2 & 0x03) != 0) {
            free(buf);
            return -EINVAL;
        }

        uint32_t triple = ((uint32_t)v0 << 18) | ((uint32_t)v1 << 12) |
                          ((uint32_t)v2 << 6) | (uint32_t)v3;
        buf[o++] = (uint8_t)((triple >> 16) & 0xFF);
        if (!pad2) buf[o++] = (uint8_t)((triple >> 8) & 0xFF);
        if (!pad3) buf[o++] = (uint8_t)(triple & 0xFF);
    }
    buf[o] = '\0';

    *out_buf = buf;
    *out_len = o;
    return 0;
}

/* --------------------------------------------------------------------------
 * Dynamic JSON builder
 * -------------------------------------------------------------------------- */

void wp5_json_init(Wp5JsonBuf *buf) {
    memset(buf, 0, sizeof(*buf));
}

void wp5_json_free(Wp5JsonBuf *buf) {
    if (!buf) return;
    free(buf->data);
    memset(buf, 0, sizeof(*buf));
}

static bool json_reserve(Wp5JsonBuf *buf, size_t extra) {
    if (buf->oom) return false;
    if (extra > SIZE_MAX - buf->len - 1) {
        buf->oom = true;
        return false;
    }
    size_t needed = buf->len + extra + 1;
    if (needed <= buf->cap) {
        return true;
    }
    size_t new_cap = buf->cap ? buf->cap : 128;
    while (new_cap < needed) {
        if (new_cap > SIZE_MAX / 2) {
            new_cap = needed;
            break;
        }
        new_cap *= 2;
    }
    char *nd = (char *)realloc(buf->data, new_cap);
    if (!nd) {
        buf->oom = true;
        return false;
    }
    buf->data = nd;
    buf->cap = new_cap;
    return true;
}

bool wp5_json_append_raw(Wp5JsonBuf *buf, const char *raw, size_t len) {
    if (!json_reserve(buf, len)) return false;
    if (len > 0) {
        memcpy(buf->data + buf->len, raw, len);
        buf->len += len;
    }
    buf->data[buf->len] = '\0';
    return true;
}

bool wp5_json_append_cstr(Wp5JsonBuf *buf, const char *raw) {
    return wp5_json_append_raw(buf, raw, strlen(raw));
}

bool wp5_json_append_str_len(Wp5JsonBuf *buf, const char *str, size_t len) {
    if (!wp5_json_append_raw(buf, "\"", 1)) return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)str[i];
        switch (c) {
            case '"':  if (!wp5_json_append_raw(buf, "\\\"", 2)) return false; break;
            case '\\': if (!wp5_json_append_raw(buf, "\\\\", 2)) return false; break;
            case '\b': if (!wp5_json_append_raw(buf, "\\b", 2)) return false; break;
            case '\f': if (!wp5_json_append_raw(buf, "\\f", 2)) return false; break;
            case '\n': if (!wp5_json_append_raw(buf, "\\n", 2)) return false; break;
            case '\r': if (!wp5_json_append_raw(buf, "\\r", 2)) return false; break;
            case '\t': if (!wp5_json_append_raw(buf, "\\t", 2)) return false; break;
            default:
                if (c < 0x20) {
                    char esc[8];
                    int n = snprintf(esc, sizeof(esc), "\\u%04x", (unsigned int)c);
                    if (!wp5_json_append_raw(buf, esc, (size_t)n)) return false;
                } else {
                    char ch = (char)c;
                    if (!wp5_json_append_raw(buf, &ch, 1)) return false;
                }
                break;
        }
    }
    return wp5_json_append_raw(buf, "\"", 1);
}

bool wp5_json_append_str(Wp5JsonBuf *buf, const char *str) {
    if (!str) return wp5_json_append_null(buf);
    return wp5_json_append_str_len(buf, str, strlen(str));
}

bool wp5_json_append_int(Wp5JsonBuf *buf, int64_t val) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%lld", (long long)val);
    return n > 0 && wp5_json_append_raw(buf, tmp, (size_t)n);
}

bool wp5_json_append_double(Wp5JsonBuf *buf, double val, int precision) {
    if (!isfinite(val)) {
        return wp5_json_append_null(buf);
    }
    if (precision < 0) precision = 3;
    if (precision > 10) precision = 10;
    char tmp[64];
    int n = snprintf(tmp, sizeof(tmp), "%.*f", precision, val);
    return n > 0 && wp5_json_append_raw(buf, tmp, (size_t)n);
}

bool wp5_json_append_bool(Wp5JsonBuf *buf, bool val) {
    return val ? wp5_json_append_raw(buf, "true", 4) : wp5_json_append_raw(buf, "false", 5);
}

bool wp5_json_append_null(Wp5JsonBuf *buf) {
    return wp5_json_append_raw(buf, "null", 4);
}

/* --------------------------------------------------------------------------
 * Strict JSON validator & reader
 * -------------------------------------------------------------------------- */

static void skip_ws(const char *s, size_t len, size_t *pos) {
    while (*pos < len) {
        char c = s[*pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            (*pos)++;
        } else {
            break;
        }
    }
}

static bool skip_hex4(const char *s, size_t len, size_t *pos) {
    if (*pos + 4 > len) return false;
    for (int i = 0; i < 4; ++i) {
        if (!isxdigit((unsigned char)s[*pos + (size_t)i])) return false;
    }
    *pos += 4;
    return true;
}

static bool skip_string(const char *s, size_t len, size_t *pos) {
    if (*pos >= len || s[*pos] != '"') return false;
    (*pos)++;
    while (*pos < len) {
        unsigned char c = (unsigned char)s[(*pos)++];
        if (c == '"') return true;
        if (c < 0x20) return false;
        if (c == '\\') {
            if (*pos >= len) return false;
            char esc = s[(*pos)++];
            switch (esc) {
                case '"': case '\\': case '/': case 'b':
                case 'f': case 'n':  case 'r': case 't':
                    break;
                case 'u':
                    if (!skip_hex4(s, len, pos)) return false;
                    break;
                default:
                    return false;
            }
        }
    }
    return false;
}

static bool skip_number(const char *s, size_t len, size_t *pos) {
    size_t start = *pos;
    if (*pos < len && s[*pos] == '-') (*pos)++;
    if (*pos >= len) return false;
    if (s[*pos] == '0') {
        (*pos)++;
    } else if (s[*pos] >= '1' && s[*pos] <= '9') {
        while (*pos < len && s[*pos] >= '0' && s[*pos] <= '9') (*pos)++;
    } else {
        return false;
    }
    if (*pos < len && s[*pos] == '.') {
        (*pos)++;
        if (*pos >= len || s[*pos] < '0' || s[*pos] > '9') return false;
        while (*pos < len && s[*pos] >= '0' && s[*pos] <= '9') (*pos)++;
    }
    if (*pos < len && (s[*pos] == 'e' || s[*pos] == 'E')) {
        (*pos)++;
        if (*pos < len && (s[*pos] == '+' || s[*pos] == '-')) (*pos)++;
        if (*pos >= len || s[*pos] < '0' || s[*pos] > '9') return false;
        while (*pos < len && s[*pos] >= '0' && s[*pos] <= '9') (*pos)++;
    }
    return *pos > start;
}

static bool skip_value(const char *s, size_t len, size_t *pos, int depth) {
    if (depth > WP5_JSON_MAX_DEPTH) return false;
    skip_ws(s, len, pos);
    if (*pos >= len) return false;
    char c = s[*pos];
    if (c == '"') {
        return skip_string(s, len, pos);
    }
    if (c == '{') {
        (*pos)++;
        skip_ws(s, len, pos);
        if (*pos < len && s[*pos] == '}') {
            (*pos)++;
            return true;
        }
        while (true) {
            skip_ws(s, len, pos);
            if (!skip_string(s, len, pos)) return false;
            skip_ws(s, len, pos);
            if (*pos >= len || s[*pos] != ':') return false;
            (*pos)++;
            if (!skip_value(s, len, pos, depth + 1)) return false;
            skip_ws(s, len, pos);
            if (*pos >= len) return false;
            if (s[*pos] == '}') {
                (*pos)++;
                return true;
            }
            if (s[*pos] != ',') return false;
            (*pos)++;
        }
    }
    if (c == '[') {
        (*pos)++;
        skip_ws(s, len, pos);
        if (*pos < len && s[*pos] == ']') {
            (*pos)++;
            return true;
        }
        while (true) {
            if (!skip_value(s, len, pos, depth + 1)) return false;
            skip_ws(s, len, pos);
            if (*pos >= len) return false;
            if (s[*pos] == ']') {
                (*pos)++;
                return true;
            }
            if (s[*pos] != ',') return false;
            (*pos)++;
        }
    }
    if (c == 't') {
        if (*pos + 4 <= len && memcmp(s + *pos, "true", 4) == 0) {
            *pos += 4;
            return true;
        }
        return false;
    }
    if (c == 'f') {
        if (*pos + 5 <= len && memcmp(s + *pos, "false", 5) == 0) {
            *pos += 5;
            return true;
        }
        return false;
    }
    if (c == 'n') {
        if (*pos + 4 <= len && memcmp(s + *pos, "null", 4) == 0) {
            *pos += 4;
            return true;
        }
        return false;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        return skip_number(s, len, pos);
    }
    return false;
}

bool wp5_json_validate(const char *json, size_t len) {
    if (!json || len == 0) return false;
    size_t pos = 0;
    if (!skip_value(json, len, &pos, 0)) return false;
    skip_ws(json, len, &pos);
    return pos == len;
}

static void trim_ws(const char *s, size_t len, const char **out_s, size_t *out_len) {
    size_t a = 0, b = len;
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) b--;
    *out_s = s + a;
    *out_len = b - a;
}

bool wp5_json_is_null(const char *val, size_t val_len) {
    const char *s = NULL; size_t l = 0;
    trim_ws(val, val_len, &s, &l);
    return l == 4 && memcmp(s, "null", 4) == 0;
}

bool wp5_json_is_object(const char *val, size_t val_len) {
    const char *s = NULL; size_t l = 0;
    trim_ws(val, val_len, &s, &l);
    return l >= 2 && s[0] == '{' && s[l - 1] == '}';
}

bool wp5_json_is_array(const char *val, size_t val_len) {
    const char *s = NULL; size_t l = 0;
    trim_ws(val, val_len, &s, &l);
    return l >= 2 && s[0] == '[' && s[l - 1] == ']';
}

bool wp5_json_parse_string(const char *val, size_t val_len, char **out_str) {
    if (!val || !out_str) return false;
    *out_str = NULL;
    const char *s = NULL; size_t l = 0;
    trim_ws(val, val_len, &s, &l);
    if (l < 2 || s[0] != '"' || s[l - 1] != '"') return false;

    char *out = (char *)malloc(l + 1);
    if (!out) return false;
    size_t pos = 1, o = 0;
    while (pos < l - 1) {
        unsigned char c = (unsigned char)s[pos++];
        if (c < 0x20) { free(out); return false; }
        if (c == '\\') {
            if (pos >= l - 1) { free(out); return false; }
            char esc = s[pos++];
            switch (esc) {
                case '"':  out[o++] = '"';  break;
                case '\\': out[o++] = '\\'; break;
                case '/':  out[o++] = '/';  break;
                case 'b':  out[o++] = '\b'; break;
                case 'f':  out[o++] = '\f'; break;
                case 'n':  out[o++] = '\n'; break;
                case 'r':  out[o++] = '\r'; break;
                case 't':  out[o++] = '\t'; break;
                case 'u': {
                    if (pos + 4 > l - 1) { free(out); return false; }
                    unsigned int cp = 0;
                    for (int i = 0; i < 4; ++i) {
                        char hc = s[pos++];
                        unsigned int nib;
                        if (hc >= '0' && hc <= '9') nib = (unsigned int)(hc - '0');
                        else if (hc >= 'a' && hc <= 'f') nib = (unsigned int)(hc - 'a' + 10);
                        else if (hc >= 'A' && hc <= 'F') nib = (unsigned int)(hc - 'A' + 10);
                        else { free(out); return false; }
                        cp = (cp << 4) | nib;
                    }
                    if (cp < 0x80) {
                        out[o++] = (char)cp;
                    } else if (cp < 0x800) {
                        out[o++] = (char)(0xC0 | (cp >> 6));
                        out[o++] = (char)(0x80 | (cp & 0x3F));
                    } else {
                        out[o++] = (char)(0xE0 | (cp >> 12));
                        out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        out[o++] = (char)(0x80 | (cp & 0x3F));
                    }
                    break;
                }
                default:
                    free(out);
                    return false;
            }
        } else {
            out[o++] = (char)c;
        }
    }
    out[o] = '\0';
    *out_str = out;
    return true;
}

bool wp5_json_parse_int64(const char *val, size_t val_len, int64_t *out) {
    if (!val || !out) return false;
    const char *s = NULL; size_t l = 0;
    trim_ws(val, val_len, &s, &l);
    if (l == 0 || l >= 32) return false;
    char tmp[32];
    memcpy(tmp, s, l);
    tmp[l] = '\0';
    for (size_t i = 0; i < l; ++i) {
        if (i == 0 && tmp[i] == '-') continue;
        if (!isdigit((unsigned char)tmp[i])) return false;
    }
    errno = 0;
    char *end = NULL;
    long long v = strtoll(tmp, &end, 10);
    if (errno != 0 || end != tmp + l) return false;
    *out = (int64_t)v;
    return true;
}

bool wp5_json_parse_double(const char *val, size_t val_len, double *out) {
    if (!val || !out) return false;
    const char *s = NULL; size_t l = 0;
    trim_ws(val, val_len, &s, &l);
    size_t pos = 0;
    if (!skip_number(s, l, &pos) || pos != l || l >= 64) return false;
    char tmp[64];
    memcpy(tmp, s, l);
    tmp[l] = '\0';
    errno = 0;
    char *end = NULL;
    double v = strtod(tmp, &end);
    if (errno != 0 || end != tmp + l || !isfinite(v)) return false;
    *out = v;
    return true;
}

bool wp5_json_parse_bool(const char *val, size_t val_len, bool *out) {
    if (!val || !out) return false;
    const char *s = NULL; size_t l = 0;
    trim_ws(val, val_len, &s, &l);
    if (l == 4 && memcmp(s, "true", 4) == 0) {
        *out = true;
        return true;
    }
    if (l == 5 && memcmp(s, "false", 5) == 0) {
        *out = false;
        return true;
    }
    return false;
}

bool wp5_json_obj_get(const char *obj, size_t obj_len, const char *key,
                      const char **val_out, size_t *val_len_out) {
    if (!obj || !key || !val_out || !val_len_out) return false;
    const char *s = NULL; size_t l = 0;
    trim_ws(obj, obj_len, &s, &l);
    if (l < 2 || s[0] != '{' || s[l - 1] != '}') return false;

    size_t pos = 1;
    skip_ws(s, l - 1, &pos);
    if (pos >= l - 1) return false;

    while (pos < l - 1) {
        skip_ws(s, l - 1, &pos);
        size_t ks = pos;
        if (!skip_string(s, l - 1, &pos)) return false;
        size_t ke = pos;

        skip_ws(s, l - 1, &pos);
        if (pos >= l - 1 || s[pos] != ':') return false;
        pos++;
        skip_ws(s, l - 1, &pos);

        size_t vs = pos;
        if (!skip_value(s, l - 1, &pos, 0)) return false;
        size_t ve = pos;

        char *kstr = NULL;
        if (!wp5_json_parse_string(s + ks, ke - ks, &kstr)) return false;
        bool match = (strcmp(kstr, key) == 0);
        free(kstr);
        if (match) {
            *val_out = s + vs;
            *val_len_out = ve - vs;
            return true;
        }

        skip_ws(s, l - 1, &pos);
        if (pos >= l - 1) break;
        if (s[pos] != ',') return false;
        pos++;
    }
    return false;
}

bool wp5_json_array_next(const char *arr, size_t arr_len, size_t *cursor,
                         const char **elem_out, size_t *elem_len_out) {
    if (!arr || !cursor || !elem_out || !elem_len_out) return false;
    const char *s = NULL; size_t l = 0;
    trim_ws(arr, arr_len, &s, &l);
    if (l < 2 || s[0] != '[' || s[l - 1] != ']') return false;

    size_t pos = *cursor;
    if (pos == 0) pos = 1;
    skip_ws(s, l - 1, &pos);
    if (pos >= l - 1) return false;
    if (s[pos] == ',') {
        pos++;
        skip_ws(s, l - 1, &pos);
    }
    size_t es = pos;
    if (!skip_value(s, l - 1, &pos, 0)) return false;
    *elem_out = s + es;
    *elem_len_out = pos - es;
    *cursor = pos;
    return true;
}

/* --------------------------------------------------------------------------
 * Bounded NDJSON framing
 * -------------------------------------------------------------------------- */

static uint64_t proto_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static ssize_t write_chunk(int fd, const char *buf, size_t len) {
    while (true) {
        ssize_t n = send(fd, buf, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == ENOTSOCK) {
            do {
                n = write(fd, buf, len);
            } while (n < 0 && errno == EINTR);
        }
        return n;
    }
}

static int write_all_deadline(int fd, const char *buf, size_t len, uint64_t deadline_ms) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write_chunk(fd, buf + off, len - off);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n == 0) {
            return -EIO;
        }
        int e = errno;
        if (e == EAGAIN || e == EWOULDBLOCK) {
            uint64_t now = proto_mono_ms();
            if (now >= deadline_ms) {
                return -ETIMEDOUT;
            }
            uint64_t diff = deadline_ms - now;
            int rem = (diff > (uint64_t)INT_MAX) ? INT_MAX : (int)diff;
            struct pollfd pfd = {.fd = fd, .events = POLLOUT, .revents = 0};
            int prc = poll(&pfd, 1, rem);
            if (prc < 0) {
                if (errno == EINTR) continue;
                return -errno;
            }
            if (prc == 0) {
                return -ETIMEDOUT;
            }
            if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) &&
                !(pfd.revents & POLLOUT)) {
                return -EPIPE;
            }
            continue;
        }
        return -e;
    }
    return 0;
}

int wp5_proto_write_line(int fd, const char *json, size_t len) {
    if (fd < 0 || (!json && len > 0)) return -EINVAL;
    uint64_t deadline_ms = proto_mono_ms() + WP5_PROTO_WRITE_TIMEOUT_MS;
    int rc = write_all_deadline(fd, json, len, deadline_ms);
    if (rc != 0) return rc;
    return write_all_deadline(fd, "\n", 1, deadline_ms);
}

static bool read_buf_reserve(char **buf, size_t *cap, size_t needed, size_t max_cap) {
    if (needed <= *cap) return true;
    size_t new_cap = *cap ? *cap : 512;
    while (new_cap < needed) {
        if (new_cap > max_cap / 2) {
            new_cap = max_cap;
            break;
        }
        new_cap *= 2;
    }
    if (new_cap < needed) new_cap = needed;
    char *nb = (char *)realloc(*buf, new_cap);
    if (!nb) return false;
    *buf = nb;
    *cap = new_cap;
    return true;
}

static int read_line_byte_fallback(int fd, char **buf, size_t *cap, size_t *len,
                                   char **out_line, size_t *out_len, size_t max_bytes) {
    while (true) {
        char ch = 0;
        ssize_t n;
        do {
            n = read(fd, &ch, 1);
        } while (n < 0 && errno == EINTR);

        if (n < 0) {
            int e = errno;
            free(*buf);
            *buf = NULL;
            return (e == EAGAIN || e == EWOULDBLOCK) ? -ETIMEDOUT : -e;
        }
        if (n == 0) {
            if (*len == 0) {
                free(*buf);
                *buf = NULL;
                return 1; /* Clean EOF */
            }
            (*buf)[*len] = '\0';
            *out_line = *buf;
            *out_len = *len;
            return 0;
        }
        if (ch == '\n') {
            (*buf)[*len] = '\0';
            *out_line = *buf;
            *out_len = *len;
            return 0;
        }
        if (*len >= max_bytes) {
            free(*buf);
            *buf = NULL;
            return -EMSGSIZE;
        }
        if (!read_buf_reserve(buf, cap, *len + 2, max_bytes + 1)) {
            free(*buf);
            *buf = NULL;
            return -ENOMEM;
        }
        (*buf)[(*len)++] = ch;
    }
}

static int recv_exact(int fd, char *dst, size_t count) {
    size_t got = 0;
    while (got < count) {
        ssize_t n;
        do {
            n = recv(fd, dst + got, count - got, 0);
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
            int e = errno;
            return (e == EAGAIN || e == EWOULDBLOCK) ? -ETIMEDOUT : -e;
        }
        if (n == 0) {
            return -EIO;
        }
        got += (size_t)n;
    }
    return 0;
}

int wp5_proto_read_line(int fd, char **out_line, size_t *out_len, size_t max_bytes) {
    if (fd < 0 || !out_line || !out_len || max_bytes == 0) return -EINVAL;
    *out_line = NULL;
    *out_len = 0;

    size_t max_cap = (max_bytes < SIZE_MAX) ? max_bytes + 1 : SIZE_MAX;
    size_t cap = max_bytes < 512 ? max_cap : 512;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) return -ENOMEM;

    char tmp[4096];
    while (true) {
        ssize_t n;
        do {
            n = recv(fd, tmp, sizeof(tmp), MSG_PEEK);
        } while (n < 0 && errno == EINTR);

        if (n < 0) {
            int e = errno;
            if (e == ENOTSOCK) {
                return read_line_byte_fallback(fd, &buf, &cap, &len, out_line, out_len, max_bytes);
            }
            free(buf);
            return (e == EAGAIN || e == EWOULDBLOCK) ? -ETIMEDOUT : -e;
        }
        if (n == 0) {
            if (len == 0) {
                free(buf);
                return 1; /* Clean EOF */
            }
            buf[len] = '\0';
            *out_line = buf;
            *out_len = len;
            return 0;
        }

        const char *nl = (const char *)memchr(tmp, '\n', (size_t)n);
        if (nl != NULL) {
            size_t nl_idx = (size_t)(nl - tmp);
            if (nl_idx > max_bytes - len) {
                free(buf);
                return -EMSGSIZE;
            }
            if (!read_buf_reserve(&buf, &cap, len + nl_idx + 1, max_cap)) {
                free(buf);
                return -ENOMEM;
            }
            int drc = recv_exact(fd, tmp, nl_idx + 1);
            if (drc != 0) {
                free(buf);
                return drc;
            }
            if (nl_idx > 0) {
                memcpy(buf + len, tmp, nl_idx);
                len += nl_idx;
            }
            buf[len] = '\0';
            *out_line = buf;
            *out_len = len;
            return 0;
        }

        size_t chunk = (size_t)n;
        if (chunk > max_bytes - len) {
            free(buf);
            return -EMSGSIZE;
        }
        if (!read_buf_reserve(&buf, &cap, len + chunk + 1, max_cap)) {
            free(buf);
            return -ENOMEM;
        }
        int drc = recv_exact(fd, tmp, chunk);
        if (drc != 0) {
            free(buf);
            return drc;
        }
        memcpy(buf + len, tmp, chunk);
        len += chunk;
    }
}

/* --------------------------------------------------------------------------
 * Central RPC method table & error helpers
 * -------------------------------------------------------------------------- */

static const Wp5RpcMethodSpec g_methods[] = {
    /* Read-only */
    {"daemon.ping",       false},
    {"status.get",        false},
    {"rtc.get",           false},
    {"alarm.get",         false},
    {"config.get",        false},
    {"dst.get",           false},
    {"schedule.list",     false},
    {"schedule.download", false},
    {"log.download",      false},
    {"log.live",          false},
    {"log.tail",          false},
    {"firmware.info",     false},
    /* Mutating */
    {"rtc.sync",          true},
    {"alarm.set",         true},
    {"alarm.clear",       true},
    {"config.set",        true},
    {"dst.set",           true},
    {"dst.disable",       true},
    {"schedule.upload",   true},
    {"schedule.activate", true},
    {"schedule.delete",   true},
    {"schedule.purge",    true},
    {"log.truncate",      true},
    {"admin.exec",        true},
    {"power.notify",      true},
    {"firmware.ota_begin",      true},
    {"firmware.ota_write_page", true},
    {"firmware.ota_verify",     true},
    {"firmware.ota_apply",      true},
    {"firmware.ota_commit",     true},
    {"firmware.ota_abort",      true},
};

static const size_t g_method_count = sizeof(g_methods) / sizeof(g_methods[0]);

size_t wp5_proto_method_count(void) {
    return g_method_count;
}

const Wp5RpcMethodSpec *wp5_proto_method_at(size_t idx) {
    return idx < g_method_count ? &g_methods[idx] : NULL;
}

const Wp5RpcMethodSpec *wp5_proto_find_method(const char *name) {
    if (!name || !*name) return NULL;
    for (size_t i = 0; i < g_method_count; ++i) {
        if (strcmp(g_methods[i].name, name) == 0) {
            return &g_methods[i];
        }
    }
    return NULL;
}

const char *wp5_proto_errno_code(int err) {
    if (err < 0) err = -err;
    switch (err) {
        case EINVAL:    return "EINVAL";
        case EACCES:
        case EPERM:     return "EACCES";
        case ENOENT:    return "ENOENT";
        case EBUSY:     return "EBUSY";
        case ENOTSUP:
        case ENOSYS:    return "ENOSYS";
        case EMSGSIZE:  return "EMSGSIZE";
        case ETIMEDOUT: return "ETIMEDOUT";
        default:        return "EIO";
    }
}

int wp5_proto_code_to_errno(const char *code) {
    if (!code) return EIO;
    if (strcmp(code, "EINVAL") == 0)    return EINVAL;
    if (strcmp(code, "EACCES") == 0)    return EACCES;
    if (strcmp(code, "ENOENT") == 0)    return ENOENT;
    if (strcmp(code, "EBUSY") == 0)     return EBUSY;
    if (strcmp(code, "ENOSYS") == 0)    return ENOSYS;
    if (strcmp(code, "EMSGSIZE") == 0)  return EMSGSIZE;
    if (strcmp(code, "ETIMEDOUT") == 0) return ETIMEDOUT;
    return EIO;
}

bool wp5_proto_build_error(Wp5JsonBuf *out, const char *id_raw, size_t id_len,
                           const char *code, const char *message) {
    wp5_json_append_cstr(out, "{\"id\":");
    if (id_raw && id_len > 0) {
        wp5_json_append_raw(out, id_raw, id_len);
    } else {
        wp5_json_append_null(out);
    }
    wp5_json_append_cstr(out, ",\"ok\":false,\"error\":{\"code\":");
    wp5_json_append_str(out, code ? code : "EIO");
    wp5_json_append_cstr(out, ",\"message\":");
    wp5_json_append_str(out, message ? message : "Unknown error");
    wp5_json_append_cstr(out, "}}");
    return !out->oom;
}
