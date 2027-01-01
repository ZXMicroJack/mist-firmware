#include <stdint.h>
#include <stddef.h>
#include <string.h>
#ifndef ZIP_NO_DEFLATE
#include "miniz.h"
#endif

#define ZIP_BLOCK_SIZE 512u

/* Platform-provided block read: fills buff with 512 bytes from block_number. */
void FILE_Read(uint32_t block_number, uint8_t *buff);

/* Output callback invoked with extracted data chunks. */
void ZIP_WriteCallback(const uint8_t *buffer, uint32_t length);

#define ZIP_LOCAL_FILE_HEADER_SIG 0x04034b50u
#define ZIP_CENTRAL_DIR_SIG       0x02014b50u
#define ZIP_END_OF_CDIR_SIG       0x06054b50u

#define ZIP_OK             0
#define ZIP_NOT_FOUND      -1
#define ZIP_UNSUPPORTED    -2
#define ZIP_BAD_FORMAT     -3

static uint8_t  g_zip_block[ZIP_BLOCK_SIZE];
static uint32_t g_zip_cur_block = 0xFFFFFFFFu;

static void zip_ensure_block(uint32_t block) {
    if (block != g_zip_cur_block) {
        FILE_Read(block, g_zip_block);
        g_zip_cur_block = block;
    }
}

static uint8_t zip_read_u8(uint32_t offset) {
    zip_ensure_block(offset / ZIP_BLOCK_SIZE);
    return g_zip_block[offset % ZIP_BLOCK_SIZE];
}

static uint16_t zip_read_u16_le(uint32_t offset) {
    uint16_t b0 = (uint16_t)zip_read_u8(offset);
    uint16_t b1 = (uint16_t)zip_read_u8(offset + 1u);
    return (uint16_t)(b0 | (b1 << 8));
}

static uint32_t zip_read_u32_le(uint32_t offset) {
    uint32_t b0 = (uint32_t)zip_read_u8(offset);
    uint32_t b1 = (uint32_t)zip_read_u8(offset + 1u);
    uint32_t b2 = (uint32_t)zip_read_u8(offset + 2u);
    uint32_t b3 = (uint32_t)zip_read_u8(offset + 3u);
    return b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
}

static int zip_name_equals(uint32_t name_offset, uint16_t name_len, const char *filename) {
    uint16_t i = 0;
    if (filename == NULL) return 0;
    for (i = 0; i < name_len; i++) {
        char c = filename[i];
        if (c == '\0') return 0;
        if ((uint8_t)c != zip_read_u8(name_offset + (uint32_t)i)) return 0;
    }
    return filename[name_len] == '\0';
}

static int zip_crc_matches(uint32_t entry_crc, uint32_t want_crc, int has_want_crc) {
    if (!has_want_crc) return 0;
    return entry_crc == want_crc;
}

static void zip_emit_stored(uint32_t offset, uint32_t length) {
    uint32_t remaining = length;
    uint32_t pos = offset;
    while (remaining > 0u) {
        uint32_t block = pos / ZIP_BLOCK_SIZE;
        uint32_t index = pos % ZIP_BLOCK_SIZE;
        uint32_t chunk = ZIP_BLOCK_SIZE - index;
        if (chunk > remaining) chunk = remaining;
        zip_ensure_block(block);
        ZIP_WriteCallback(&g_zip_block[index], chunk);
        pos += chunk;
        remaining -= chunk;
    }
}

#ifndef ZIP_NO_DEFLATE
static int zip_emit_deflate(uint32_t offset, uint32_t comp_size, uint32_t uncomp_size) {
    static tinfl_decompressor inflator;
    static uint8_t dict[TINFL_LZ_DICT_SIZE];
    size_t in_remaining = comp_size;
    uint32_t in_pos = offset;
    size_t out_total = 0;
    size_t dict_ofs = 0;
    tinfl_init(&inflator);

    while (1) {
        uint32_t block = in_pos / ZIP_BLOCK_SIZE;
        uint32_t idx = in_pos % ZIP_BLOCK_SIZE;
        size_t in_bytes = ZIP_BLOCK_SIZE - idx;
        size_t out_bytes = TINFL_LZ_DICT_SIZE - dict_ofs;
        tinfl_status st;
        const mz_uint8 *in_ptr;
        mz_uint32 flags = 0;

        if (in_bytes > in_remaining) in_bytes = in_remaining;
        if (in_remaining > in_bytes) flags |= TINFL_FLAG_HAS_MORE_INPUT;

        zip_ensure_block(block);
        in_ptr = &g_zip_block[idx];

        st = tinfl_decompress(&inflator, in_ptr, &in_bytes, dict, dict + dict_ofs, &out_bytes, flags);
        if (out_bytes > 0) {
            ZIP_WriteCallback(dict + dict_ofs, (uint32_t)out_bytes);
            out_total += out_bytes;
        }
        in_pos += (uint32_t)in_bytes;
        in_remaining -= in_bytes;

        if (st == TINFL_STATUS_DONE) break;
        if (st == TINFL_STATUS_HAS_MORE_OUTPUT) {
            dict_ofs = (dict_ofs + out_bytes) & (TINFL_LZ_DICT_SIZE - 1);
            continue;
        }
        if (st < 0) return ZIP_BAD_FORMAT;
        if (in_remaining == 0 && st == TINFL_STATUS_NEEDS_MORE_INPUT) return ZIP_BAD_FORMAT;
        dict_ofs = (dict_ofs + out_bytes) & (TINFL_LZ_DICT_SIZE - 1);
        if (out_total > uncomp_size && uncomp_size != 0) break;
    }
    (void)out_total;
    return ZIP_OK;
}
#endif

int ZIP_ExtractEx(const char *filename, uint32_t want_crc, int has_want_crc) {
    uint32_t offset = 0;
    g_zip_cur_block = 0xFFFFFFFFu;

    for (;;) {
        uint32_t sig = zip_read_u32_le(offset);
        if (sig == ZIP_LOCAL_FILE_HEADER_SIG) {
            uint16_t flags = zip_read_u16_le(offset + 6u);
            uint16_t method = zip_read_u16_le(offset + 8u);
            uint32_t crc = zip_read_u32_le(offset + 14u);
            uint32_t comp_size = zip_read_u32_le(offset + 18u);
            uint32_t uncomp_size = zip_read_u32_le(offset + 22u);
            uint16_t name_len = zip_read_u16_le(offset + 26u);
            uint16_t extra_len = zip_read_u16_le(offset + 28u);
            uint32_t name_offset = offset + 30u;
            uint32_t data_offset = name_offset + (uint32_t)name_len + (uint32_t)extra_len;

            if ((flags & 0x0008u) != 0u) return ZIP_UNSUPPORTED;

            if ((filename && zip_name_equals(name_offset, name_len, filename)) ||
                zip_crc_matches(crc, want_crc, has_want_crc)) {
                if (method == 0u) {
                    zip_emit_stored(data_offset, comp_size);
                    return ZIP_OK;
#ifndef ZIP_NO_DEFLATE
                } else if (method == 8u) {
                    return zip_emit_deflate(data_offset, comp_size, uncomp_size);
#endif
                }
                return ZIP_UNSUPPORTED;
            }
            offset = data_offset + comp_size;
        } else if (sig == ZIP_CENTRAL_DIR_SIG || sig == ZIP_END_OF_CDIR_SIG) {
            return ZIP_NOT_FOUND;
        } else {
            return ZIP_BAD_FORMAT;
        }
    }
}

int ZIP_Extract(const char *filename) {
    if (filename == NULL) return ZIP_BAD_FORMAT;
    return ZIP_ExtractEx(filename, 0, 0);
}
