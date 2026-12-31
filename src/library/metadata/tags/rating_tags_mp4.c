#define _FILE_OFFSET_BITS 64
#include "rating_tags_internal.h"

#include <stdlib.h>
#include <string.h>

#define MP4_MAX_MOOV_BYTES (64U * 1024U * 1024U)
#define MP4_MEAN_NAME "com.apple.iTunes"
#define MP4_TAG_NAME "FMPS_RATING"

typedef struct {
    const uint8_t * type;
    size_t header;
    size_t total;
} mp4_box_t;

typedef struct {
    bool has_udta, has_meta, has_ilst;
    size_t udta_off, meta_off, ilst_off;
    mp4_box_t udta, meta, ilst;
} mp4_chain_t;

static bool mp4_type_eq(const uint8_t * type, const char * name) {
    return memcmp(type, name, 4) == 0;
}

static bool mp4_next_box(const uint8_t * buf, size_t end, size_t * pos, mp4_box_t * out) {
    if (*pos > end || end - *pos < 8) return false;
    const uint8_t * p = buf + *pos;
    uint64_t size = load_be32(p);
    size_t hdr = 8;
    if (size == 1) {
        if (end - *pos < 16) return false;
        size = load_be64(p + 8);
        hdr = 16;
    } else if (size == 0) {
        size = end - *pos;
    }
    if (size < hdr || size > end - *pos) return false;
    out->type = p + 4;
    out->header = hdr;
    out->total = (size_t) size;
    *pos += (size_t) size;
    return true;
}

static bool mp4_begin_box(rt_buf_t * out, const char * type, size_t * box_pos) {
    *box_pos = out->len;
    uint8_t hdr[8] = { 0 };
    memcpy(hdr + 4, type, 4);
    return rt_buf_append(out, hdr, sizeof(hdr));
}

static bool mp4_end_box(rt_buf_t * out, size_t box_pos) {
    if (box_pos > out->len || out->len - box_pos > UINT32_MAX) return false;
    rt_store_be32(out->data + box_pos, (uint32_t) (out->len - box_pos));
    return true;
}

static int mp4_find_box_range(const uint8_t * buf, size_t start, size_t end, const char * type,
                              size_t * found_off, mp4_box_t * found) {
    size_t pos = start;
    while (pos < end) {
        size_t box_off = pos;
        mp4_box_t b;
        if (!mp4_next_box(buf, end, &pos, &b)) return -1;
        if (mp4_type_eq(b.type, type)) {
            *found_off = box_off;
            *found = b;
            return 1;
        }
    }
    return 0;
}

static int mp4_locate_chain(const uint8_t * moov, size_t total, size_t hdr, mp4_chain_t * c) {
    memset(c, 0, sizeof(*c));
    int r = mp4_find_box_range(moov, hdr, total, "udta", &c->udta_off, &c->udta);
    if (r <= 0) return r;
    c->has_udta = true;
    size_t u_start = c->udta_off + c->udta.header;
    size_t u_end = c->udta_off + c->udta.total;
    r = mp4_find_box_range(moov, u_start, u_end, "meta", &c->meta_off, &c->meta);
    if (r <= 0) return r;
    c->has_meta = true;
    if (c->meta.total < c->meta.header + 4) return -1;
    size_t m_start = c->meta_off + c->meta.header + 4;
    size_t m_end = c->meta_off + c->meta.total;
    r = mp4_find_box_range(moov, m_start, m_end, "ilst", &c->ilst_off, &c->ilst);
    if (r <= 0) return r;
    c->has_ilst = true;
    return 1;
}

static bool mp4_freeform_matches(const uint8_t * buf, size_t item_off, const mp4_box_t * item,
                                 int stars, bool * is_rating, bool * exact) {
    *is_rating = false;
    *exact = false;
    if (!mp4_type_eq(item->type, "----")) return true;
    size_t end = item_off + item->total;
    size_t pos = item_off + item->header;
    bool mean_ok = false, name_ok = false, exact_value = false;
    const char * text = rt_rating_text(stars);
    size_t text_len = strlen(text);
    while (pos < end) {
        size_t cstart = pos;
        mp4_box_t c;
        if (!mp4_next_box(buf, end, &pos, &c)) return false;
        size_t poff = cstart + c.header;
        size_t plen = c.total - c.header;
        if (mp4_type_eq(c.type, "mean")) {
            size_t nlen = sizeof(MP4_MEAN_NAME) - 1;
            if (plen >= 4 && plen - 4 == nlen && memcmp(buf + poff + 4, MP4_MEAN_NAME, nlen) == 0)
                mean_ok = true;
        } else if (mp4_type_eq(c.type, "name")) {
            size_t nlen = sizeof(MP4_TAG_NAME) - 1;
            if (plen >= 4 && plen - 4 == nlen && memcmp(buf + poff + 4, MP4_TAG_NAME, nlen) == 0)
                name_ok = true;
        } else if (mp4_type_eq(c.type, "data") && stars > 0 && plen >= 8 &&
                   plen - 8 == text_len && memcmp(buf + poff + 8, text, text_len) == 0) {
            exact_value = true;
        }
    }
    *is_rating = mean_ok && name_ok;
    *exact = *is_rating && exact_value;
    return true;
}

static bool mp4_scan_ilst(const uint8_t * buf, size_t start, size_t end, int stars,
                          rt_buf_t * kept_items, int * rating_count, int * exact_count) {
    size_t pos = start;
    while (pos < end) {
        size_t item_off = pos;
        mp4_box_t item;
        if (!mp4_next_box(buf, end, &pos, &item)) return false;
        bool is_rating = false, exact = false;
        if (!mp4_freeform_matches(buf, item_off, &item, stars, &is_rating, &exact)) return false;
        if (is_rating) {
            (*rating_count)++;
            if (exact) (*exact_count)++;
        } else if (!rt_buf_append(kept_items, buf + item_off, pos - item_off)) {
            return false;
        }
    }
    return true;
}

static bool mp4_append_typed_box(rt_buf_t * out, const char * type, const char * text) {
    size_t pos;
    return mp4_begin_box(out, type, &pos) && rt_buf_put_be32(out, 0) &&
           rt_buf_append(out, text, strlen(text)) && mp4_end_box(out, pos);
}

static bool mp4_build_ilst(rt_buf_t * out, const rt_buf_t * kept_items, int stars) {
    size_t pos;
    if (!mp4_begin_box(out, "ilst", &pos)) return false;
    if (!rt_buf_append(out, kept_items->data, kept_items->len)) return false;
    if (stars > 0) {
        size_t item_pos;
        if (!mp4_begin_box(out, "----", &item_pos)) return false;
        if (!mp4_append_typed_box(out, "mean", MP4_MEAN_NAME)) return false;
        if (!mp4_append_typed_box(out, "name", MP4_TAG_NAME)) return false;
        size_t data_pos;
        if (!mp4_begin_box(out, "data", &data_pos)) return false;
        if (!rt_buf_put_be32(out, 1) || !rt_buf_put_be32(out, 0)) return false;
        if (!rt_buf_append(out, rt_rating_text(stars), strlen(rt_rating_text(stars)))) return false;
        if (!mp4_end_box(out, data_pos) || !mp4_end_box(out, item_pos)) return false;
    }
    return mp4_end_box(out, pos);
}

static bool mp4_replace_child(const uint8_t * src, size_t src_len, size_t prefix_len,
                              const char * box_type, const char * child_type,
                              const uint8_t * repl, size_t repl_len, rt_buf_t * out) {
    if (src_len < prefix_len) return false;
    size_t hdr_pos;
    if (!mp4_begin_box(out, box_type, &hdr_pos)) return false;
    if (!rt_buf_append(out, src, prefix_len)) return false;
    bool placed = false;
    size_t pos = prefix_len;
    while (pos < src_len) {
        size_t start = pos;
        mp4_box_t b;
        if (!mp4_next_box(src, src_len, &pos, &b)) return false;
        if (!placed && mp4_type_eq(b.type, child_type)) {
            if (repl && repl_len && !rt_buf_append(out, repl, repl_len)) return false;
            placed = true;
            continue;
        }
        if (!rt_buf_append(out, src + start, pos - start)) return false;
    }
    if (!placed && repl && repl_len && !rt_buf_append(out, repl, repl_len)) return false;
    return mp4_end_box(out, hdr_pos);
}

static bool mp4_build_meta_fresh(const rt_buf_t * ilst, rt_buf_t * out) {
    size_t pos, hdlr_pos;
    if (!mp4_begin_box(out, "meta", &pos) || !rt_buf_put_be32(out, 0)) return false;
    if (!mp4_begin_box(out, "hdlr", &hdlr_pos)) return false;
    uint8_t payload[25] = { 0 };
    memcpy(payload + 8, "mdir", 4);
    if (!rt_buf_append(out, payload, sizeof(payload)) || !mp4_end_box(out, hdlr_pos)) return false;
    if (!rt_buf_append(out, ilst->data, ilst->len)) return false;
    return mp4_end_box(out, pos);
}

static bool mp4_build_moov(const uint8_t * raw, size_t raw_len, const mp4_chain_t * chain,
                           size_t moov_hdr, const rt_buf_t * ilst, rt_buf_t * out) {
    rt_buf_t meta = { 0 }, udta = { 0 };
    bool ok;
    if (chain->has_meta) {
        const uint8_t * mp = raw + chain->meta_off + chain->meta.header;
        size_t ml = chain->meta.total - chain->meta.header;
        if (ml < 4) return false;
        ok = mp4_replace_child(mp, ml, 4, "meta", "ilst", ilst->data, ilst->len, &meta);
    } else {
        ok = mp4_build_meta_fresh(ilst, &meta);
    }
    if (ok) {
        if (chain->has_udta) {
            const uint8_t * up = raw + chain->udta_off + chain->udta.header;
            size_t ul = chain->udta.total - chain->udta.header;
            ok = mp4_replace_child(up, ul, 0, "udta", "meta", meta.data, meta.len, &udta);
        } else {
            size_t pos;
            ok = mp4_begin_box(&udta, "udta", &pos) && rt_buf_append(&udta, meta.data, meta.len) &&
                 mp4_end_box(&udta, pos);
        }
    }
    rt_buf_free(&meta);
    if (ok) ok = mp4_replace_child(raw + moov_hdr, raw_len - moov_hdr, 0, "moov", "udta",
                                   udta.data, udta.len, out);
    rt_buf_free(&udta);
    return ok;
}

static bool mp4_patch_offset_table(uint8_t * buf, size_t payload_off, size_t payload_len, bool wide,
                                   uint64_t old_end, int64_t delta) {
    if (payload_len < 8) return false;
    uint32_t count = load_be32(buf + payload_off + 4);
    size_t width = wide ? 8 : 4;
    if ((uint64_t) count * width > payload_len - 8) return false;
    for (uint32_t i = 0; i < count; i++) {
        size_t off = payload_off + 8 + (size_t) i * width;
        uint64_t v = wide ? load_be64(buf + off) : load_be32(buf + off);
        if (v < old_end) continue;
        if (v > (uint64_t) INT64_MAX) return false;
        int64_t nv = (int64_t) v + delta;
        if (nv < 0 || (!wide && (uint64_t) nv > UINT32_MAX)) return false;
        if (wide) rt_store_be64(buf + off, (uint64_t) nv);
        else rt_store_be32(buf + off, (uint32_t) nv);
    }
    return true;
}

static bool mp4_patch_offsets(uint8_t * buf, size_t start, size_t len, int depth,
                              uint64_t old_end, int64_t delta) {
    static const char * const path[4] = { "trak", "mdia", "minf", "stbl" };
    size_t pos = start, end = start + len;
    while (pos < end) {
        size_t box_start = pos;
        mp4_box_t b;
        if (!mp4_next_box(buf, end, &pos, &b)) return false;
        size_t poff = box_start + b.header;
        size_t plen = b.total - b.header;
        if (depth < 4) {
            if (mp4_type_eq(b.type, path[depth]) &&
                !mp4_patch_offsets(buf, poff, plen, depth + 1, old_end, delta))
                return false;
        } else if (mp4_type_eq(b.type, "stco")) {
            if (!mp4_patch_offset_table(buf, poff, plen, false, old_end, delta)) return false;
        } else if (mp4_type_eq(b.type, "co64")) {
            if (!mp4_patch_offset_table(buf, poff, plen, true, old_end, delta)) return false;
        }
    }
    return true;
}

static int mp4_find_moov(FILE * in, uint64_t file_size, uint64_t * moov_off, uint64_t * moov_size) {
    uint64_t pos = 0;
    while (pos <= file_size && file_size - pos >= 8) {
        uint8_t hdr[8];
        if (!rt_read_exact(in, (off_t) pos, hdr, sizeof(hdr))) return -1;
        uint64_t size = load_be32(hdr);
        size_t hlen = 8;
        if (size == 1) {
            if (file_size - pos < 16) return -1;
            uint8_t ext[8];
            if (!rt_read_exact(in, (off_t) (pos + 8), ext, sizeof(ext))) return -1;
            size = load_be64(ext);
            hlen = 16;
        } else if (size == 0) {
            size = file_size - pos;
        }
        if (size < hlen || size > file_size - pos) return -1;
        if (memcmp(hdr + 4, "moov", 4) == 0) {
            *moov_off = pos;
            *moov_size = size;
            return 1;
        }
        pos += size;
    }
    return 0;
}

static bool mp4_read_region(FILE * in, uint64_t off, uint64_t len, rt_buf_t * out) {
    if (len > SIZE_MAX || !rt_buf_reserve(out, (size_t) len)) return false;
    if (len && !rt_read_exact(in, (off_t) off, out->data, (size_t) len)) return false;
    out->len = (size_t) len;
    return true;
}

rating_tags_result_t rt_mp4_write_rating(const char * path, int stars) {
    FILE * in = fopen(path, "rb");
    if (!in) return RATING_TAGS_ERROR;
    uint64_t file_size = 0, moov_off = 0, moov_size = 0;
    rt_buf_t moov_raw = { 0 }, kept = { 0 }, new_ilst = { 0 }, new_moov = { 0 };
    mp4_box_t first = { 0 };
    mp4_chain_t chain;
    rating_tags_result_t result = RATING_TAGS_ERROR;
    int rating_count = 0, exact_count = 0;
    if (!rt_file_size(in, &file_size)) goto done;
    int found = mp4_find_moov(in, file_size, &moov_off, &moov_size);
    if (found < 0) goto done;
    if (found == 0) { result = RATING_TAGS_UNSUPPORTED; goto done; }
    if (moov_size > MP4_MAX_MOOV_BYTES || !mp4_read_region(in, moov_off, moov_size, &moov_raw))
        goto done;
    size_t end_pos = 0;
    if (!mp4_next_box(moov_raw.data, moov_raw.len, &end_pos, &first) ||
        !mp4_type_eq(first.type, "moov") || first.total != moov_raw.len)
        goto done;
    int cr = mp4_locate_chain(moov_raw.data, moov_raw.len, first.header, &chain);
    if (cr < 0) goto done;
    if (chain.has_ilst) {
        size_t istart = chain.ilst_off + chain.ilst.header;
        size_t iend = chain.ilst_off + chain.ilst.total;
        if (!mp4_scan_ilst(moov_raw.data, istart, iend, stars, &kept, &rating_count, &exact_count))
            goto done;
    }
    bool needs = stars == 0 ? rating_count > 0 : !(rating_count == 1 && exact_count == 1);
    if (!needs) { result = RATING_TAGS_UNCHANGED; goto done; }
    if (!mp4_build_ilst(&new_ilst, &kept, stars)) goto done;
    if (!mp4_build_moov(moov_raw.data, moov_raw.len, &chain, first.header, &new_ilst, &new_moov))
        goto done;
    int64_t delta = (int64_t) new_moov.len - (int64_t) moov_raw.len;
    uint64_t old_end = moov_off + moov_raw.len;
    if (delta != 0 && !mp4_patch_offsets(new_moov.data, 8, new_moov.len - 8, 0, old_end, delta))
        goto done;
    rt_out_t out;
    if (!rt_out_open(&out, path)) goto done;
    bool ok = rt_copy_range(in, 0, (uint64_t) moov_off, out.f) &&
              fwrite(new_moov.data, 1, new_moov.len, out.f) == new_moov.len &&
              rt_copy_range(in, (off_t) old_end, file_size - old_end, out.f);
    if (ok) { fclose(in); in = NULL; }
    if (ok && rt_out_commit(&out)) result = RATING_TAGS_CHANGED;
    else rt_out_abort(&out);
done:
    rt_buf_free(&new_moov);
    rt_buf_free(&new_ilst);
    rt_buf_free(&kept);
    rt_buf_free(&moov_raw);
    if (in) fclose(in);
    return result;
}
