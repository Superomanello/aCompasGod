#define _FILE_OFFSET_BITS 64
#include "rating_tags_internal.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define APE_FOOTER_LEN 32U
#define APE_VERSION_2000 2000U
#define APE_FLAG_HAS_HEADER (1U << 31)
#define APE_FLAG_IS_HEADER (1U << 29)
#define APE_MAX_TAG_BYTES (64U * 1024U * 1024U)

typedef struct {
    bool found;
    uint64_t region_start;
    uint64_t tag_end;
    uint64_t items_start;
    uint64_t items_len;
} ape_loc_t;

typedef enum { APE_LOC_NONE, APE_LOC_FOUND, APE_LOC_UNSUPPORTED, APE_LOC_ERROR } ape_loc_state_t;

static ape_loc_state_t ape_parse_footer(const uint8_t footer[APE_FOOTER_LEN], uint64_t effective_end,
                                        ape_loc_t * loc) {
    uint32_t version = load_le32(footer + 8);
    uint32_t tag_size = load_le32(footer + 12);
    uint32_t flags = load_le32(footer + 20);
    if (version != APE_VERSION_2000) return APE_LOC_UNSUPPORTED;
    if (tag_size < APE_FOOTER_LEN || (uint64_t) tag_size > effective_end) return APE_LOC_ERROR;
    uint64_t items_start = effective_end - tag_size;
    loc->found = true;
    loc->items_start = items_start;
    loc->items_len = tag_size - APE_FOOTER_LEN;
    loc->tag_end = effective_end;
    loc->region_start = items_start;
    if (flags & APE_FLAG_HAS_HEADER) {
        if (items_start < APE_FOOTER_LEN) return APE_LOC_ERROR;
        loc->region_start = items_start - APE_FOOTER_LEN;
    }
    return APE_LOC_FOUND;
}

static ape_loc_state_t ape_locate(FILE * in, uint64_t file_size, ape_loc_t * loc,
                                  uint64_t * id3v1_tail) {
    memset(loc, 0, sizeof(*loc));
    *id3v1_tail = 0;
    uint64_t effective_end = file_size;
    if (file_size >= 128) {
        uint8_t magic[3];
        if (!rt_read_exact(in, (off_t) (file_size - 128), magic, sizeof(magic))) return APE_LOC_ERROR;
        if (memcmp(magic, "TAG", 3) == 0) {
            *id3v1_tail = 128;
            effective_end = file_size - 128;
        }
    }
    if (effective_end >= APE_FOOTER_LEN) {
        uint8_t footer[APE_FOOTER_LEN];
        if (!rt_read_exact(in, (off_t) (effective_end - APE_FOOTER_LEN), footer, sizeof(footer)))
            return APE_LOC_ERROR;
        if (memcmp(footer, "APETAGEX", 8) == 0) return ape_parse_footer(footer, effective_end, loc);
    }
    if (file_size >= APE_FOOTER_LEN) {
        uint8_t head[APE_FOOTER_LEN];
        if (!rt_read_exact(in, 0, head, sizeof(head))) return APE_LOC_ERROR;
        if (memcmp(head, "APETAGEX", 8) == 0 && (load_le32(head + 20) & APE_FLAG_IS_HEADER))
            return APE_LOC_UNSUPPORTED;
    }
    loc->tag_end = effective_end;
    loc->region_start = effective_end;
    return APE_LOC_NONE;
}

static bool ape_scan_items(const uint8_t * data, size_t len, int stars, rt_buf_t * kept,
                           int * rating_count, int * exact, uint32_t * item_count) {
    const char * text = rt_rating_text(stars);
    size_t text_len = strlen(text);
    size_t pos = 0;
    while (pos < len) {
        size_t item_start = pos;
        if (len - pos < 8) return false;
        uint32_t value_len = load_le32(data + pos);
        pos += 8;
        const uint8_t * key = data + pos;
        const uint8_t * nul = memchr(key, 0, len - pos);
        if (!nul) return false;
        size_t key_len = (size_t) (nul - key);
        pos += key_len + 1;
        if (value_len > len - pos) return false;
        (*item_count)++;
        bool drop = key_len == 11 && strncasecmp((const char *) key, "FMPS_RATING", 11) == 0;
        if (drop) {
            (*rating_count)++;
            if (stars > 0 && value_len == text_len && memcmp(data + pos, text, text_len) == 0)
                (*exact)++;
        } else if (!rt_buf_append(kept, data + item_start, pos + value_len - item_start)) {
            return false;
        }
        pos += value_len;
    }
    return true;
}

static bool ape_append_rating_item(rt_buf_t * items, int stars) {
    const char * text = rt_rating_text(stars);
    size_t text_len = strlen(text);
    return rt_buf_put_le32(items, (uint32_t) text_len) && rt_buf_put_le32(items, 0) &&
           rt_buf_append(items, "FMPS_RATING", 12) && rt_buf_append(items, text, text_len);
}

static bool ape_write_part(FILE * out, const rt_buf_t * items, uint32_t item_count, bool header) {
    if (items->len > UINT32_MAX - APE_FOOTER_LEN) return false;
    uint8_t part[APE_FOOTER_LEN] = { 0 };
    memcpy(part, "APETAGEX", 8);
    rt_store_le32(part + 8, APE_VERSION_2000);
    rt_store_le32(part + 12, (uint32_t) items->len + APE_FOOTER_LEN);
    rt_store_le32(part + 16, item_count);
    rt_store_le32(part + 20, header ? (APE_FLAG_HAS_HEADER | APE_FLAG_IS_HEADER) : APE_FLAG_HAS_HEADER);
    if (fwrite(part, 1, sizeof(part), out) != sizeof(part)) return false;
    if (header && items->len && fwrite(items->data, 1, items->len, out) != items->len) return false;
    return true;
}

rating_tags_result_t rt_ape_write_rating(const char * path, int stars) {
    FILE * in = fopen(path, "rb");
    if (!in) return RATING_TAGS_ERROR;
    uint64_t file_size = 0;
    ape_loc_t loc;
    uint64_t id3v1_tail = 0;
    rt_buf_t old_items = { 0 }, new_items = { 0 };
    rating_tags_result_t result = RATING_TAGS_ERROR;
    if (!rt_file_size(in, &file_size)) goto done;
    ape_loc_state_t st = ape_locate(in, file_size, &loc, &id3v1_tail);
    if (st == APE_LOC_UNSUPPORTED) { result = RATING_TAGS_UNSUPPORTED; goto done; }
    if (st == APE_LOC_ERROR) goto done;
    int rating_count = 0, exact = 0;
    uint32_t item_count = 0;
    if (loc.found) {
        if (loc.items_len > APE_MAX_TAG_BYTES || !rt_buf_reserve(&old_items, (size_t) loc.items_len))
            goto done;
        if (loc.items_len > 0 &&
            !rt_read_exact(in, (off_t) loc.items_start, old_items.data, (size_t) loc.items_len))
            goto done;
        old_items.len = (size_t) loc.items_len;
        if (!ape_scan_items(old_items.data, old_items.len, stars, &new_items, &rating_count,
                            &exact, &item_count))
            goto done;
    }
    bool needs = stars == 0 ? rating_count > 0 : !(rating_count == 1 && exact == 1);
    if (!needs) { result = RATING_TAGS_UNCHANGED; goto done; }
    if (stars > 0 && !ape_append_rating_item(&new_items, stars)) goto done;
    uint32_t new_count = item_count - (uint32_t) rating_count + (stars > 0 ? 1U : 0U);
    bool write_tag = new_items.len > 0;
    rt_out_t out;
    if (!rt_out_open(&out, path)) goto done;
    bool ok = rt_copy_range(in, 0, loc.region_start, out.f);
    if (ok && write_tag) {
        ok = ape_write_part(out.f, &new_items, new_count, true) &&
             ape_write_part(out.f, &new_items, new_count, false);
    }
    if (ok) ok = rt_copy_range(in, (off_t) loc.tag_end, file_size - loc.tag_end, out.f);
    if (ok) { fclose(in); in = NULL; }
    if (ok && rt_out_commit(&out)) result = RATING_TAGS_CHANGED;
    else rt_out_abort(&out);
done:
    rt_buf_free(&old_items);
    rt_buf_free(&new_items);
    if (in) fclose(in);
    return result;
}
