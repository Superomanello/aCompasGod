#include "rating_tags_internal.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define VC_RATING_KEY "FMPS_RATING"
#define VC_RATING_KEY_LEN 11

static bool vc_read_u32(const uint8_t * data, size_t len, size_t * pos, uint32_t * out) {
    if (*pos > len || len - *pos < 4) return false;
    *out = load_le32(data + *pos);
    *pos += 4;
    return true;
}

static bool vc_is_rating(const uint8_t * comment, size_t len) {
    return len > VC_RATING_KEY_LEN && strncasecmp((const char *) comment, VC_RATING_KEY, VC_RATING_KEY_LEN) == 0 &&
           comment[VC_RATING_KEY_LEN] == '=';
}

static bool vc_scan(const uint8_t * data, size_t len, size_t prefix_len, uint32_t * vendor_len,
                    size_t * vendor_off, uint32_t * count, uint32_t * rating_count, bool * exact, int stars,
                    size_t * entries_end) {
    size_t pos = prefix_len;
    if (!vc_read_u32(data, len, &pos, vendor_len)) return false;
    if (*vendor_len > len - pos) return false;
    *vendor_off = pos;
    pos += *vendor_len;
    if (!vc_read_u32(data, len, &pos, count)) return false;
    *rating_count = 0;
    *exact = false;
    for (uint32_t i = 0; i < *count; i++) {
        uint32_t entry_len;
        if (!vc_read_u32(data, len, &pos, &entry_len) || entry_len > len - pos) return false;
        const uint8_t * entry = data + pos;
        if (vc_is_rating(entry, entry_len)) {
            (*rating_count)++;
            if (*rating_count == 1 && stars > 0 &&
                rt_rating_text_matches(stars, entry + VC_RATING_KEY_LEN + 1, entry_len - VC_RATING_KEY_LEN - 1))
                *exact = true;
        }
        pos += entry_len;
    }
    *entries_end = pos;
    return true;
}

static bool vc_append_entries(const uint8_t * data, size_t len, size_t start, uint32_t count, rt_buf_t * out) {
    size_t pos = start;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t entry_len;
        if (!vc_read_u32(data, len, &pos, &entry_len) || entry_len > len - pos) return false;
        if (!vc_is_rating(data + pos, entry_len)) {
            if (!rt_buf_put_le32(out, entry_len) || !rt_buf_append(out, data + pos, entry_len)) return false;
        }
        pos += entry_len;
    }
    return true;
}

bool rt_vorbis_comment_rebuild(const uint8_t * data, size_t len, size_t prefix_len, int stars,
                               rt_buf_t * out, bool * changed) {
    *changed = false;
    if (prefix_len > len) return false;
    uint32_t vendor_len, count, rating_count;
    size_t vendor_off, entries_end;
    bool exact;
    if (!vc_scan(data, len, prefix_len, &vendor_len, &vendor_off, &count, &rating_count, &exact, stars,
                 &entries_end))
        return false;
    bool needs = stars == 0 ? rating_count > 0 : !(rating_count == 1 && exact);
    if (!needs) return true;
    if (stars > 0 && rating_count == 0 && count == UINT32_MAX) return false;
    uint32_t new_count = count - rating_count + (stars > 0 ? 1U : 0U);
    if (!rt_buf_append(out, data, prefix_len) || !rt_buf_put_le32(out, vendor_len) ||
        !rt_buf_append(out, data + vendor_off, vendor_len) || !rt_buf_put_le32(out, new_count))
        return false;
    size_t entries_start = vendor_off + vendor_len + 4;
    if (!vc_append_entries(data, len, entries_start, count, out)) return false;
    if (stars > 0) {
        const char * text = rt_rating_text(stars);
        size_t value_len = strlen(text);
        uint32_t comment_len = (uint32_t) (VC_RATING_KEY_LEN + 1 + value_len);
        if (!rt_buf_put_le32(out, comment_len) ||
            !rt_buf_append(out, VC_RATING_KEY "=", VC_RATING_KEY_LEN + 1) ||
            !rt_buf_append(out, text, value_len))
            return false;
    }
    if (entries_end < len && !rt_buf_append(out, data + entries_end, len - entries_end)) return false;
    *changed = true;
    return true;
}
