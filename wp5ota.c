#include "wp5ota.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wp5lib.h"

#define WP5_OTA_MAX_RAW_FILE_BYTES (4u * 1024u * 1024u)
#define WP5_UF2_BLOCK_SIZE         512u
#define WP5_UF2_MAX_PAYLOAD        476u

static void set_err(char *errbuf, size_t errlen, const char *msg) {
    if (errbuf && errlen > 0) {
        snprintf(errbuf, errlen, "%s", msg ? msg : "unknown error");
    }
}

static inline uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

static inline uint32_t load_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           ((uint32_t)p[3]);
}

static inline void store_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v);
}

static inline uint32_t load_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline void store_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void store_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* --------------------------------------------------------------------------
 * FIPS 180-4 SHA-256
 * -------------------------------------------------------------------------- */

static const uint32_t g_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static void sha256_transform(uint32_t state[8], const uint8_t block[WP5_SHA256_BLOCK_SIZE]) {
    uint32_t w[64];
    for (size_t i = 0; i < 16u; ++i) {
        w[i] = load_be32(block + i * 4u);
    }
    for (size_t i = 16u; i < 64u; ++i) {
        uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
        uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];

    for (size_t i = 0; i < 64u; ++i) {
        uint32_t s1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + s1 + ch + g_sha256_k[i] + w[i];
        uint32_t s0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = s0 + maj;

        h = g; g = f; f = e; e = d + temp1;
        d = c; c = b; b = a; a = temp1 + temp2;
    }

    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

void wp5_sha256_init(Wp5Sha256Ctx *ctx) {
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
    ctx->bitcount = 0u;
    ctx->buffer_len = 0u;
}

void wp5_sha256_update(Wp5Sha256Ctx *ctx, const uint8_t *data, size_t len) {
    if (!ctx || !data || len == 0u) {
        return;
    }
    ctx->bitcount += (uint64_t)len * 8u;
    size_t offset = 0u;
    if (ctx->buffer_len > 0u) {
        size_t need = WP5_SHA256_BLOCK_SIZE - ctx->buffer_len;
        size_t take = (len < need) ? len : need;
        memcpy(ctx->buffer + ctx->buffer_len, data, take);
        ctx->buffer_len += take;
        offset += take;
        if (ctx->buffer_len == WP5_SHA256_BLOCK_SIZE) {
            sha256_transform(ctx->state, ctx->buffer);
            ctx->buffer_len = 0u;
        }
    }
    while (len - offset >= WP5_SHA256_BLOCK_SIZE) {
        sha256_transform(ctx->state, data + offset);
        offset += WP5_SHA256_BLOCK_SIZE;
    }
    if (offset < len) {
        size_t rem = len - offset;
        memcpy(ctx->buffer, data + offset, rem);
        ctx->buffer_len = rem;
    }
}

void wp5_sha256_final(Wp5Sha256Ctx *ctx, uint8_t digest[WP5_SHA256_DIGEST_SIZE]) {
    uint64_t total_bits = ctx->bitcount;
    ctx->buffer[ctx->buffer_len++] = 0x80u;
    if (ctx->buffer_len > 56u) {
        memset(ctx->buffer + ctx->buffer_len, 0, WP5_SHA256_BLOCK_SIZE - ctx->buffer_len);
        sha256_transform(ctx->state, ctx->buffer);
        ctx->buffer_len = 0u;
    }
    memset(ctx->buffer + ctx->buffer_len, 0, 56u - ctx->buffer_len);
    store_be32(ctx->buffer + 56u, (uint32_t)(total_bits >> 32));
    store_be32(ctx->buffer + 60u, (uint32_t)(total_bits));
    sha256_transform(ctx->state, ctx->buffer);
    for (size_t i = 0; i < 8u; ++i) {
        store_be32(digest + i * 4u, ctx->state[i]);
    }
}

void wp5_sha256_bytes(const uint8_t *data, size_t len, uint8_t digest[WP5_SHA256_DIGEST_SIZE]) {
    Wp5Sha256Ctx ctx;
    wp5_sha256_init(&ctx);
    wp5_sha256_update(&ctx, data, len);
    wp5_sha256_final(&ctx, digest);
}

void wp5_sha256_to_hex(const uint8_t digest[WP5_SHA256_DIGEST_SIZE], char hex_out[65]) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < WP5_SHA256_DIGEST_SIZE; ++i) {
        hex_out[i * 2u] = hex[(digest[i] >> 4) & 0x0Fu];
        hex_out[i * 2u + 1u] = hex[digest[i] & 0x0Fu];
    }
    hex_out[64] = '\0';
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool wp5_sha256_from_hex(const char *hex, uint8_t digest_out[WP5_SHA256_DIGEST_SIZE]) {
    if (!hex || !digest_out) {
        return false;
    }
    for (size_t i = 0; i < WP5_SHA256_DIGEST_SIZE; ++i) {
        int hi = hex_nibble(hex[i * 2u]);
        int lo = hex_nibble(hex[i * 2u + 1u]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        digest_out[i] = (uint8_t)((hi << 4) | lo);
    }
    return hex[64] == '\0';
}

/* --------------------------------------------------------------------------
 * IEEE 802.3 CRC-32 (reflected polynomial 0xEDB88320)
 * -------------------------------------------------------------------------- */

static const uint32_t g_crc32_nibble[16] = {
    0x00000000u, 0x1db71064u, 0x3b6e20c8u, 0x26d930acu,
    0x76dc4190u, 0x6b6b51f4u, 0x4db26158u, 0x5005713cu,
    0xedb88320u, 0xf00f9344u, 0xd6d6a3e8u, 0xcb61b38cu,
    0x9b64c2b0u, 0x86d3d2d4u, 0xa00ae278u, 0xbdbdf21cu
};

uint32_t wp5_crc32_update(uint32_t crc, const uint8_t *data, size_t len) {
    if (!data) {
        return crc;
    }
    for (size_t i = 0; i < len; ++i) {
        uint8_t b = data[i];
        crc = (crc >> 4) ^ g_crc32_nibble[(crc ^ b) & 0x0Fu];
        crc = (crc >> 4) ^ g_crc32_nibble[(crc ^ (b >> 4)) & 0x0Fu];
    }
    return crc;
}

uint32_t wp5_crc32(const uint8_t *data, size_t len) {
    return ~wp5_crc32_update(0xFFFFFFFFu, data, len);
}

/* --------------------------------------------------------------------------
 * RP2350 image validation, product detection & UF2 extraction
 * -------------------------------------------------------------------------- */

static bool find_bytes(const uint8_t *haystack, size_t hay_len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0u || hay_len < nlen) {
        return false;
    }
    for (size_t i = 0; i + nlen <= hay_len; ++i) {
        if (haystack[i] == (uint8_t)needle[0] && memcmp(haystack + i, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

uint8_t wp5_ota_detect_product_id(const uint8_t *data, size_t size) {
    if (!data || size == 0u) {
        return 0u;
    }
    bool is_hat_plus = find_bytes(data, size, "Witty Pi 5 HAT+");
    bool is_mini = find_bytes(data, size, "Witty Pi 5 Mini");
    if (is_hat_plus && !is_mini) return FW_ID_WITTYPI_5;
    if (is_mini && !is_hat_plus) return FW_ID_WITTYPI_5_MINI;
    return 0u;
}

bool wp5_ota_validate_image_bytes(const uint8_t *data, size_t size,
                                  bool *is_tbyb_out, char *errbuf, size_t errlen) {
    if (!data) {
        set_err(errbuf, errlen, "Empty firmware image");
        return false;
    }
    if (size < WP5_OTA_MIN_IMAGE_SIZE) {
        set_err(errbuf, errlen, "Firmware image is too small (< 256 bytes)");
        return false;
    }
    if (size > WP5_OTA_MAX_IMAGE_SIZE) {
        set_err(errbuf, errlen, "Firmware image exceeds 988 KiB A/B slot limit");
        return false;
    }

    uint32_t initial_sp = load_le32(data);
    uint32_t reset_vec = load_le32(data + 4u);
    if (initial_sp < WP5_RP2350_SRAM_BASE || initial_sp > WP5_RP2350_SRAM_END || (initial_sp & 3u) != 0u) {
        set_err(errbuf, errlen, "Invalid Cortex-M33 initial stack pointer in vector table");
        return false;
    }
    if (reset_vec < WP5_XIP_BOOT_BASE || reset_vec >= WP5_XIP_BOOT_END || (reset_vec & 1u) == 0u) {
        set_err(errbuf, errlen, "Invalid Cortex-M33 reset vector in vector table");
        return false;
    }

    size_t scan_end = (size < WP5_OTA_PAGE_SIZE) ? size : WP5_OTA_PAGE_SIZE;
    for (size_t start = 0u; start + 16u <= scan_end; start += 4u) {
        if (load_le32(data + start) != WP5_PICOBIN_BLOCK_MARKER_START) {
            continue;
        }
        size_t pos = start + 4u;
        bool found_image_type = false;
        uint16_t image_type_bits = 0u;

        while (pos + 4u <= scan_end) {
            uint32_t w = load_le32(data + pos);
            uint8_t type = (uint8_t)(w & 0xFFu);
            if (type == WP5_PICOBIN_ITEM_2BS_LAST) {
                if (pos + 12u <= scan_end &&
                    load_le32(data + pos + 8u) == WP5_PICOBIN_BLOCK_MARKER_END &&
                    found_image_type) {
                    if (is_tbyb_out) {
                        *is_tbyb_out = ((image_type_bits & WP5_PICOBIN_EXE_TBYB_BITS) != 0u);
                    }
                    return true;
                }
                break;
            }
            uint32_t sz_words = ((type & 0x80u) != 0u)
                                    ? ((w >> 8) & 0xFFFFu)
                                    : ((w >> 8) & 0xFFu);
            if (sz_words == 0u || pos + (size_t)sz_words * 4u > scan_end) {
                break;
            }
            if (type == WP5_PICOBIN_ITEM_1BS_IMAGE_TYPE && sz_words == 1u) {
                found_image_type = true;
                image_type_bits = (uint16_t)(w >> 16);
            }
            pos += (size_t)sz_words * 4u;
        }
    }

    set_err(errbuf, errlen, "Missing valid RP2350 IMAGE_DEF block in first 4 KiB");
    return false;
}

static int extract_uf2_payload(const uint8_t *raw, size_t raw_size,
                               uint8_t **data_out, size_t *size_out,
                               char *errbuf, size_t errlen) {
    size_t num_blocks = raw_size / WP5_UF2_BLOCK_SIZE;
    uint8_t *out = NULL;
    size_t out_len = 0u;
    size_t out_cap = 0u;

    for (size_t i = 0; i < num_blocks; ++i) {
        const uint8_t *blk = raw + i * WP5_UF2_BLOCK_SIZE;
        uint32_t magic0 = load_le32(blk + 0u);
        uint32_t magic1 = load_le32(blk + 4u);
        uint32_t flags = load_le32(blk + 8u);
        uint32_t target_addr = load_le32(blk + 12u);
        uint32_t payload_size = load_le32(blk + 16u);
        uint32_t total_blocks = load_le32(blk + 24u);
        uint32_t family_id = load_le32(blk + 28u);
        uint32_t magic_end = load_le32(blk + 508u);

        if (magic0 != WP5_UF2_MAGIC_START0 || magic1 != WP5_UF2_MAGIC_START1 ||
            magic_end != WP5_UF2_MAGIC_END) {
            free(out);
            set_err(errbuf, errlen, "Corrupt UF2 block magic");
            return -EINVAL;
        }
        if ((flags & WP5_UF2_FLAG_FAMILY_ID_PRESENT) == 0u) {
            free(out);
            set_err(errbuf, errlen, "UF2 block missing RP2350 family ID flag");
            return -EINVAL;
        }
        if (payload_size == 0u || payload_size > WP5_UF2_MAX_PAYLOAD) {
            free(out);
            set_err(errbuf, errlen, "UF2 block has invalid payload size");
            return -EINVAL;
        }

        if (family_id == WP5_UF2_FAMILY_ABSOLUTE) {
            /* Skip the Pico SDK RP2350-E10 errata dummy block prepended to rp2350-arm-s UF2s. */
            if (target_addr == WP5_UF2_E10_ERRATA_ADDR && total_blocks == 2u) {
                continue;
            }
            free(out);
            set_err(errbuf, errlen,
                    "Absolute/factory/partition-table UF2s (family 0xE48BFF57) cannot be "
                    "installed over I2C OTA; flash them via USB BOOTSEL instead");
            return -EINVAL;
        }

        if (family_id != WP5_UF2_FAMILY_RP2350_ARM_S) {
            free(out);
            set_err(errbuf, errlen, "Unsupported UF2 family ID (expected rp2350-arm-s 0xE48BFF59)");
            return -EINVAL;
        }

        uint32_t expected_addr = WP5_XIP_BOOT_BASE + (uint32_t)out_len;
        if (target_addr != expected_addr) {
            free(out);
            set_err(errbuf, errlen, "UF2 payload addresses are not contiguous starting at 0x10000000");
            return -EINVAL;
        }
        if (out_len + payload_size > WP5_OTA_MAX_IMAGE_SIZE) {
            free(out);
            set_err(errbuf, errlen, "UF2 payload exceeds 988 KiB A/B slot limit");
            return -EMSGSIZE;
        }

        if (out_len + payload_size > out_cap) {
            size_t new_cap = out_cap ? out_cap * 2u : 65536u;
            if (new_cap < out_len + payload_size) {
                new_cap = out_len + payload_size;
            }
            if (new_cap > WP5_OTA_MAX_IMAGE_SIZE) {
                new_cap = WP5_OTA_MAX_IMAGE_SIZE;
            }
            uint8_t *tmp = (uint8_t *)realloc(out, new_cap);
            if (!tmp) {
                free(out);
                set_err(errbuf, errlen, "Out of memory extracting UF2 payload");
                return -ENOMEM;
            }
            out = tmp;
            out_cap = new_cap;
        }

        memcpy(out + out_len, blk + 32u, payload_size);
        out_len += payload_size;
    }

    if (!out || out_len == 0u) {
        free(out);
        set_err(errbuf, errlen, "UF2 file contains no rp2350-arm-s payload blocks");
        return -EINVAL;
    }

    *data_out = out;
    *size_out = out_len;
    return 0;
}

int wp5_ota_load_image(const char *path, Wp5OtaImage *out, char *errbuf, size_t errlen) {
    if (!path || !*path || !out) {
        set_err(errbuf, errlen, "Invalid image path");
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        if (errbuf && errlen > 0) {
            snprintf(errbuf, errlen, "Failed to open '%s': %s", path, strerror(errno));
        }
        return -errno;
    }

    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        set_err(errbuf, errlen, "Failed to seek firmware image");
        return -EIO;
    }
    long fsz = ftell(fp);
    if (fsz <= 0) {
        fclose(fp);
        set_err(errbuf, errlen, "Firmware image file is empty");
        return -EINVAL;
    }
    if ((size_t)fsz > WP5_OTA_MAX_RAW_FILE_BYTES) {
        fclose(fp);
        set_err(errbuf, errlen, "Firmware image file exceeds maximum allowed size (4 MiB)");
        return -EMSGSIZE;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        set_err(errbuf, errlen, "Failed to rewind firmware image");
        return -EIO;
    }

    size_t raw_size = (size_t)fsz;
    uint8_t *raw = (uint8_t *)malloc(raw_size);
    if (!raw) {
        fclose(fp);
        set_err(errbuf, errlen, "Out of memory reading firmware image");
        return -ENOMEM;
    }
    if (fread(raw, 1u, raw_size, fp) != raw_size) {
        free(raw);
        fclose(fp);
        set_err(errbuf, errlen, "Failed to read firmware image");
        return -EIO;
    }
    fclose(fp);

    bool looks_uf2 = (raw_size >= WP5_UF2_BLOCK_SIZE &&
                      (raw_size % WP5_UF2_BLOCK_SIZE) == 0u &&
                      load_le32(raw) == WP5_UF2_MAGIC_START0 &&
                      load_le32(raw + 4u) == WP5_UF2_MAGIC_START1);

    uint8_t *img_data = NULL;
    size_t img_size = 0u;

    if (looks_uf2) {
        int rc = extract_uf2_payload(raw, raw_size, &img_data, &img_size, errbuf, errlen);
        free(raw);
        if (rc != 0) {
            return rc;
        }
    } else {
        img_data = raw;
        img_size = raw_size;
    }

    bool is_tbyb = false;
    if (!wp5_ota_validate_image_bytes(img_data, img_size, &is_tbyb, errbuf, errlen)) {
        free(img_data);
        return -EINVAL;
    }

    out->data = img_data;
    out->size = img_size;
    out->is_uf2 = looks_uf2;
    out->is_tbyb = is_tbyb;
    out->detected_product_id = wp5_ota_detect_product_id(img_data, img_size);
    wp5_sha256_bytes(img_data, img_size, out->sha256);
    wp5_sha256_to_hex(out->sha256, out->sha256_hex);
    return 0;
}

void wp5_ota_free_image(Wp5OtaImage *img) {
    if (!img) {
        return;
    }
    free(img->data);
    memset(img, 0, sizeof(*img));
}

void wp5_ota_build_begin_frame(uint8_t out[WP5_OTA_BEGIN_FRAME_SIZE],
                               uint8_t product_id, uint16_t flags,
                               uint32_t image_size,
                               const uint8_t sha256[WP5_SHA256_DIGEST_SIZE]) {
    memcpy(out, "WOTA", 4u);
    out[4] = WP5_OTA_PROTO_VERSION;
    out[5] = product_id;
    store_le16(out + 6u, flags);
    store_le32(out + 8u, image_size);
    memcpy(out + 12u, sha256, WP5_SHA256_DIGEST_SIZE);
    uint32_t crc = wp5_crc32(out, WP5_OTA_BEGIN_FRAME_SIZE - 4u);
    store_le32(out + WP5_OTA_BEGIN_FRAME_SIZE - 4u, crc);
}

int wp5_ota_build_page_frame(uint8_t *out, size_t out_cap,
                             uint16_t page_index, const uint8_t *data,
                             uint16_t payload_len, size_t *out_len) {
    if (!out || !data || payload_len == 0u || payload_len > WP5_OTA_PAGE_SIZE) {
        return -EINVAL;
    }
    size_t needed = (size_t)payload_len + 8u;
    if (out_cap < needed) {
        return -EMSGSIZE;
    }
    store_le16(out, page_index);
    store_le16(out + 2u, payload_len);
    memcpy(out + 4u, data, payload_len);
    uint32_t crc = wp5_crc32(out, (size_t)payload_len + 4u);
    store_le32(out + 4u + payload_len, crc);
    if (out_len) {
        *out_len = needed;
    }
    return 0;
}
