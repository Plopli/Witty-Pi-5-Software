#define _GNU_SOURCE
#include "tests/mock_wp5.h"
#include "wp5ota.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

static void write_crc_hex(uint8_t crc, uint8_t out[2]) {
    static const char hex[] = "0123456789ABCDEF";
    out[0] = (uint8_t)hex[(crc >> 4) & 0x0F];
    out[1] = (uint8_t)hex[crc & 0x0F];
}

static int parse_hex_nibble(uint8_t ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    return -1;
}

static bool parse_and_verify_upload_crc(const uint8_t *buf, size_t len,
                                        size_t *first_delim, size_t *last_delim) {
    if (len < 6 || buf[0] != PACKET_BEGIN || buf[len - 1] != PACKET_END) {
        return false;
    }
    int first = -1;
    int last = -1;
    for (size_t i = 1; i + 1 < len; ++i) {
        if (buf[i] == PACKET_DELIMITER) {
            if (first < 0) first = (int)i;
            last = (int)i;
        }
    }
    if (first < 2 || last < first || (size_t)(last + 3) != len - 1) {
        return false;
    }
    int hi = parse_hex_nibble(buf[last + 1]);
    int lo = parse_hex_nibble(buf[last + 2]);
    if (hi < 0 || lo < 0) {
        return false;
    }
    uint8_t expected = (uint8_t)((hi << 4) | lo);
    uint8_t actual = calculate_crc8(buf, (size_t)(last + 1));
    if (expected != actual) {
        return false;
    }
    if (first_delim) *first_delim = (size_t)first;
    if (last_delim) *last_delim = (size_t)last;
    return true;
}

static int find_file_index_in_dir(const MockWp5 *m, uint8_t dir, const char *name) {
    for (int i = 0; i < MOCK_WP5_MAX_FILES; ++i) {
        if (m->files[i].used && m->files[i].dir == dir && strcmp(m->files[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static int find_file_index(const MockWp5 *m, const char *name) {
    return find_file_index_in_dir(m, DIRECTORY_SCHEDULE, name);
}

static void prepare_download_chunk(MockWp5 *m) {
    static const char hex[] = "0123456789ABCDEF";
    size_t chunk_len = 0;
    const uint8_t *src = NULL;
    m->active_dl_chunk_start_offset = m->active_dl_offset;

    if (m->active_dl_is_ota_info) {
        if (m->active_dl_offset < m->ota_info_json_len) {
            size_t rem = m->ota_info_json_len - m->active_dl_offset;
            size_t max_c = m->download_chunk_size ? m->download_chunk_size : 64;
            if (max_c > MOCK_WP5_MAX_FILE_SIZE) max_c = MOCK_WP5_MAX_FILE_SIZE;
            chunk_len = rem < max_c ? rem : max_c;
            src = (const uint8_t *)m->ota_info_json + m->active_dl_offset;
            m->active_dl_offset += chunk_len;
        } else {
            m->active_dl_eof_sent = true;
        }
    } else if (m->active_dl_is_ram) {
        if (m->active_dl_offset < m->ram_log_len) {
            size_t rem = m->ram_log_len - m->active_dl_offset;
            size_t max_c = m->download_chunk_size ? m->download_chunk_size : 64;
            if (max_c > MOCK_WP5_MAX_FILE_SIZE) max_c = MOCK_WP5_MAX_FILE_SIZE;
            chunk_len = rem < max_c ? rem : max_c;
            src = m->ram_log + m->active_dl_offset;
            m->active_dl_offset += chunk_len;
        } else {
            m->active_dl_eof_sent = true;
        }
    } else if (m->active_dl_file_idx >= 0 && m->active_dl_file_idx < MOCK_WP5_MAX_FILES &&
               m->files[m->active_dl_file_idx].used) {
        const MockWp5File *f = &m->files[m->active_dl_file_idx];
        if (m->active_dl_offset < f->size) {
            size_t rem = f->size - m->active_dl_offset;
            size_t max_c = m->download_chunk_size ? m->download_chunk_size : 64;
            if (max_c > MOCK_WP5_MAX_FILE_SIZE) max_c = MOCK_WP5_MAX_FILE_SIZE;
            chunk_len = rem < max_c ? rem : max_c;
            const uint8_t *base = f->ext_data ? f->ext_data : f->data;
            src = base + m->active_dl_offset;
            m->active_dl_offset += chunk_len;
        } else {
            m->active_dl_eof_sent = true;
        }
    }

    size_t pos = 0;
    m->download_buf[pos++] = PACKET_BEGIN;
    m->download_buf[pos++] = (uint8_t)hex[(chunk_len >> 12) & 0x0F];
    m->download_buf[pos++] = (uint8_t)hex[(chunk_len >> 8) & 0x0F];
    m->download_buf[pos++] = (uint8_t)hex[(chunk_len >> 4) & 0x0F];
    m->download_buf[pos++] = (uint8_t)hex[chunk_len & 0x0F];
    m->download_buf[pos++] = PACKET_DELIMITER;
    if (chunk_len > 0 && src != NULL) {
        memcpy(m->download_buf + pos, src, chunk_len);
        pos += chunk_len;
    }
    m->download_buf[pos++] = PACKET_DELIMITER;
    uint8_t crc = calculate_crc8(m->download_buf, pos);
    write_crc_hex(crc, m->download_buf + pos);
    pos += 2;
    m->download_buf[pos++] = PACKET_END;

    m->download_len = pos;
    m->download_pos = 0;
    m->active_dl_has_staged_chunk = true;
}

static uint8_t execute_admin_command(MockWp5 *m, uint16_t psw_cmd) {
    if (m->admin_override_status_enabled) {
        return m->admin_override_status;
    }

    switch (psw_cmd) {
        case I2C_ADMIN_PWD_CMD_LIST_FILES: {
            uint8_t dir = m->regs[I2C_ADMIN_DIR];
            if (dir < DIRECTORY_ROOT || dir > DIRECTORY_SCHEDULE) {
                return ADMIN_STATUS_INVALID_DIRECTORY;
            }
            size_t pos = 0;
            m->download_buf[pos++] = LIST_BEGIN;
            for (int i = 0; i < MOCK_WP5_MAX_FILES; ++i) {
                if (!m->files[i].used || m->files[i].dir != dir) continue;
                size_t nlen = strlen(m->files[i].name);
                if (pos + nlen + 4 >= MOCK_WP5_BUF_SIZE) break;
                memcpy(m->download_buf + pos, m->files[i].name, nlen);
                pos += nlen;
                m->download_buf[pos++] = LIST_DELIMITER;
            }
            if (pos == 1) {
                m->download_buf[pos++] = LIST_DELIMITER;
            }
            uint8_t crc = calculate_crc8(m->download_buf, pos);
            write_crc_hex(crc, m->download_buf + pos);
            pos += 2;
            m->download_buf[pos++] = LIST_END;
            m->download_len = pos;
            m->download_pos = 0;
            return ADMIN_STATUS_OK;
        }

        case I2C_ADMIN_PWD_CMD_CHOOSE_SCRIPT: {
            if (m->regs[I2C_ADMIN_DIR] != DIRECTORY_SCHEDULE) {
                return ADMIN_STATUS_INVALID_DIRECTORY;
            }
            size_t first = 0, last = 0;
            if (!parse_and_verify_upload_crc(m->upload_buf, m->upload_len, &first, &last) ||
                first != last) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            size_t name_len = first - 1;
            if (name_len == 0 || name_len >= MOCK_WP5_MAX_NAME_LEN) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            char name[MOCK_WP5_MAX_NAME_LEN];
            memcpy(name, m->upload_buf + 1, name_len);
            name[name_len] = '\0';
            int idx = find_file_index_in_dir(m, DIRECTORY_SCHEDULE, name);
            if (idx < 0) {
                return ADMIN_STATUS_FILE_NOT_FOUND;
            }
            for (int i = 0; i < MOCK_WP5_MAX_FILES; ++i) {
                if (m->files[i].used && m->files[i].dir == DIRECTORY_SCHEDULE) {
                    m->files[i].active = false;
                }
            }
            m->files[idx].active = true;
            m->regs[I2C_MISC] |= 0x01;
            return ADMIN_STATUS_OK;
        }

        case I2C_ADMIN_PWD_CMD_PURGE_SCRIPT: {
            for (int i = 0; i < MOCK_WP5_MAX_FILES; ++i) {
                if (m->files[i].used && m->files[i].dir == DIRECTORY_SCHEDULE) {
                    m->files[i].active = false;
                }
            }
            m->regs[I2C_MISC] &= (uint8_t)~0x01u;
            return ADMIN_STATUS_OK;
        }

        case I2C_ADMIN_PWD_CMD_FILE_UPLOAD: {
            if (m->regs[I2C_ADMIN_DIR] != DIRECTORY_SCHEDULE) {
                return ADMIN_STATUS_INVALID_DIRECTORY;
            }
            size_t first = 0, last = 0;
            if (!parse_and_verify_upload_crc(m->upload_buf, m->upload_len, &first, &last) ||
                last <= first) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            size_t name_len = first - 1;
            size_t content_len = last - first - 1;
            if (name_len == 0 || name_len >= MOCK_WP5_MAX_NAME_LEN) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            if (content_len > MOCK_WP5_MAX_FILE_SIZE) {
                return ADMIN_STATUS_FILE_TOO_LARGE;
            }
            char name[MOCK_WP5_MAX_NAME_LEN];
            memcpy(name, m->upload_buf + 1, name_len);
            name[name_len] = '\0';
            if (!mock_wp5_add_file(m, name, m->upload_buf + first + 1, content_len, false)) {
                return ADMIN_STATUS_IO_ERROR;
            }
            return ADMIN_STATUS_OK;
        }

        case I2C_ADMIN_PWD_CMD_FILE_DOWNLOAD: {
            uint8_t dir = m->regs[I2C_ADMIN_DIR];
            if (dir != DIRECTORY_SCHEDULE && dir != DIRECTORY_LOG &&
                dir != DIRECTORY_CONF && dir != DIRECTORY_ROOT) {
                return ADMIN_STATUS_INVALID_DIRECTORY;
            }
            size_t first = 0, last = 0;
            if (!parse_and_verify_upload_crc(m->upload_buf, m->upload_len, &first, &last) ||
                first != last) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            size_t name_len = first - 1;
            if (name_len == 0 || name_len >= MOCK_WP5_MAX_NAME_LEN) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            char name[MOCK_WP5_MAX_NAME_LEN];
            memcpy(name, m->upload_buf + 1, name_len);
            name[name_len] = '\0';
            int idx = find_file_index_in_dir(m, dir, name);
            if (idx < 0) {
                return ADMIN_STATUS_FILE_NOT_FOUND;
            }
            m->active_dl_file_idx = idx;
            m->active_dl_is_ram = false;
            m->active_dl_offset = 0;
            m->active_dl_eof_sent = false;
            m->active_dl_chunk_num = 0;
            prepare_download_chunk(m);
            return ADMIN_STATUS_OK;
        }

        case I2C_ADMIN_PWD_CMD_FILE_DOWNLOAD_NEXT: {
            if (!m->active_dl_is_ram && !m->active_dl_is_ota_info && m->active_dl_file_idx < 0) {
                return ADMIN_STATUS_FILE_NOT_FOUND;
            }
            m->active_dl_chunk_num++;
            prepare_download_chunk(m);
            return ADMIN_STATUS_OK;
        }

        case I2C_ADMIN_PWD_CMD_LOG_RAM_SNAPSHOT: {
            if (m->ext_magic != WP5_EXT_MAGIC || (m->ext_caps & WP5_CAP_LOG_EXT) == 0) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            m->active_dl_file_idx = -1;
            m->active_dl_is_ram = true;
            m->active_dl_offset = 0;
            m->active_dl_eof_sent = false;
            m->active_dl_chunk_num = 0;
            prepare_download_chunk(m);
            return ADMIN_STATUS_OK;
        }

        case I2C_ADMIN_PWD_CMD_LOG_TAIL: {
            if (m->ext_magic != WP5_EXT_MAGIC || (m->ext_caps & WP5_CAP_LOG_EXT) == 0) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            int idx = find_file_index_in_dir(m, DIRECTORY_LOG, "WittyPi5.log");
            if (idx < 0) {
                return ADMIN_STATUS_FILE_NOT_FOUND;
            }
            uint8_t tail_kb = m->ext_param ? m->ext_param : 8u;
            size_t tail_bytes = (size_t)tail_kb * 1024u;
            size_t fsize = m->files[idx].size;
            m->active_dl_file_idx = idx;
            m->active_dl_is_ram = false;
            m->active_dl_offset = (fsize > tail_bytes) ? (fsize - tail_bytes) : 0u;
            m->active_dl_eof_sent = false;
            m->active_dl_chunk_num = 0;
            prepare_download_chunk(m);
            return ADMIN_STATUS_OK;
        }

        case I2C_ADMIN_PWD_CMD_LOG_TRUNCATE: {
            if (m->ext_magic != WP5_EXT_MAGIC || (m->ext_caps & WP5_CAP_LOG_EXT) == 0) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            int idx = find_file_index_in_dir(m, DIRECTORY_LOG, "WittyPi5.log");
            if (idx >= 0) {
                m->files[idx].size = 0;
                m->files[idx].ext_data = NULL;
                if (m->active_dl_file_idx == idx && !m->active_dl_is_ram) {
                    m->active_dl_file_idx = -1;
                    m->active_dl_has_staged_chunk = false;
                    m->download_len = 0;
                    m->download_pos = 0;
                }
            }
            int idx1 = find_file_index_in_dir(m, DIRECTORY_LOG, "WittyPi5.log.1");
            if (idx1 >= 0) {
                m->files[idx1].used = false;
            }
            return ADMIN_STATUS_OK;
        }

        case I2C_ADMIN_PWD_CMD_DOWNLOAD_RESEND: {
            if (m->ext_magic != WP5_EXT_MAGIC || (m->ext_caps & WP5_CAP_TRANSFER_EXT) == 0) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            if (!m->active_dl_has_staged_chunk || m->download_len == 0) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            m->download_pos = 0;
            m->download_resend_count++;
            return ADMIN_STATUS_OK;
        }

        case I2C_ADMIN_PWD_CMD_FILE_DELETE: {
            if (m->regs[I2C_ADMIN_DIR] != DIRECTORY_SCHEDULE) {
                return ADMIN_STATUS_INVALID_DIRECTORY;
            }
            size_t first = 0, last = 0;
            if (!parse_and_verify_upload_crc(m->upload_buf, m->upload_len, &first, &last) ||
                first != last) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            size_t name_len = first - 1;
            if (name_len == 0 || name_len >= MOCK_WP5_MAX_NAME_LEN) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            char name[MOCK_WP5_MAX_NAME_LEN];
            memcpy(name, m->upload_buf + 1, name_len);
            name[name_len] = '\0';
            int idx = find_file_index(m, name);
            if (idx < 0) {
                return ADMIN_STATUS_FILE_NOT_FOUND;
            }
            if (m->files[idx].active) {
                return ADMIN_STATUS_CANNOT_DELETE_ACTIVE;
            }
            m->files[idx].used = false;
            return ADMIN_STATUS_OK;
        }

        case I2C_ADMIN_PWD_CMD_OTA_INFO: {
            if (m->ext_magic != WP5_EXT_MAGIC || (m->ext_caps & WP5_CAP_OTA_EXT) == 0u) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            uint16_t written = 0u;
            for (uint16_t p = 0u; p < m->ota_total_pages && p < 256u; ++p) {
                if ((m->ota_page_bitmap[p >> 3] & (uint8_t)(1u << (p & 7u))) != 0u) {
                    written++;
                }
            }
            const char *st = (m->ota_state == 1) ? "receiving" : ((m->ota_state == 2) ? "verified" : "idle");
            int active = m->ota_partitioned ? m->ota_active_slot : -1;
            int target = m->ota_partitioned ? (m->ota_active_slot == 0 ? 1 : 0) : -1;
            uint32_t ssz = m->ota_partitioned ? m->ota_slot_size : 0u;
            int n = snprintf(m->ota_info_json, sizeof(m->ota_info_json),
                             "{\"partitioned\":%u,\"active_slot\":%d,\"target_slot\":%d,"
                             "\"tbyb_pending\":%u,\"slot_size\":%lu,\"product_id\":%u,"
                             "\"ota_state\":\"%s\",\"written_pages\":%u,\"total_pages\":%u}",
                             m->ota_partitioned ? 1u : 0u, active, target,
                             m->ota_tbyb_pending ? 1u : 0u, (unsigned long)ssz,
                             (unsigned int)m->regs[I2C_FW_ID], st,
                             (unsigned int)written, (unsigned int)m->ota_total_pages);
            m->ota_info_json_len = (n > 0 && (size_t)n < sizeof(m->ota_info_json)) ? (size_t)n : 0u;
            m->active_dl_file_idx = -1;
            m->active_dl_is_ram = false;
            m->active_dl_is_ota_info = true;
            m->active_dl_offset = 0;
            m->active_dl_eof_sent = false;
            m->active_dl_chunk_num = 0;
            prepare_download_chunk(m);
            return ADMIN_STATUS_OK;
        }

        case I2C_ADMIN_PWD_CMD_OTA_BEGIN: {
            if (m->ext_magic != WP5_EXT_MAGIC || (m->ext_caps & WP5_CAP_OTA_EXT) == 0u) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            size_t len = m->upload_len;
            uint8_t frame[WP5_OTA_BEGIN_FRAME_SIZE];
            if (len == WP5_OTA_BEGIN_FRAME_SIZE) {
                memcpy(frame, m->upload_buf, sizeof(frame));
            }
            m->upload_len = 0;
            m->upload_raw_mode = false;
            if (len != WP5_OTA_BEGIN_FRAME_SIZE || memcmp(frame, "WOTA", 4u) != 0 ||
                frame[4] != WP5_OTA_PROTO_VERSION) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            uint32_t rx_crc = (uint32_t)frame[44] | ((uint32_t)frame[45] << 8) |
                              ((uint32_t)frame[46] << 16) | ((uint32_t)frame[47] << 24);
            if (rx_crc != wp5_crc32(frame, 44u)) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            uint8_t pid = frame[5];
            uint16_t flags = (uint16_t)frame[6] | ((uint16_t)frame[7] << 8);
            uint32_t isz = (uint32_t)frame[8] | ((uint32_t)frame[9] << 8) |
                           ((uint32_t)frame[10] << 16) | ((uint32_t)frame[11] << 24);
            if (pid != m->regs[I2C_FW_ID] || m->regs[I2C_RPI_STATE] != 2 ||
                !m->ota_partitioned || m->ota_tbyb_pending || isz < WP5_OTA_MIN_IMAGE_SIZE) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            if (isz > m->ota_slot_size || isz > MOCK_WP5_OTA_SLOT_CAP) {
                return ADMIN_STATUS_FILE_TOO_LARGE;
            }
            m->ota_state = 1;
            m->ota_flags = flags;
            m->ota_image_size = isz;
            m->ota_total_pages = (uint16_t)((isz + WP5_OTA_PAGE_SIZE - 1u) / WP5_OTA_PAGE_SIZE);
            memcpy(m->ota_expected_sha256, frame + 12u, 32u);
            memset(m->ota_page_bitmap, 0, sizeof(m->ota_page_bitmap));
            memset(m->ota_slot_buf, 0xFF, sizeof(m->ota_slot_buf));
            return ADMIN_STATUS_OK;
        }

        case I2C_ADMIN_PWD_CMD_OTA_WRITE_PAGE: {
            if (m->ext_magic != WP5_EXT_MAGIC || (m->ext_caps & WP5_CAP_OTA_EXT) == 0u ||
                m->ota_state != 1 || m->upload_len < 9u) {
                m->upload_len = 0;
                m->upload_raw_mode = false;
                return ADMIN_STATUS_INVALID_PACKET;
            }
            uint16_t pidx = (uint16_t)m->upload_buf[0] | ((uint16_t)m->upload_buf[1] << 8);
            uint16_t plen = (uint16_t)m->upload_buf[2] | ((uint16_t)m->upload_buf[3] << 8);
            size_t ulen = m->upload_len;
            if (plen == 0u || plen > WP5_OTA_PAGE_SIZE || ulen != (size_t)plen + 8u ||
                pidx >= m->ota_total_pages) {
                m->upload_len = 0;
                m->upload_raw_mode = false;
                return ADMIN_STATUS_INVALID_PACKET;
            }
            uint32_t rx_crc = (uint32_t)m->upload_buf[4u + plen] |
                              ((uint32_t)m->upload_buf[5u + plen] << 8) |
                              ((uint32_t)m->upload_buf[6u + plen] << 16) |
                              ((uint32_t)m->upload_buf[7u + plen] << 24);
            if (rx_crc != wp5_crc32(m->upload_buf, (size_t)plen + 4u)) {
                m->upload_len = 0;
                m->upload_raw_mode = false;
                return ADMIN_STATUS_INVALID_PACKET;
            }
            if (m->fault_ota_page_index == (int)pidx && m->fault_ota_page_remaining > 0u) {
                m->fault_ota_page_remaining--;
                m->ota_page_faults_triggered++;
                m->upload_len = 0;
                m->upload_raw_mode = false;
                return ADMIN_STATUS_INVALID_PACKET;
            }
            uint32_t off = (uint32_t)pidx * WP5_OTA_PAGE_SIZE;
            if (off + plen > MOCK_WP5_OTA_SLOT_CAP) {
                m->upload_len = 0;
                m->upload_raw_mode = false;
                return ADMIN_STATUS_IO_ERROR;
            }
            memcpy(m->ota_slot_buf + off, m->upload_buf + 4u, plen);
            m->ota_page_bitmap[pidx >> 3] |= (uint8_t)(1u << (pidx & 7u));
            m->upload_len = 0;
            m->upload_raw_mode = false;
            return ADMIN_STATUS_OK;
        }

        case I2C_ADMIN_PWD_CMD_OTA_VERIFY: {
            if (m->ext_magic != WP5_EXT_MAGIC || (m->ext_caps & WP5_CAP_OTA_EXT) == 0u ||
                m->ota_state != 1) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            for (uint16_t p = 0u; p < m->ota_total_pages; ++p) {
                if ((m->ota_page_bitmap[p >> 3] & (uint8_t)(1u << (p & 7u))) == 0u) {
                    return ADMIN_STATUS_INVALID_PACKET;
                }
            }
            uint8_t digest[WP5_SHA256_DIGEST_SIZE];
            wp5_sha256_bytes(m->ota_slot_buf, m->ota_image_size, digest);
            if (memcmp(digest, m->ota_expected_sha256, WP5_SHA256_DIGEST_SIZE) != 0) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            bool is_tbyb = false;
            if (!wp5_ota_validate_image_bytes(m->ota_slot_buf, m->ota_image_size, &is_tbyb, NULL, 0)) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            if ((m->ota_flags & WP5_OTA_FLAG_REQUIRE_TBYB) != 0u && !is_tbyb) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            m->ota_state = 2;
            return ADMIN_STATUS_OK;
        }

        case I2C_ADMIN_PWD_CMD_OTA_APPLY: {
            if (m->ext_magic != WP5_EXT_MAGIC || (m->ext_caps & WP5_CAP_OTA_EXT) == 0u ||
                m->ota_state != 2 || m->regs[I2C_RPI_STATE] != 2) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            m->ota_active_slot = (m->ota_active_slot == 0) ? 1 : 0;
            m->ota_tbyb_pending = ((m->ota_flags & WP5_OTA_FLAG_REQUIRE_TBYB) != 0u);
            m->ota_state = 0;
            m->ota_total_pages = 0;
            memset(m->ota_page_bitmap, 0, sizeof(m->ota_page_bitmap));
            return ADMIN_STATUS_OK;
        }

        case I2C_ADMIN_PWD_CMD_OTA_COMMIT: {
            if (m->ext_magic != WP5_EXT_MAGIC || (m->ext_caps & WP5_CAP_OTA_EXT) == 0u) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            m->ota_tbyb_pending = false;
            return ADMIN_STATUS_OK;
        }

        case I2C_ADMIN_PWD_CMD_OTA_ABORT: {
            if (m->ext_magic != WP5_EXT_MAGIC || (m->ext_caps & WP5_CAP_OTA_EXT) == 0u) {
                return ADMIN_STATUS_INVALID_PACKET;
            }
            m->ota_state = 0;
            m->ota_total_pages = 0;
            m->upload_len = 0;
            m->upload_raw_mode = false;
            memset(m->ota_page_bitmap, 0, sizeof(m->ota_page_bitmap));
            return ADMIN_STATUS_OK;
        }

        default:
            return ADMIN_STATUS_OK;
    }
}

static bool mock_read_reg(void *ctx, int i2c_dev, uint8_t reg, uint8_t *value, int *err_out) {
    (void)i2c_dev;
    MockWp5 *m = (MockWp5 *)ctx;

    m->total_reads++;
    if (reg < MOCK_WP5_REG_COUNT) {
        m->reg_reads[reg]++;
    }
    if (m->on_io_hook != NULL) {
        m->on_io_hook(m->hook_ctx, false, reg);
    }

    if (m->now_monotonic_us < m->nack_until_us) {
        if (err_out) *err_out = m->nack_window_errno ? m->nack_window_errno : ENXIO;
        return false;
    }
    if (m->read_nack_count > 0) {
        m->read_nack_count--;
        if (err_out) *err_out = m->read_nack_errno ? m->read_nack_errno : ENXIO;
        return false;
    }
    if (reg >= MOCK_WP5_REG_COUNT) {
        if (err_out) *err_out = EREMOTEIO;
        return false;
    }

    if (m->glitch_read_reg == (int)reg && m->glitch_read_count > 0) {
        m->glitch_read_count--;
        *value = m->glitch_read_value;
        return true;
    }

    /* Admin context busy-poll simulation */
    if (reg == I2C_ADMIN_CONTEXT) {
        if (m->admin_busy_polls_remaining > 0) {
            m->admin_busy_polls_remaining--;
            *value = ADMIN_STATUS_BUSY;
            if (m->admin_busy_polls_remaining == 0) {
                m->regs[I2C_ADMIN_CONTEXT] = m->admin_final_status;
            }
            return true;
        }
        *value = m->regs[I2C_ADMIN_CONTEXT];
        return true;
    }

    /* Admin download stream */
    if (reg == I2C_ADMIN_DOWNLOAD) {
        if (m->fault_dl_chunk_index == m->active_dl_chunk_num &&
            m->fault_dl_remaining > 0 &&
            m->download_pos == 6 &&
            m->download_pos < m->download_len) {
            m->fault_dl_remaining--;
            if (m->fault_dl_nack) {
                if (err_out) *err_out = ENXIO;
                return false;
            }
            *value = (uint8_t)(m->download_buf[m->download_pos++] ^ 0xFFu);
            return true;
        }
        if (m->download_pos < m->download_len) {
            *value = m->download_buf[m->download_pos++];
        } else {
            *value = 0;
        }
        return true;
    }

    /* Extended protocol registers (0x48..0x4F) */
    if (reg == I2C_EXT_MAGIC)          { *value = m->ext_magic; return true; }
    if (reg == I2C_EXT_CAPS)           { *value = m->ext_caps; return true; }
    if (reg == I2C_EXT_PARAM)          { *value = m->ext_param; return true; }
    if (reg == I2C_EXT_STATUS_FLAGS)   { *value = m->ext_status_flags; return true; }
    if (reg == I2C_EXT_FAILOVER_COUNT) { *value = m->ext_failover_count; return true; }
    if (reg == I2C_EXT_WATCHDOG_RESETS){ *value = m->ext_watchdog_resets; return true; }
    if (reg == I2C_EXT_BURST_MAX)      { *value = m->ext_burst_max; return true; }
    if (reg == I2C_ADMIN_UPLOAD_BURST) { *value = 0x00; return true; }

    /* ADC coherent MSB-latches-LSB emulation (0x03..0x0A) */
    if (reg >= I2C_VUSB_MV_MSB && reg <= I2C_IOUT_MA_LSB) {
        int ch = (reg - I2C_VUSB_MV_MSB) / 2;
        if ((reg - I2C_VUSB_MV_MSB) % 2 == 0) {
            m->adc_latched_lsb[ch] = m->regs[reg + 1];
            *value = m->regs[reg];
            if (m->mutate_lsb_on_next_read) {
                m->mutate_lsb_on_next_read = false;
                m->adc_latched_lsb[ch] = m->mutated_lsb_value;
            }
        } else {
            *value = m->adc_latched_lsb[ch];
        }
        return true;
    }

    /* TMP112 coherent MSB-latches-LSB emulation (0x60..0x67) */
    if (reg >= I2C_VREG_TMP112_TEMP_MSB && reg <= I2C_VREG_TMP112_THIGH_LSB) {
        int ch = (reg - I2C_VREG_TMP112_TEMP_MSB) / 2;
        if ((reg - I2C_VREG_TMP112_TEMP_MSB) % 2 == 0) {
            m->tmp112_latched_lsb[ch] = m->regs[reg + 1];
            *value = m->regs[reg];
            if (m->mutate_lsb_on_next_read) {
                m->mutate_lsb_on_next_read = false;
                m->tmp112_latched_lsb[ch] = m->mutated_lsb_value;
            }
        } else {
            *value = m->tmp112_latched_lsb[ch];
        }
        return true;
    }

    *value = m->regs[reg];

    /* Optional 1-second RTC rollover on MIN read (simulates second tick mid-read) */
    if (reg == I2C_VREG_RX8025_MIN && m->rollover_rtc_on_min_read) {
        m->rollover_rtc_on_min_read = false;
        struct tm cur = {
            .tm_year = 2000 + bcd_to_dec(m->regs[I2C_VREG_RX8025_YEAR]) - 1900,
            .tm_mon = bcd_to_dec(m->regs[I2C_VREG_RX8025_MONTH]) - 1,
            .tm_mday = bcd_to_dec(m->regs[I2C_VREG_RX8025_DAY]),
            .tm_hour = bcd_to_dec(m->regs[I2C_VREG_RX8025_HOUR]),
            .tm_min = bcd_to_dec(m->regs[I2C_VREG_RX8025_MIN]),
            .tm_sec = bcd_to_dec(m->regs[I2C_VREG_RX8025_SEC]) + 1,
            .tm_isdst = -1,
        };
        time_t next_t = timegm(&cur);
        struct tm next_tm;
        if (next_t != (time_t)-1 && gmtime_r(&next_t, &next_tm) != NULL) {
            mock_wp5_set_rtc_from_tm(m, &next_tm);
        }
    }

    /* Optional DST_APPLIED flip after RTC year read (simulates concurrent transition) */
    if (reg == I2C_VREG_RX8025_YEAR && m->flip_dst_applied_on_rtc_read) {
        m->flip_dst_applied_on_rtc_read = false;
        m->regs[I2C_CONF_DST_APPLIED] = m->regs[I2C_CONF_DST_APPLIED] ? 0 : 1;
    }

    return true;
}

static bool mock_write_reg(void *ctx, int i2c_dev, uint8_t reg, uint8_t value, int *err_out) {
    (void)i2c_dev;
    MockWp5 *m = (MockWp5 *)ctx;

    m->total_writes++;
    if (reg < MOCK_WP5_REG_COUNT) {
        m->reg_writes[reg]++;
    }
    if (m->on_io_hook != NULL) {
        m->on_io_hook(m->hook_ctx, true, reg);
    }

    if (m->now_monotonic_us < m->nack_until_us) {
        if (err_out) *err_out = m->nack_window_errno ? m->nack_window_errno : ENXIO;
        return false;
    }
    if (m->write_nack_count > 0) {
        m->write_nack_count--;
        if (err_out) *err_out = m->write_nack_errno ? m->write_nack_errno : ENXIO;
        return false;
    }
    if (m->fail_write_reg == (int)reg) {
        if (m->fail_write_seen >= m->fail_write_after_n) {
            if (err_out) *err_out = m->fail_write_errno ? m->fail_write_errno : EREMOTEIO;
            return false;
        }
        m->fail_write_seen++;
    }
    if (reg >= MOCK_WP5_REG_COUNT) {
        if (err_out) *err_out = EREMOTEIO;
        return false;
    }

    /* Read-only status registers and TMP112 TEMP ignore writes */
    if (reg < I2C_CONF_FIRST ||
        reg == I2C_VREG_TMP112_TEMP_MSB ||
        reg == I2C_VREG_TMP112_TEMP_LSB) {
        return true;
    }

    if (reg == I2C_ADMIN_DIR) {
        m->upload_len = 0;
        m->upload_raw_mode = false;
        if (m->regs[I2C_ADMIN_DIR] != value) {
            m->download_len = 0;
            m->download_pos = 0;
            m->active_dl_file_idx = -1;
            m->active_dl_is_ram = false;
            m->active_dl_is_ota_info = false;
            m->active_dl_has_staged_chunk = false;
        }
        m->regs[I2C_ADMIN_DIR] = value;
        return true;
    }

    if (reg == I2C_ADMIN_UPLOAD) {
        if (value == PACKET_BEGIN) {
            m->upload_len = 0;
        }
        if (m->upload_len < MOCK_WP5_BUF_SIZE) {
            m->upload_buf[m->upload_len++] = value;
        }
        return true;
    }

    if (reg == I2C_EXT_PARAM) {
        m->ext_param = value;
        return true;
    }
    if (reg >= I2C_EXT_MAGIC && reg <= I2C_ADMIN_UPLOAD_BURST) {
        /* Read-only extended registers and WO burst register ignore byte writes */
        return true;
    }

    if (reg == I2C_ADMIN_COMMAND) {
        uint16_t psw_cmd = (uint16_t)(((uint16_t)m->regs[I2C_ADMIN_PASSWORD] << 8) | value);
        m->regs[I2C_ADMIN_PASSWORD] = 0;
        m->regs[I2C_ADMIN_COMMAND] = 0;

        uint8_t status = execute_admin_command(m, psw_cmd);
        m->admin_final_status = status;
        if (m->admin_busy_polls_remaining > 0) {
            m->regs[I2C_ADMIN_CONTEXT] = ADMIN_STATUS_BUSY;
        } else {
            m->regs[I2C_ADMIN_CONTEXT] = status;
        }
        return true;
    }

    m->regs[reg] = value;
    return true;
}

static int mock_write_block(void *ctx, int i2c_dev, uint8_t reg, const uint8_t *buf, size_t len) {
    (void)i2c_dev;
    MockWp5 *m = (MockWp5 *)ctx;

    m->total_writes++;
    if (reg < MOCK_WP5_REG_COUNT) {
        m->reg_writes[reg]++;
    }
    if (m->on_io_hook != NULL) {
        m->on_io_hook(m->hook_ctx, true, reg);
    }
    if (m->now_monotonic_us < m->nack_until_us) {
        return -(m->nack_window_errno ? m->nack_window_errno : ENXIO);
    }
    if (m->write_nack_count > 0) {
        m->write_nack_count--;
        return -(m->write_nack_errno ? m->write_nack_errno : ENXIO);
    }
    if (reg != I2C_ADMIN_UPLOAD_BURST || m->ext_magic != WP5_EXT_MAGIC ||
        (m->ext_caps & WP5_CAP_TRANSFER_EXT) == 0) {
        return -EREMOTEIO;
    }
    if (!buf || len < 2) {
        return -EINVAL;
    }
    uint8_t plen = buf[0];
    if (plen == 0 || plen > m->ext_burst_max || len != (size_t)plen + 1) {
        return -EINVAL;
    }
    if (m->fault_ota_page_nack && m->ota_state == 1 && m->fault_ota_page_remaining > 0u) {
        m->fault_ota_page_remaining--;
        m->ota_page_faults_triggered++;
        return -ENXIO;
    }
    m->burst_writes++;
    for (uint8_t i = 0; i < plen; ++i) {
        uint8_t b = buf[1 + i];
        if (m->ota_state != 0) {
            m->upload_raw_mode = true;
        } else if (!m->upload_raw_mode && m->upload_len == 0 && b != PACKET_BEGIN) {
            m->upload_raw_mode = true;
        }
        if (!m->upload_raw_mode && b == PACKET_BEGIN) {
            m->upload_len = 0;
        }
        if (m->upload_len < MOCK_WP5_BUF_SIZE) {
            m->upload_buf[m->upload_len++] = b;
        }
    }
    return 0;
}

static uint64_t mock_monotonic_ms(void *ctx) {
    MockWp5 *m = (MockWp5 *)ctx;
    return m->now_monotonic_us / 1000ULL;
}

static void mock_sleep_us(void *ctx, unsigned int usec) {
    MockWp5 *m = (MockWp5 *)ctx;
    if (m->on_sleep_hook != NULL) {
        m->on_sleep_hook(m->hook_ctx, usec);
    }
    m->now_monotonic_us += (uint64_t)usec;
}

static time_t mock_wall_time(void *ctx) {
    MockWp5 *m = (MockWp5 *)ctx;
    return m->wall_time_sec;
}

static bool mock_set_system_clock(void *ctx, time_t instant) {
    MockWp5 *m = (MockWp5 *)ctx;
    m->set_clock_called = true;
    m->set_clock_value = instant;
    return !m->set_clock_should_fail;
}

void mock_wp5_init(MockWp5 *m) {
    memset(m, 0, sizeof(*m));
    m->regs[I2C_FW_ID] = FW_ID_WITTYPI_5;
    m->regs[I2C_FW_VERSION_MAJOR] = 1;
    m->regs[I2C_FW_VERSION_MINOR] = 8;
    m->regs[I2C_POWER_MODE] = POWER_VIA_USB;
    m->regs[I2C_RPI_STATE] = 2; /* STATE_ON */
    m->regs[I2C_CONF_ADDRESS] = I2C_SLAVE_ADDR;
    m->regs[I2C_CONF_DEFAULT_ON_DELAY] = 255;
    m->regs[I2C_CONF_POWER_CUT_DELAY] = 15;
    m->regs[I2C_CONF_PULSE_INTERVAL] = 10;
    m->regs[I2C_CONF_BLINK_LED] = 100;
    m->regs[I2C_CONF_LOG_TO_FILE] = 1;
    m->regs[I2C_CONF_BOOTSEL_FTY_RST] = 1;
    m->regs[I2C_CONF_SYS_CLOCK_MHZ] = 48;
    m->regs[I2C_CONF_VOLTAGE_CONFIRM_COUNT] = 2;
    m->regs[I2C_ADMIN_CONTEXT] = ADMIN_STATUS_OK;

    m->fail_write_reg = -1;
    m->glitch_read_reg = -1;
    m->active_dl_file_idx = -1;
    m->download_chunk_size = 64;
    m->ext_magic = WP5_EXT_MAGIC;
    m->ext_caps = WP5_CAP_LOG_EXT | WP5_CAP_TRANSFER_EXT | WP5_CAP_TELEMETRY_EXT | WP5_CAP_OTA_EXT;
    m->ext_burst_max = WP5_UPLOAD_BURST_MAX;
    m->fault_dl_chunk_index = -1;
    m->ota_partitioned = true;
    m->ota_active_slot = 0;
    m->ota_tbyb_pending = false;
    m->ota_slot_size = WP5_OTA_MAX_IMAGE_SIZE;
    m->fault_ota_page_index = -1;
    m->read_nack_errno = ENXIO;
    m->write_nack_errno = ENXIO;
    m->nack_window_errno = EREMOTEIO;
    m->fail_write_errno = EREMOTEIO;
    m->now_monotonic_us = 1000000ULL;
    m->wall_time_sec = 1780000000;
}

void mock_wp5_set_model(MockWp5 *m, uint8_t fw_id) {
    m->regs[I2C_FW_ID] = fw_id;
}

void mock_wp5_set_stock_v18(MockWp5 *m) {
    m->ext_magic = 0x00;
    m->ext_caps = 0x00;
    m->ext_burst_max = 0x00;
}

void mock_wp5_set_fw_version(MockWp5 *m, uint8_t major, uint8_t minor) {
    m->regs[I2C_FW_VERSION_MAJOR] = major;
    m->regs[I2C_FW_VERSION_MINOR] = minor;
}

void mock_wp5_set_adc(MockWp5 *m, uint8_t msb_reg, uint16_t raw_mv_or_ma) {
    m->regs[msb_reg] = (uint8_t)((raw_mv_or_ma >> 8) & 0xFF);
    m->regs[msb_reg + 1] = (uint8_t)(raw_mv_or_ma & 0xFF);
}

void mock_wp5_set_temperature_c(MockWp5 *m, float celsius) {
    /* TMP112 12-bit left-justified in 16 bits, 0.0625 C/LSB */
    int32_t counts = (int32_t)(celsius * 16.0f + (celsius >= 0.0f ? 0.5f : -0.5f));
    uint16_t raw = (uint16_t)(((uint32_t)counts & 0x0FFFu) << 4);
    m->regs[I2C_VREG_TMP112_TEMP_MSB] = (uint8_t)((raw >> 8) & 0xFF);
    m->regs[I2C_VREG_TMP112_TEMP_LSB] = (uint8_t)(raw & 0xFF);
}

void mock_wp5_set_rtc_from_tm(MockWp5 *m, const struct tm *local) {
    m->regs[I2C_VREG_RX8025_YEAR] = dec_to_bcd((uint8_t)(local->tm_year + 1900 - 2000));
    m->regs[I2C_VREG_RX8025_MONTH] = dec_to_bcd((uint8_t)(local->tm_mon + 1));
    m->regs[I2C_VREG_RX8025_DAY] = dec_to_bcd((uint8_t)local->tm_mday);
    m->regs[I2C_VREG_RX8025_WEEKDAY] = (uint8_t)BIT_VALUE(local->tm_wday);
    m->regs[I2C_VREG_RX8025_HOUR] = dec_to_bcd((uint8_t)local->tm_hour);
    m->regs[I2C_VREG_RX8025_MIN] = dec_to_bcd((uint8_t)local->tm_min);
    m->regs[I2C_VREG_RX8025_SEC] = dec_to_bcd((uint8_t)local->tm_sec);
}

bool mock_wp5_add_file_in_dir(MockWp5 *m, uint8_t dir, const char *name, const uint8_t *data, size_t size, bool active) {
    if (!name || size > MOCK_WP5_MAX_FILE_SIZE || strlen(name) >= MOCK_WP5_MAX_NAME_LEN) {
        return false;
    }
    int idx = find_file_index_in_dir(m, dir, name);
    if (idx < 0) {
        for (int i = 0; i < MOCK_WP5_MAX_FILES; ++i) {
            if (!m->files[i].used) {
                idx = i;
                break;
            }
        }
    }
    if (idx < 0) {
        return false;
    }
    m->files[idx].used = true;
    m->files[idx].active = active;
    m->files[idx].dir = dir;
    snprintf(m->files[idx].name, sizeof(m->files[idx].name), "%s", name);
    m->files[idx].ext_data = NULL;
    if (size > 0 && data != NULL) {
        memcpy(m->files[idx].data, data, size);
    }
    m->files[idx].size = size;
    return true;
}

bool mock_wp5_add_ext_file_in_dir(MockWp5 *m, uint8_t dir, const char *name, const uint8_t *data, size_t size, bool active) {
    if (!name || (size > 0 && !data) || strlen(name) >= MOCK_WP5_MAX_NAME_LEN) {
        return false;
    }
    int idx = find_file_index_in_dir(m, dir, name);
    if (idx < 0) {
        for (int i = 0; i < MOCK_WP5_MAX_FILES; ++i) {
            if (!m->files[i].used) {
                idx = i;
                break;
            }
        }
    }
    if (idx < 0) {
        return false;
    }
    m->files[idx].used = true;
    m->files[idx].active = active;
    m->files[idx].dir = dir;
    snprintf(m->files[idx].name, sizeof(m->files[idx].name), "%s", name);
    m->files[idx].ext_data = data;
    m->files[idx].size = size;
    return true;
}

bool mock_wp5_add_file(MockWp5 *m, const char *name, const uint8_t *data, size_t size, bool active) {
    return mock_wp5_add_file_in_dir(m, DIRECTORY_SCHEDULE, name, data, size, active);
}

const MockWp5File *mock_wp5_find_file_in_dir(const MockWp5 *m, uint8_t dir, const char *name) {
    int idx = find_file_index_in_dir(m, dir, name);
    return idx >= 0 ? &m->files[idx] : NULL;
}

const MockWp5File *mock_wp5_find_file(const MockWp5 *m, const char *name) {
    return mock_wp5_find_file_in_dir(m, DIRECTORY_SCHEDULE, name);
}

void mock_wp5_ota_simulate_tbyb_rollback(MockWp5 *m) {
    if (m->ota_tbyb_pending) {
        m->ota_active_slot = (m->ota_active_slot == 0) ? 1 : 0;
        m->ota_tbyb_pending = false;
    }
}

void mock_wp5_install(MockWp5 *m) {
    Wp5TestHooks hooks = {
        .ctx = m,
        .i2c_read_reg = mock_read_reg,
        .i2c_write_reg = mock_write_reg,
        .i2c_write_block = mock_write_block,
        .lock_file_path = m->lock_file_path,
        .monotonic_ms = mock_monotonic_ms,
        .sleep_us = mock_sleep_us,
        .wall_time = mock_wall_time,
        .set_system_clock = mock_set_system_clock,
    };
    wp5_set_test_hooks(&hooks);
}

void mock_wp5_uninstall(void) {
    wp5_reset_test_hooks();
}
