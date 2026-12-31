#define _FILE_OFFSET_BITS 64
#include "rating_tags_internal.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define CHUNK_ID3_MAX (64U * 1024U * 1024U)

typedef struct {
    bool big_endian;
    bool wav;
    bool rf64;
    bool have_ds64;
    uint64_t data_size64;
    bool have_id3;
    off_t id3_pos;
    uint64_t id3_data_pos;
    uint64_t id3_size;
} iff_walk_t;

typedef struct {
    bool have_id3;
    off_t id3_pos;
    uint64_t id3_data_off;
    uint64_t id3_size;
} dff_walk_t;

static uint32_t chunk_get32(const uint8_t * p, bool big_endian) {
    return big_endian ? load_be32(p) : load_le32(p);
}

static void chunk_put32(uint8_t * p, uint32_t v, bool big_endian) {
    if (big_endian) rt_store_be32(p, v);
    else rt_store_le32(p, v);
}

static uint32_t chunk_synchsafe(const uint8_t * p) {
    return ((uint32_t) (p[0] & 0x7f) << 21) | ((uint32_t) (p[1] & 0x7f) << 14) |
           ((uint32_t) (p[2] & 0x7f) << 7) | (uint32_t) (p[3] & 0x7f);
}

static bool iff_is_id3(const uint8_t id[4], const iff_walk_t * w) {
    if (w->wav) return strncasecmp((const char *) id, "id3 ", 4) == 0;
    return memcmp(id, "ID3 ", 4) == 0;
}

static bool chunk_load_old_id3(FILE * in, uint64_t off, uint64_t size, rt_buf_t * old) {
    if (size == 0) return true;
    if (size > CHUNK_ID3_MAX) return false;
    if (size < 10) return true;
    uint8_t magic[3];
    if (!rt_read_exact(in, (off_t) off, magic, sizeof(magic))) return false;
    if (memcmp(magic, "ID3", 3) != 0) return true;
    if (!rt_buf_reserve(old, (size_t) size)) return false;
    if (!rt_read_exact(in, (off_t) off, old->data, (size_t) size)) return false;
    old->len = (size_t) size;
    return true;
}

static bool chunk_rebuild_id3(FILE * in, uint64_t off, uint64_t size, bool have, int stars,
                              rt_buf_t * rebuilt, bool * changed) {
    rt_buf_t old = { 0 };
    bool ok = !have || chunk_load_old_id3(in, off, size, &old);
    if (ok) ok = rt_id3_rating_rebuild(old.len ? old.data : NULL, old.len, stars, rebuilt, changed);
    rt_buf_free(&old);
    return ok;
}

/* ---- RIFF/WAVE и FORM/AIFF/AIFC ---- */

static bool iff_read_chunk_meta(FILE * in, off_t pos, uint64_t file_size, const iff_walk_t * w,
                                uint8_t hdr[8], uint64_t * size_out, uint64_t * raw_out) {
    uint64_t avail = file_size - (uint64_t) pos;
    if (avail < 8 || !rt_read_exact(in, pos, hdr, 8)) return false;
    uint64_t size = chunk_get32(hdr + 4, w->big_endian);
    if (w->rf64 && memcmp(hdr, "data", 4) == 0 && size == 0xFFFFFFFFU) {
        if (!w->have_ds64) return false;
        size = w->data_size64;
    }
    if (size > avail - 8) return false;
    uint64_t raw = 8 + size;
    if ((size & 1) && raw + 1 <= avail) raw++;
    *size_out = size;
    *raw_out = raw;
    return true;
}

static bool iff_scan(FILE * in, uint64_t file_size, iff_walk_t * w) {
    off_t pos = 12;
    while ((uint64_t) pos < file_size) {
        uint8_t hdr[8];
        uint64_t size = 0, raw = 0;
        if (!iff_read_chunk_meta(in, pos, file_size, w, hdr, &size, &raw)) return false;
        if (w->wav && memcmp(hdr, "ds64", 4) == 0 && size >= 16) {
            uint8_t ds[16];
            if (!rt_read_exact(in, pos + 8, ds, sizeof(ds))) return false;
            w->data_size64 = load_le64(ds + 8);
            w->have_ds64 = true;
        }
        if (!w->have_id3 && iff_is_id3(hdr, w)) {
            w->have_id3 = true;
            w->id3_pos = pos;
            w->id3_data_pos = (uint64_t) pos + 8;
            w->id3_size = size;
        }
        pos += (off_t) raw;
    }
    return (uint64_t) pos == file_size;
}

static bool iff_write_id3_chunk(FILE * out, const iff_walk_t * w, const rt_buf_t * tag) {
    if (tag->len == 0) return true;
    if (tag->len > UINT32_MAX) return false;
    uint8_t hdr[8];
    memcpy(hdr, w->big_endian ? "ID3 " : "id3 ", 4);
    chunk_put32(hdr + 4, (uint32_t) tag->len, w->big_endian);
    if (fwrite(hdr, 1, sizeof(hdr), out) != sizeof(hdr)) return false;
    if (fwrite(tag->data, 1, tag->len, out) != tag->len) return false;
    if (tag->len & 1) {
        uint8_t pad = 0;
        if (fwrite(&pad, 1, 1, out) != 1) return false;
    }
    return true;
}

static bool iff_patch_header(FILE * out, const iff_walk_t * w, uint64_t out_size,
                             uint64_t ds64_data_off) {
    if (out_size < 8) return false;
    if (w->rf64) {
        if (!w->have_ds64 || ds64_data_off == 0) return false;
        uint8_t sz[8];
        rt_store_le64(sz, out_size - 8);
        return rt_write_at(out, (off_t) ds64_data_off, sz, sizeof(sz));
    }
    if (out_size - 8 > UINT32_MAX) return false;
    uint8_t sz[4];
    chunk_put32(sz, (uint32_t) (out_size - 8), w->big_endian);
    return rt_write_at(out, 4, sz, sizeof(sz));
}

static bool iff_write_output(FILE * in, uint64_t file_size, const iff_walk_t * w,
                             const rt_buf_t * tag, FILE * out) {
    uint8_t head[12] = { 0 };
    memcpy(head, w->big_endian ? "FORM" : (w->rf64 ? "RF64" : "RIFF"), 4);
    if (!rt_read_exact(in, 8, head + 8, 4)) return false;
    if (w->rf64) rt_store_le32(head + 4, 0xFFFFFFFFU);
    if (fwrite(head, 1, sizeof(head), out) != sizeof(head)) return false;
    bool wrote_tag = false;
    uint64_t ds64_data_off = 0;
    off_t pos = 12;
    while ((uint64_t) pos < file_size) {
        uint8_t hdr[8];
        uint64_t size = 0, raw = 0;
        if (!iff_read_chunk_meta(in, pos, file_size, w, hdr, &size, &raw)) return false;
        bool is_id3 = iff_is_id3(hdr, w);
        if (w->wav && memcmp(hdr, "ds64", 4) == 0) ds64_data_off = (uint64_t) ftello(out) + 8;
        if (is_id3) {
            if (w->have_id3 && pos == w->id3_pos) {
                if (!iff_write_id3_chunk(out, w, tag)) return false;
                wrote_tag = true;
            }
        } else if (!rt_copy_range(in, pos, raw, out)) {
            return false;
        }
        pos += (off_t) raw;
    }
    if (!wrote_tag && !w->have_id3 && tag->len > 0 && !iff_write_id3_chunk(out, w, tag)) return false;
    off_t end = ftello(out);
    if (end < 0) return false;
    return iff_patch_header(out, w, (uint64_t) end, ds64_data_off);
}

static rating_tags_result_t iff_process(const char * path, bool aiff, int stars) {
    FILE * in = fopen(path, "rb");
    if (!in) return RATING_TAGS_ERROR;
    uint64_t file_size = 0;
    uint8_t head[12];
    iff_walk_t w = { 0 };
    w.big_endian = aiff;
    w.wav = !aiff;
    rt_buf_t tag = { 0 };
    rating_tags_result_t result = RATING_TAGS_ERROR;
    if (!rt_file_size(in, &file_size) || file_size < 12 || !rt_read_exact(in, 0, head, 12)) goto done;
    if (aiff) {
        bool form_ok = memcmp(head, "FORM", 4) == 0 &&
                       (memcmp(head + 8, "AIFF", 4) == 0 || memcmp(head + 8, "AIFC", 4) == 0);
        if (!form_ok) { result = RATING_TAGS_UNSUPPORTED; goto done; }
    } else {
        bool riff_ok = memcmp(head + 8, "WAVE", 4) == 0 &&
                       (memcmp(head, "RIFF", 4) == 0 || memcmp(head, "RF64", 4) == 0);
        if (!riff_ok) { result = RATING_TAGS_UNSUPPORTED; goto done; }
        w.rf64 = memcmp(head, "RF64", 4) == 0;
    }
    if (!iff_scan(in, file_size, &w)) goto done;
    bool changed = false;
    if (!chunk_rebuild_id3(in, w.id3_data_pos, w.id3_size, w.have_id3, stars, &tag, &changed)) goto done;
    if (!changed) { result = RATING_TAGS_UNCHANGED; goto done; }
    rt_out_t out;
    if (!rt_out_open(&out, path)) goto done;
    bool ok = iff_write_output(in, file_size, &w, &tag, out.f);
    if (ok) { fclose(in); in = NULL; }
    if (ok && rt_out_commit(&out)) result = RATING_TAGS_CHANGED;
    else rt_out_abort(&out);
done:
    rt_buf_free(&tag);
    if (in) fclose(in);
    return result;
}

rating_tags_result_t rt_wav_write_rating(const char * path, int stars) {
    return iff_process(path, false, stars);
}

rating_tags_result_t rt_aiff_write_rating(const char * path, int stars) {
    return iff_process(path, true, stars);
}

/* ---- DSF: тег ID3v2 лежит по metadataPointer в конце файла ---- */

static bool dsf_read_existing(FILE * in, uint64_t file_size, uint64_t meta_ptr, rt_buf_t * old,
                              uint64_t * old_len) {
    *old_len = 0;
    if (meta_ptr == 0) return true;
    if (meta_ptr < 28 || meta_ptr > file_size || file_size - meta_ptr < 10) return false;
    uint8_t ih[10];
    if (!rt_read_exact(in, (off_t) meta_ptr, ih, sizeof(ih))) return false;
    if (memcmp(ih, "ID3", 3) != 0 || ih[3] < 3 || ih[3] > 4) return false;
    uint32_t tsize = chunk_synchsafe(ih + 6);
    uint64_t total = 10U + tsize;
    if (tsize == 0 || total > file_size - meta_ptr || total > CHUNK_ID3_MAX) return false;
    if (!rt_buf_reserve(old, (size_t) total)) return false;
    if (!rt_read_exact(in, (off_t) meta_ptr, old->data, (size_t) total)) return false;
    old->len = (size_t) total;
    *old_len = total;
    return true;
}

rating_tags_result_t rt_dsf_write_rating(const char * path, int stars) {
    FILE * in = fopen(path, "rb");
    if (!in) return RATING_TAGS_ERROR;
    uint64_t file_size = 0;
    uint8_t head[28];
    rt_buf_t old = { 0 }, tag = { 0 };
    rating_tags_result_t result = RATING_TAGS_ERROR;
    uint64_t old_tag_len = 0;
    if (!rt_file_size(in, &file_size) || file_size < 28 || !rt_read_exact(in, 0, head, 28)) goto done;
    if (memcmp(head, "DSD ", 4) != 0) { result = RATING_TAGS_UNSUPPORTED; goto done; }
    uint64_t meta_ptr = load_le64(head + 20);
    if (meta_ptr > file_size) goto done;
    if (!dsf_read_existing(in, file_size, meta_ptr, &old, &old_tag_len)) goto done;
    bool changed = false;
    if (!rt_id3_rating_rebuild(old.len ? old.data : NULL, old.len, stars, &tag, &changed)) goto done;
    if (!changed) { result = RATING_TAGS_UNCHANGED; goto done; }
    uint64_t content_end = meta_ptr ? meta_ptr : file_size;
    uint64_t trailing_off = meta_ptr ? meta_ptr + old_tag_len : file_size;
    uint64_t trailing_len = file_size - trailing_off;
    uint64_t new_size = content_end + (uint64_t) tag.len + trailing_len;
    rt_store_le64(head + 12, new_size);
    rt_store_le64(head + 20, tag.len ? content_end : 0);
    rt_out_t out;
    if (!rt_out_open(&out, path)) goto done;
    bool ok = fwrite(head, 1, sizeof(head), out.f) == sizeof(head) &&
              rt_copy_range(in, 28, content_end - 28, out.f) &&
              (tag.len == 0 || fwrite(tag.data, 1, tag.len, out.f) == tag.len) &&
              rt_copy_range(in, (off_t) trailing_off, trailing_len, out.f);
    if (ok) { fclose(in); in = NULL; }
    if (ok && rt_out_commit(&out)) result = RATING_TAGS_CHANGED;
    else rt_out_abort(&out);
done:
    rt_buf_free(&tag);
    rt_buf_free(&old);
    if (in) fclose(in);
    return result;
}

/* ---- DFF (DSDIFF): 64-битные big-endian размеры, верхнеуровневый чанк "ID3 " ---- */

static bool dff_chunk_meta(FILE * in, off_t pos, uint64_t file_size, uint8_t id[4],
                           uint64_t * size_out, uint64_t * raw_out) {
    uint64_t avail = file_size - (uint64_t) pos;
    if (avail < 12) return false;
    uint8_t hdr[12];
    if (!rt_read_exact(in, pos, hdr, sizeof(hdr))) return false;
    uint64_t size = load_be64(hdr + 4);
    if (size > avail - 12) return false;
    uint64_t raw = 12 + size;
    if ((size & 1) && raw + 1 <= avail) raw++;
    memcpy(id, hdr, 4);
    *size_out = size;
    *raw_out = raw;
    return true;
}

static bool dff_scan(FILE * in, uint64_t file_size, dff_walk_t * w) {
    off_t pos = 16;
    while ((uint64_t) pos < file_size) {
        uint8_t id[4];
        uint64_t size = 0, raw = 0;
        if (!dff_chunk_meta(in, pos, file_size, id, &size, &raw)) return false;
        if (!w->have_id3 && memcmp(id, "ID3 ", 4) == 0) {
            w->have_id3 = true;
            w->id3_pos = pos;
            w->id3_data_off = (uint64_t) pos + 12;
            w->id3_size = size;
        }
        pos += (off_t) raw;
    }
    return true;
}

static bool dff_write_tag(FILE * out, const rt_buf_t * tag) {
    if (tag->len == 0) return true;
    uint8_t hdr[12];
    memcpy(hdr, "ID3 ", 4);
    rt_store_be64(hdr + 4, (uint64_t) tag->len);
    if (fwrite(hdr, 1, sizeof(hdr), out) != sizeof(hdr)) return false;
    if (fwrite(tag->data, 1, tag->len, out) != tag->len) return false;
    if (tag->len & 1) {
        uint8_t pad = 0;
        if (fwrite(&pad, 1, 1, out) != 1) return false;
    }
    return true;
}

static bool dff_write_output(FILE * in, uint64_t file_size, const dff_walk_t * w,
                             const rt_buf_t * tag, FILE * out) {
    uint8_t head[16] = { 0 };
    memcpy(head, "FRM8", 4);
    if (!rt_read_exact(in, 12, head + 12, 4)) return false;
    if (fwrite(head, 1, sizeof(head), out) != sizeof(head)) return false;
    bool wrote_tag = false;
    off_t pos = 16;
    while ((uint64_t) pos < file_size) {
        uint8_t id[4];
        uint64_t size = 0, raw = 0;
        if (!dff_chunk_meta(in, pos, file_size, id, &size, &raw)) return false;
        if (memcmp(id, "ID3 ", 4) == 0) {
            if (w->have_id3 && pos == w->id3_pos) {
                if (!dff_write_tag(out, tag)) return false;
                wrote_tag = true;
            }
        } else if (!rt_copy_range(in, pos, raw, out)) {
            return false;
        }
        pos += (off_t) raw;
    }
    if (!wrote_tag && !w->have_id3 && tag->len > 0 && !dff_write_tag(out, tag)) return false;
    off_t end = ftello(out);
    if (end < 12) return false;
    uint8_t sz[8];
    rt_store_be64(sz, (uint64_t) end - 12);
    return rt_write_at(out, 4, sz, sizeof(sz));
}

rating_tags_result_t rt_dff_write_rating(const char * path, int stars) {
    FILE * in = fopen(path, "rb");
    if (!in) return RATING_TAGS_ERROR;
    uint64_t file_size = 0;
    uint8_t head[16];
    dff_walk_t w = { 0 };
    rt_buf_t tag = { 0 };
    rating_tags_result_t result = RATING_TAGS_ERROR;
    if (!rt_file_size(in, &file_size) || file_size < 16 || !rt_read_exact(in, 0, head, sizeof(head)))
        goto done;
    if (memcmp(head, "FRM8", 4) != 0 || memcmp(head + 12, "DSD ", 4) != 0) {
        result = RATING_TAGS_UNSUPPORTED;
        goto done;
    }
    if (!dff_scan(in, file_size, &w)) goto done;
    bool changed = false;
    if (!chunk_rebuild_id3(in, w.id3_data_off, w.id3_size, w.have_id3, stars, &tag, &changed))
        goto done;
    if (!changed) { result = RATING_TAGS_UNCHANGED; goto done; }
    rt_out_t out;
    if (!rt_out_open(&out, path)) goto done;
    bool ok = dff_write_output(in, file_size, &w, &tag, out.f);
    if (ok) { fclose(in); in = NULL; }
    if (ok && rt_out_commit(&out)) result = RATING_TAGS_CHANGED;
    else rt_out_abort(&out);
done:
    rt_buf_free(&tag);
    if (in) fclose(in);
    return result;
}
