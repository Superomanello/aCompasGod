#ifndef RATING_TAGS_INTERNAL_H
#define RATING_TAGS_INTERNAL_H

#include "rating_tags.h"
#include "../../../core/math/byte_order.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Буфер байтов для сборки новых тегов. */
typedef struct {
    uint8_t * data;
    size_t len;
    size_t cap;
} rt_buf_t;

bool rt_buf_reserve(rt_buf_t * b, size_t extra);
bool rt_buf_append(rt_buf_t * b, const void * src, size_t n);
bool rt_buf_put_u8(rt_buf_t * b, uint8_t v);
bool rt_buf_put_le32(rt_buf_t * b, uint32_t v);
bool rt_buf_put_be32(rt_buf_t * b, uint32_t v);
bool rt_buf_put_le64(rt_buf_t * b, uint64_t v);
bool rt_buf_put_be64(rt_buf_t * b, uint64_t v);
void rt_buf_free(rt_buf_t * b);

static inline void rt_store_le32(uint8_t * p, uint32_t v) {
    p[0] = (uint8_t) v;
    p[1] = (uint8_t) (v >> 8);
    p[2] = (uint8_t) (v >> 16);
    p[3] = (uint8_t) (v >> 24);
}

static inline void rt_store_be32(uint8_t * p, uint32_t v) {
    p[0] = (uint8_t) (v >> 24);
    p[1] = (uint8_t) (v >> 16);
    p[2] = (uint8_t) (v >> 8);
    p[3] = (uint8_t) v;
}

static inline void rt_store_le64(uint8_t * p, uint64_t v) {
    rt_store_le32(p, (uint32_t) v);
    rt_store_le32(p + 4, (uint32_t) (v >> 32));
}

static inline void rt_store_be64(uint8_t * p, uint64_t v) {
    rt_store_be32(p, (uint32_t) (v >> 32));
    rt_store_be32(p + 4, (uint32_t) v);
}

static inline void rt_store_be32_synchsafe(uint8_t * p, uint32_t v) {
    p[0] = (uint8_t) ((v >> 21) & 0x7f);
    p[1] = (uint8_t) ((v >> 14) & 0x7f);
    p[2] = (uint8_t) ((v >> 7) & 0x7f);
    p[3] = (uint8_t) (v & 0x7f);
}

/* Атомарная запись во временный файл рядом с исходным. */
typedef struct {
    FILE * f;
    const char * path;
    char tmp[1024];
} rt_out_t;

bool rt_out_open(rt_out_t * out, const char * path);
bool rt_out_commit(rt_out_t * out);
void rt_out_abort(rt_out_t * out);

bool rt_file_size(FILE * f, uint64_t * size);
bool rt_read_exact(FILE * f, off_t offset, void * dst, size_t len);
bool rt_write_at(FILE * f, off_t offset, const void * src, size_t len);
bool rt_copy_stream(FILE * in, FILE * out, uint64_t len);
bool rt_copy_range(FILE * in, off_t offset, uint64_t len, FILE * out);

/* Текст FMPS_RATING: 1..5 звёзд -> "0.2".."1.0", 0 -> "". */
const char * rt_rating_text(int stars);
bool rt_rating_text_matches(int stars, const uint8_t * value, size_t len);

/* Общие куски форматов. */
bool rt_vorbis_comment_rebuild(const uint8_t * data, size_t len, size_t prefix_len, int stars,
                               rt_buf_t * out, bool * changed);
bool rt_id3_rating_rebuild(const uint8_t * old_tag, size_t old_len, int stars, rt_buf_t * out,
                           bool * changed);

rating_tags_result_t rt_flac_write_rating(const char * path, int stars);
rating_tags_result_t rt_ogg_write_rating(const char * path, int stars);
rating_tags_result_t rt_id3_prefix_write_rating(const char * path, int stars);
rating_tags_result_t rt_wav_write_rating(const char * path, int stars);
rating_tags_result_t rt_aiff_write_rating(const char * path, int stars);
rating_tags_result_t rt_dsf_write_rating(const char * path, int stars);
rating_tags_result_t rt_dff_write_rating(const char * path, int stars);
rating_tags_result_t rt_ape_write_rating(const char * path, int stars);
rating_tags_result_t rt_mp4_write_rating(const char * path, int stars);

#endif
