#define _FILE_OFFSET_BITS 64
#include "rating_tags_internal.h"

#include <stdlib.h>
#include <string.h>

#define FLAC_MAX_BLOCKS 4096
#define FLAC_MAX_BLOCK_BYTES (32U * 1024U * 1024U)

typedef struct {
    uint8_t type;
    uint32_t len;
    off_t data_off;
} flac_block_t;

typedef struct {
    flac_block_t * blocks;
    size_t count;
    rt_buf_t * rebuilt;
    bool append_comment;
    rt_buf_t new_comment;
} flac_plan_t;

static uint32_t flac_synchsafe(const uint8_t * p) {
    return ((uint32_t) (p[0] & 0x7f) << 21) | ((uint32_t) (p[1] & 0x7f) << 14) |
           ((uint32_t) (p[2] & 0x7f) << 7) | (uint32_t) (p[3] & 0x7f);
}

static bool flac_skip_id3_prefix(FILE * in, uint64_t file_size, off_t * out_prefix) {
    off_t pos = 0;
    for (;;) {
        uint8_t hdr[10];
        if (!rt_read_exact(in, pos, hdr, sizeof(hdr))) break;
        if (memcmp(hdr, "ID3", 3) != 0 || hdr[3] < 2 || hdr[3] > 4) break;
        uint64_t total = 10U + (uint64_t) flac_synchsafe(hdr + 6) + ((hdr[5] & 0x10) ? 10U : 0U);
        if (total > file_size - (uint64_t) pos) return false;
        pos += (off_t) total;
    }
    *out_prefix = pos;
    return true;
}

static bool flac_parse_blocks(FILE * in, uint64_t file_size, off_t start, flac_plan_t * plan,
                              off_t * out_audio) {
    off_t pos = start + 4;
    size_t cap = 0;
    bool last = false;
    while (!last) {
        if (plan->count >= FLAC_MAX_BLOCKS) return false;
        uint8_t bh[4];
        if (!rt_read_exact(in, pos, bh, sizeof(bh))) return false;
        last = (bh[0] & 0x80) != 0;
        uint32_t len = ((uint32_t) bh[1] << 16) | ((uint32_t) bh[2] << 8) | bh[3];
        if ((uint64_t) pos + 4U + len > file_size) return false;
        if (plan->count == cap) {
            size_t next = cap ? cap * 2 : 16;
            flac_block_t * grown = realloc(plan->blocks, next * sizeof(*grown));
            if (!grown) return false;
            plan->blocks = grown;
            cap = next;
        }
        plan->blocks[plan->count++] = (flac_block_t) { (uint8_t) (bh[0] & 0x7f), len, pos + 4 };
        pos += 4 + (off_t) len;
    }
    *out_audio = pos;
    return true;
}

static bool flac_build_fresh_comment(rt_buf_t * out, int stars) {
    static const char vendor[] = "aCompasGod";
    const char * text = rt_rating_text(stars);
    uint32_t comment_len = (uint32_t) (11 + 1 + strlen(text));
    return rt_buf_put_le32(out, (uint32_t) (sizeof(vendor) - 1)) &&
           rt_buf_append(out, vendor, sizeof(vendor) - 1) && rt_buf_put_le32(out, 1) &&
           rt_buf_put_le32(out, comment_len) &&
           rt_buf_append(out, "FMPS_RATING=", 12) &&
           rt_buf_append(out, text, strlen(text));
}

static bool flac_rebuild_one(FILE * in, const flac_block_t * block, int stars, rt_buf_t * out,
                             bool * changed) {
    if (block->len > FLAC_MAX_BLOCK_BYTES) return false;
    uint8_t * data = malloc(block->len ? block->len : 1);
    if (!data) return false;
    bool ok = rt_read_exact(in, block->data_off, data, block->len) &&
              rt_vorbis_comment_rebuild(data, block->len, 0, stars, out, changed);
    free(data);
    return ok;
}

static bool flac_prepare_changes(FILE * in, flac_plan_t * plan, int stars, bool * out_changed) {
    plan->rebuilt = calloc(plan->count ? plan->count : 1, sizeof(*plan->rebuilt));
    if (!plan->rebuilt) return false;
    bool first_comment = true;
    bool changed = false;
    bool ok = true;
    for (size_t i = 0; ok && i < plan->count; i++) {
        if (plan->blocks[i].type != 4) continue;
        bool block_changed = false;
        int target = first_comment ? stars : 0;
        ok = flac_rebuild_one(in, &plan->blocks[i], target, &plan->rebuilt[i], &block_changed);
        if (!ok) break;
        if (block_changed) {
            if (plan->rebuilt[i].len > 0xFFFFFFU) ok = false;
            changed = true;
        } else {
            rt_buf_free(&plan->rebuilt[i]);
        }
        first_comment = false;
    }
    if (ok && first_comment && stars > 0) {
        plan->append_comment = true;
        ok = flac_build_fresh_comment(&plan->new_comment, stars) && plan->new_comment.len <= 0xFFFFFFU;
        changed = ok;
    }
    *out_changed = changed;
    return ok;
}

static bool flac_write_output(FILE * in, uint64_t file_size, off_t prefix_end, off_t audio_start,
                              const flac_plan_t * plan, FILE * out) {
    if (prefix_end > 0 && !rt_copy_range(in, 0, (uint64_t) prefix_end, out)) return false;
    if (fwrite("fLaC", 1, 4, out) != 4) return false;
    for (size_t i = 0; i < plan->count; i++) {
        bool last = i + 1 == plan->count && !plan->append_comment;
        const rt_buf_t * rebuilt = &plan->rebuilt[i];
        uint32_t len = rebuilt->data ? (uint32_t) rebuilt->len : plan->blocks[i].len;
        uint8_t hdr[4] = { (uint8_t) (plan->blocks[i].type | (last ? 0x80 : 0)),
                           (uint8_t) (len >> 16), (uint8_t) (len >> 8), (uint8_t) len };
        if (fwrite(hdr, 1, 4, out) != 4) return false;
        bool ok = rebuilt->data ? fwrite(rebuilt->data, 1, len, out) == len
                                : rt_copy_range(in, plan->blocks[i].data_off, len, out);
        if (!ok) return false;
    }
    if (plan->append_comment) {
        uint32_t len = (uint32_t) plan->new_comment.len;
        uint8_t hdr[4] = { (uint8_t) (4 | 0x80), (uint8_t) (len >> 16), (uint8_t) (len >> 8), (uint8_t) len };
        if (fwrite(hdr, 1, 4, out) != 4 || fwrite(plan->new_comment.data, 1, len, out) != len) return false;
    }
    return rt_copy_range(in, audio_start, file_size - (uint64_t) audio_start, out);
}

static void flac_free_plan(flac_plan_t * plan) {
    if (plan->rebuilt) {
        for (size_t i = 0; i < plan->count; i++) rt_buf_free(&plan->rebuilt[i]);
        free(plan->rebuilt);
    }
    free(plan->blocks);
    rt_buf_free(&plan->new_comment);
}

rating_tags_result_t rt_flac_write_rating(const char * path, int stars) {
    FILE * in = fopen(path, "rb");
    if (!in) return RATING_TAGS_ERROR;
    flac_plan_t plan = { 0 };
    off_t prefix_end = 0, audio_start = 0;
    rating_tags_result_t result = RATING_TAGS_ERROR;
    uint64_t file_size = 0;
    uint8_t magic[4];
    if (!rt_file_size(in, &file_size) || !flac_skip_id3_prefix(in, file_size, &prefix_end)) goto done;
    if (!rt_read_exact(in, prefix_end, magic, sizeof(magic))) goto done;
    if (memcmp(magic, "OggS", 4) == 0) { result = RATING_TAGS_UNSUPPORTED; goto done; }
    if (memcmp(magic, "fLaC", 4) != 0) goto done;
    if (!flac_parse_blocks(in, file_size, prefix_end, &plan, &audio_start) || plan.count == 0) goto done;
    bool changed = false;
    if (!flac_prepare_changes(in, &plan, stars, &changed)) goto done;
    if (!changed) { result = RATING_TAGS_UNCHANGED; goto done; }
    rt_out_t out;
    if (!rt_out_open(&out, path)) goto done;
    bool written = flac_write_output(in, file_size, prefix_end, audio_start, &plan, out.f);
    if (written) { fclose(in); in = NULL; }
    if (written && rt_out_commit(&out)) result = RATING_TAGS_CHANGED;
    else rt_out_abort(&out);
done:
    flac_free_plan(&plan);
    if (in) fclose(in);
    return result;
}
