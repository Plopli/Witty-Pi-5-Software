#ifndef WP5OTA_H
#define WP5OTA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WP5_SHA256_DIGEST_SIZE          32u
#define WP5_SHA256_BLOCK_SIZE           64u

#define WP5_OTA_PAGE_SIZE               4096u
#define WP5_OTA_MIN_IMAGE_SIZE          256u
#define WP5_OTA_MAX_IMAGE_SIZE          1011712u  /* 988 KiB (0x0F7000) */
#define WP5_OTA_BEGIN_FRAME_SIZE        48u
#define WP5_OTA_PAGE_FRAME_MAX_SIZE     (4u + WP5_OTA_PAGE_SIZE + 4u)
#define WP5_OTA_PROTO_VERSION           1u
#define WP5_OTA_FLAG_REQUIRE_TBYB       0x0001u

#define WP5_UF2_MAGIC_START0            0x0A324655u
#define WP5_UF2_MAGIC_START1            0x9E5D5157u
#define WP5_UF2_MAGIC_END               0x0AB16F30u
#define WP5_UF2_FLAG_FAMILY_ID_PRESENT  0x00002000u
#define WP5_UF2_FAMILY_ABSOLUTE         0xE48BFF57u
#define WP5_UF2_FAMILY_RP2350_ARM_S     0xE48BFF59u
#define WP5_UF2_E10_ERRATA_ADDR         0x10FFFF00u

#define WP5_PICOBIN_BLOCK_MARKER_START  0xFFFFDED3u
#define WP5_PICOBIN_BLOCK_MARKER_END    0xAB123579u
#define WP5_PICOBIN_ITEM_1BS_IMAGE_TYPE 0x42u
#define WP5_PICOBIN_ITEM_2BS_LAST       0xFFu
#define WP5_PICOBIN_EXE_TBYB_BITS       0x8000u

#define WP5_XIP_BOOT_BASE               0x10000000u
#define WP5_XIP_BOOT_END                0x11000000u
#define WP5_RP2350_SRAM_BASE            0x20000000u
#define WP5_RP2350_SRAM_END             0x20082000u

typedef struct {
    uint32_t state[8];
    uint64_t bitcount;
    uint8_t buffer[WP5_SHA256_BLOCK_SIZE];
    size_t buffer_len;
} Wp5Sha256Ctx;

typedef struct {
    uint8_t *data;
    size_t size;
    bool is_uf2;
    bool is_tbyb;
    uint8_t detected_product_id;  /* FW_ID_WITTYPI_5, FW_ID_WITTYPI_5_MINI, or 0 if ambiguous */
    uint8_t sha256[WP5_SHA256_DIGEST_SIZE];
    char sha256_hex[65];
} Wp5OtaImage;

void wp5_sha256_init(Wp5Sha256Ctx *ctx);
void wp5_sha256_update(Wp5Sha256Ctx *ctx, const uint8_t *data, size_t len);
void wp5_sha256_final(Wp5Sha256Ctx *ctx, uint8_t digest[WP5_SHA256_DIGEST_SIZE]);
void wp5_sha256_bytes(const uint8_t *data, size_t len, uint8_t digest[WP5_SHA256_DIGEST_SIZE]);
void wp5_sha256_to_hex(const uint8_t digest[WP5_SHA256_DIGEST_SIZE], char hex_out[65]);
bool wp5_sha256_from_hex(const char *hex, uint8_t digest_out[WP5_SHA256_DIGEST_SIZE]);

uint32_t wp5_crc32_update(uint32_t crc, const uint8_t *data, size_t len);
uint32_t wp5_crc32(const uint8_t *data, size_t len);

/**
 * Validate a flat RP2350 image header (vector table + IMAGE_DEF) and extract TBYB flag.
 */
bool wp5_ota_validate_image_bytes(const uint8_t *data, size_t size,
                                  bool *is_tbyb_out, char *errbuf, size_t errlen);

/**
 * Detect embedded firmware product string ("Witty Pi 5 HAT+" -> 0x51,
 * "Witty Pi 5 Mini" -> 0x52). Returns 0 if absent or ambiguous.
 */
uint8_t wp5_ota_detect_product_id(const uint8_t *data, size_t size);

/**
 * Load and validate a .bin or .uf2 RP2350 OTA image from disk.
 * Returns 0 on success, negative errno on error (with errbuf populated).
 */
int wp5_ota_load_image(const char *path, Wp5OtaImage *out, char *errbuf, size_t errlen);
void wp5_ota_free_image(Wp5OtaImage *img);

/**
 * Build the 48-byte binary OTA_BEGIN frame matching firmware src/ota.c.
 */
void wp5_ota_build_begin_frame(uint8_t out[WP5_OTA_BEGIN_FRAME_SIZE],
                               uint8_t product_id, uint16_t flags,
                               uint32_t image_size,
                               const uint8_t sha256[WP5_SHA256_DIGEST_SIZE]);

/**
 * Build an OTA_WRITE_PAGE binary frame: [page_index:u16 LE][len:u16 LE][data...][crc32:u32 LE].
 */
int wp5_ota_build_page_frame(uint8_t *out, size_t out_cap,
                             uint16_t page_index, const uint8_t *data,
                             uint16_t payload_len, size_t *out_len);

#endif /* WP5OTA_H */
