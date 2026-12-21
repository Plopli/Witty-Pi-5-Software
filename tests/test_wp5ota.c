#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "wp5lib.h"
#include "wp5ota.h"

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t get_le16(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void write_temp_file(const char *path, const uint8_t *data, size_t len) {
    FILE *fp = fopen(path, "wb");
    assert(fp != NULL);
    assert(fwrite(data, 1u, len, fp) == len);
    fclose(fp);
}

static void build_synthetic_bin(uint8_t *buf, size_t size, bool with_image_def,
                                bool tbyb, const char *product_str) {
    for (size_t i = 0; i < size; ++i) {
        buf[i] = (uint8_t)((i * 29u + 7u) & 0xFFu);
    }
    put_le32(buf + 0u, 0x20082000u);
    put_le32(buf + 4u, 0x1000015Du);
    if (with_image_def) {
        uint16_t bits = tbyb ? 0x9021u : 0x1021u;
        size_t off = 0x138u;
        put_le32(buf + off + 0u, WP5_PICOBIN_BLOCK_MARKER_START);
        put_le32(buf + off + 4u, ((uint32_t)bits << 16) | (1u << 8) | WP5_PICOBIN_ITEM_1BS_IMAGE_TYPE);
        put_le32(buf + off + 8u, (1u << 8) | WP5_PICOBIN_ITEM_2BS_LAST);
        put_le32(buf + off + 12u, 0x0002B514u);
        put_le32(buf + off + 16u, WP5_PICOBIN_BLOCK_MARKER_END);
    }
    if (product_str) {
        memcpy(buf + 0x180u, product_str, strlen(product_str) + 1u);
    }
}

static size_t build_uf2(uint8_t *out, const uint8_t *payload, size_t payload_len,
                        uint32_t family_id, uint32_t base_addr,
                        bool include_e10_errata, bool break_contig) {
    size_t pos = 0u;
    size_t payload_blocks = (payload_len + 255u) / 256u;

    if (include_e10_errata) {
        uint8_t *b = out + pos;
        memset(b, 0, 512u);
        put_le32(b + 0u, WP5_UF2_MAGIC_START0);
        put_le32(b + 4u, WP5_UF2_MAGIC_START1);
        put_le32(b + 8u, 0x0000A000u);
        put_le32(b + 12u, WP5_UF2_E10_ERRATA_ADDR);
        put_le32(b + 16u, 256u);
        put_le32(b + 20u, 0u);
        put_le32(b + 24u, 2u);
        put_le32(b + 28u, WP5_UF2_FAMILY_ABSOLUTE);
        put_le32(b + 508u, WP5_UF2_MAGIC_END);
        pos += 512u;
    }

    for (size_t i = 0; i < payload_blocks; ++i) {
        uint8_t *b = out + pos;
        memset(b, 0, 512u);
        size_t off = i * 256u;
        size_t take = (payload_len - off < 256u) ? (payload_len - off) : 256u;
        uint32_t addr = base_addr + (uint32_t)off;
        if (break_contig && i == 1u) {
            addr += 256u;
        }
        put_le32(b + 0u, WP5_UF2_MAGIC_START0);
        put_le32(b + 4u, WP5_UF2_MAGIC_START1);
        put_le32(b + 8u, WP5_UF2_FLAG_FAMILY_ID_PRESENT);
        put_le32(b + 12u, addr);
        put_le32(b + 16u, (uint32_t)take);
        put_le32(b + 20u, (uint32_t)i);
        put_le32(b + 24u, (uint32_t)payload_blocks);
        put_le32(b + 28u, family_id);
        memcpy(b + 32u, payload + off, take);
        put_le32(b + 508u, WP5_UF2_MAGIC_END);
        pos += 512u;
    }
    return pos;
}

static void test_crypto_vectors(void) {
    uint8_t d[WP5_SHA256_DIGEST_SIZE];
    char hex[65];

    wp5_sha256_bytes(NULL, 0u, d);
    wp5_sha256_to_hex(d, hex);
    assert(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);

    wp5_sha256_bytes((const uint8_t *)"abc", 3u, d);
    wp5_sha256_to_hex(d, hex);
    assert(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);

    const char *m56 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    wp5_sha256_bytes((const uint8_t *)m56, 56u, d);
    wp5_sha256_to_hex(d, hex);
    assert(strcmp(hex, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1") == 0);

    const char *m112 =
        "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmno"
        "ijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu";
    wp5_sha256_bytes((const uint8_t *)m112, 112u, d);
    wp5_sha256_to_hex(d, hex);
    assert(strcmp(hex, "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1") == 0);

    uint8_t roundtrip[WP5_SHA256_DIGEST_SIZE];
    assert(wp5_sha256_from_hex(hex, roundtrip));
    assert(memcmp(d, roundtrip, WP5_SHA256_DIGEST_SIZE) == 0);
    assert(!wp5_sha256_from_hex("short", roundtrip));
    hex[0] = 'z';
    assert(!wp5_sha256_from_hex(hex, roundtrip));

    assert(wp5_crc32((const uint8_t *)"123456789", 9u) == 0xCBF43926u);
    assert(wp5_crc32((const uint8_t *)"", 0u) == 0x00000000u);
}

static void test_image_loader_bin_and_uf2(void) {
    char path[64] = "/tmp/wp5ota_img_XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);

    uint8_t bin[1024];
    uint8_t uf2[16 * 512];
    Wp5OtaImage img;
    char err[256];

    /* Valid TBYB HAT+ .bin */
    build_synthetic_bin(bin, sizeof(bin), true, true, "Witty Pi 5 HAT+ (Firmware: V1.8)");
    write_temp_file(path, bin, sizeof(bin));
    assert(wp5_ota_load_image(path, &img, err, sizeof(err)) == 0);
    assert(!img.is_uf2 && img.is_tbyb && img.detected_product_id == FW_ID_WITTYPI_5);
    assert(img.size == sizeof(bin));
    wp5_ota_free_image(&img);

    /* Non-TBYB Mini .bin */
    build_synthetic_bin(bin, sizeof(bin), true, false, "Witty Pi 5 Mini (Firmware: V1.8)");
    write_temp_file(path, bin, sizeof(bin));
    assert(wp5_ota_load_image(path, &img, err, sizeof(err)) == 0);
    assert(!img.is_uf2 && !img.is_tbyb && img.detected_product_id == FW_ID_WITTYPI_5_MINI);
    wp5_ota_free_image(&img);

    /* Corrupt reset vector rejected */
    build_synthetic_bin(bin, sizeof(bin), true, true, NULL);
    put_le32(bin + 4u, 0x1000015Cu);
    write_temp_file(path, bin, sizeof(bin));
    assert(wp5_ota_load_image(path, &img, err, sizeof(err)) == -EINVAL);

    /* Missing IMAGE_DEF rejected */
    build_synthetic_bin(bin, sizeof(bin), false, false, NULL);
    write_temp_file(path, bin, sizeof(bin));
    assert(wp5_ota_load_image(path, &img, err, sizeof(err)) == -EINVAL);

    /* Truncated file (< 256 B) rejected */
    write_temp_file(path, bin, 128u);
    assert(wp5_ota_load_image(path, &img, err, sizeof(err)) == -EINVAL);

    /* Valid rp2350-arm-s .uf2 (with RP2350-E10 dummy block skipped cleanly) */
    build_synthetic_bin(bin, sizeof(bin), true, true, "Witty Pi 5 HAT+");
    size_t ulen = build_uf2(uf2, bin, sizeof(bin), WP5_UF2_FAMILY_RP2350_ARM_S,
                            WP5_XIP_BOOT_BASE, true, false);
    write_temp_file(path, uf2, ulen);
    assert(wp5_ota_load_image(path, &img, err, sizeof(err)) == 0);
    assert(img.is_uf2 && img.is_tbyb && img.detected_product_id == FW_ID_WITTYPI_5);
    assert(img.size == sizeof(bin) && memcmp(img.data, bin, sizeof(bin)) == 0);
    wp5_ota_free_image(&img);

    /* Absolute factory UF2 rejected with BOOTSEL guidance */
    ulen = build_uf2(uf2, bin, sizeof(bin), WP5_UF2_FAMILY_ABSOLUTE,
                     WP5_XIP_BOOT_BASE, false, false);
    write_temp_file(path, uf2, ulen);
    assert(wp5_ota_load_image(path, &img, err, sizeof(err)) == -EINVAL);
    assert(strstr(err, "BOOTSEL") != NULL);

    /* Non-contiguous UF2 rejected */
    ulen = build_uf2(uf2, bin, sizeof(bin), WP5_UF2_FAMILY_RP2350_ARM_S,
                     WP5_XIP_BOOT_BASE, false, true);
    write_temp_file(path, uf2, ulen);
    assert(wp5_ota_load_image(path, &img, err, sizeof(err)) == -EINVAL);

    unlink(path);
}

static void test_frame_builders(void) {
    uint8_t sha[WP5_SHA256_DIGEST_SIZE];
    for (size_t i = 0; i < sizeof(sha); ++i) sha[i] = (uint8_t)(i + 1u);

    uint8_t begin[WP5_OTA_BEGIN_FRAME_SIZE];
    wp5_ota_build_begin_frame(begin, FW_ID_WITTYPI_5, WP5_OTA_FLAG_REQUIRE_TBYB, 0x0002CB00u, sha);
    assert(memcmp(begin, "WOTA", 4u) == 0);
    assert(begin[4] == WP5_OTA_PROTO_VERSION);
    assert(begin[5] == FW_ID_WITTYPI_5);
    assert(get_le16(begin + 6u) == WP5_OTA_FLAG_REQUIRE_TBYB);
    assert(get_le32(begin + 8u) == 0x0002CB00u);
    assert(memcmp(begin + 12u, sha, WP5_SHA256_DIGEST_SIZE) == 0);
    assert(get_le32(begin + 44u) == wp5_crc32(begin, 44u));

    uint8_t payload[12] = {0x00, '<', '>', '|', 0xFF, 1, 2, 3, 4, 5, 6, 7};
    uint8_t frame[WP5_OTA_PAGE_FRAME_MAX_SIZE];
    size_t flen = 0u;
    assert(wp5_ota_build_page_frame(frame, sizeof(frame), 0x003Cu, payload, sizeof(payload), &flen) == 0);
    assert(flen == sizeof(payload) + 8u);
    assert(get_le16(frame) == 0x003Cu);
    assert(get_le16(frame + 2u) == sizeof(payload));
    assert(memcmp(frame + 4u, payload, sizeof(payload)) == 0);
    assert(get_le32(frame + 4u + sizeof(payload)) == wp5_crc32(frame, 4u + sizeof(payload)));
    assert(wp5_ota_build_page_frame(frame, 8u, 0u, payload, sizeof(payload), &flen) == -EMSGSIZE);
}

int main(void) {
    test_crypto_vectors();
    test_image_loader_bin_and_uf2();
    test_frame_builders();
    puts("All wp5ota unit tests passed");
    return 0;
}
