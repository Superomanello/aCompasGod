#define _FILE_OFFSET_BITS 64
#include "rating_tags_internal.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define ID3_HEADER_LEN 10
#define ID3_FRAME_HEADER_LEN 10
#define ID3_RATING_DESC "FMPS_RATING"
#define ID3_RATING_DESC_LEN 11
#define ID3_POPM_EMAIL "aCompasGod"
#define ID3_POPM_EMAIL_LEN 10
#define ID3_MAX_BUFFERED_TAG (64U * 1024U * 1024U)

typedef struct {
    uint8_t major;
    const uint8_t * body;
    size_t body_len;
    size_t frames_start;
} id3_old_t;

typedef struct {
    int txxx_count, txxx_exact;
    int popm_count, popm_exact;
} id3_probe_t;

typedef enum { ID3_OLD_NONE, ID3_OLD_LOADED, ID3_OLD_UNSUPPORTED, ID3_OLD_ERROR } id3_old_state_t;

static uint32_t id3_synchsafe(const uint8_t * p) {
    return ((uint32_t) (p[0] & 0x7f) << 21) | ((uint32_t) (p[1] & 0x7f) << 14) |
           ((uint32_t) (p[2] & 0x7f) << 7) | (uint32_t) (p[3] & 0x7f);
}

static bool id3_valid_frame_id(const uint8_t * id) {
    for (int i = 0; i < 4; i++) {
        uint8_t c = id[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return false;
    }
    return true;
}

/* Границы строки описания TXXX: длина без терминатора и смещение значения. */
static bool id3_txxx_desc_span(const uint8_t * body, size_t len, size_t * desc_len, size_t * value_off) {
    if (len < 2) return false;
    uint8_t enc = body[0];
    size_t pos = 1;
    if (enc == 1 || enc == 2) {
        while (pos + 1 < len) {
            if (body[pos] == 0 && body[pos + 1] == 0) {
                *desc_len = pos - 1;
                *value_off = pos + 2;
                return true;
            }
            pos += 2;
        }
        return false;
    }
    for (; pos < len; pos++) {
        if (body[pos] == 0) {
            *desc_len = pos - 1;
            *value_off = pos + 1;
            return true;
        }
    }
    return false;
}

static bool id3_ascii_equals_rating(uint32_t cp, size_t index) {
    if (cp >= 'a' && cp <= 'z') cp -= 'a' - 'A';
    return cp == (uint8_t) ID3_RATING_DESC[index];
}

static bool id3_desc_is_rating(const uint8_t * body, size_t desc_off, size_t desc_len) {
    uint8_t enc = body[0];
    const uint8_t * d = body + desc_off;
    if (enc == 1 || enc == 2) {
        bool be = enc == 2;
        if (enc == 1 && desc_len >= 2) {
            if (d[0] == 0xFE && d[1] == 0xFF) { be = true; d += 2; desc_len -= 2; }
            else if (d[0] == 0xFF && d[1] == 0xFE) { be = false; d += 2; desc_len -= 2; }
        }
        if (desc_len != ID3_RATING_DESC_LEN * 2) return false;
        for (size_t i = 0; i < ID3_RATING_DESC_LEN; i++) {
            uint32_t cp;
            if (be) cp = ((uint32_t) d[2 * i] << 8) | d[2 * i + 1];
            else cp = ((uint32_t) d[2 * i + 1] << 8) | d[2 * i];
            if (!id3_ascii_equals_rating(cp, i)) return false;
        }
        return true;
    }
    return desc_len == ID3_RATING_DESC_LEN &&
           strncasecmp((const char *) d, ID3_RATING_DESC, ID3_RATING_DESC_LEN) == 0;
}

static bool id3_txxx_rating(const uint8_t * body, size_t len, const uint8_t ** value, size_t * value_len) {
    size_t desc_len = 0, value_off = 0;
    if (!id3_txxx_desc_span(body, len, &desc_len, &value_off)) return false;
    if (!id3_desc_is_rating(body, 1, desc_len)) return false;
    *value = body + value_off;
    *value_len = len - value_off;
    return true;
}

static uint8_t id3_popm_rating_byte(int stars) {
    static const uint8_t map[6] = { 0, 1, 64, 128, 196, 255 };
    if (stars < 0) stars = 0;
    if (stars > 5) stars = 5;
    return map[stars];
}

static bool id3_popm_matches(const uint8_t * body, size_t len, int stars) {
    if (len < ID3_POPM_EMAIL_LEN + 2) return false;
    if (memcmp(body, ID3_POPM_EMAIL, ID3_POPM_EMAIL_LEN) != 0) return false;
    if (body[ID3_POPM_EMAIL_LEN] != 0) return false;
    return body[ID3_POPM_EMAIL_LEN + 1] == id3_popm_rating_byte(stars);
}

static bool id3_parse_old(const uint8_t * tag, size_t len, id3_old_t * out) {
    if (!tag || len < ID3_HEADER_LEN || memcmp(tag, "ID3", 3) != 0) return false;
    uint8_t major = tag[3];
    if (major < 3 || major > 4) return false;
    uint8_t flags = tag[5];
    if (flags & 0x80) return false;
    uint32_t size = id3_synchsafe(tag + 6);
    if ((uint64_t) ID3_HEADER_LEN + size > len) return false;
    out->major = major;
    out->body = tag + ID3_HEADER_LEN;
    out->body_len = size;
    out->frames_start = 0;
    if (!(flags & 0x40)) return true;
    if (size < 4) return false;
    if (major == 3) {
        uint32_t ext = load_be32(out->body);
        if (ext < 6 || (uint64_t) ext + 4 > size) return false;
        out->frames_start = (size_t) ext + 4;
    } else {
        uint32_t ext = id3_synchsafe(out->body);
        if (ext < 6 || ext > size) return false;
        out->frames_start = ext;
    }
    return true;
}

static bool id3_collect_frames(const id3_old_t * old, int stars, rt_buf_t * kept, id3_probe_t * probe) {
    const char * text = rt_rating_text(stars);
    size_t text_len = strlen(text);
    size_t pos = old->frames_start;
    while (pos < old->body_len) {
        const uint8_t * frame = old->body + pos;
        if (frame[0] == 0) break;
        if (old->body_len - pos < ID3_FRAME_HEADER_LEN) break;
        if (!id3_valid_frame_id(frame)) break;
        uint32_t fsize = old->major >= 4 ? id3_synchsafe(frame + 4) : load_be32(frame + 4);
        size_t total = ID3_FRAME_HEADER_LEN + (size_t) fsize;
        if (total > old->body_len - pos) return false;
        const uint8_t * fbody = frame + ID3_FRAME_HEADER_LEN;
        bool drop = false;
        if (memcmp(frame, "TXXX", 4) == 0) {
            const uint8_t * value = NULL;
            size_t value_len = 0;
            if (id3_txxx_rating(fbody, fsize, &value, &value_len)) {
                drop = true;
                probe->txxx_count++;
                if (stars > 0 && value_len == text_len && memcmp(value, text, text_len) == 0)
                    probe->txxx_exact++;
            }
        } else if (memcmp(frame, "POPM", 4) == 0) {
            drop = true;
            probe->popm_count++;
            if (stars > 0 && id3_popm_matches(fbody, fsize, stars)) probe->popm_exact++;
        }
        if (!drop && !rt_buf_append(kept, frame, total)) return false;
        pos += total;
    }
    return true;
}

static bool id3_append_frame(rt_buf_t * out, uint8_t major, const char * id, const rt_buf_t * body) {
    if (body->len > UINT32_MAX) return false;
    uint8_t hdr[ID3_FRAME_HEADER_LEN] = { 0 };
    memcpy(hdr, id, 4);
    uint32_t n = (uint32_t) body->len;
    if (major >= 4) rt_store_be32_synchsafe(hdr + 4, n);
    else rt_store_be32(hdr + 4, n);
    return rt_buf_append(out, hdr, sizeof(hdr)) && rt_buf_append(out, body->data, body->len);
}

static bool id3_append_rating_frames(rt_buf_t * out, uint8_t major, int stars) {
    rt_buf_t body = { 0 };
    const char * text = rt_rating_text(stars);
    bool ok = rt_buf_put_u8(&body, 3) &&
              rt_buf_append(&body, ID3_RATING_DESC, ID3_RATING_DESC_LEN) &&
              rt_buf_put_u8(&body, 0) &&
              rt_buf_append(&body, text, strlen(text)) &&
              id3_append_frame(out, major, "TXXX", &body);
    rt_buf_free(&body);
    if (!ok) return false;
    ok = rt_buf_append(&body, ID3_POPM_EMAIL, ID3_POPM_EMAIL_LEN) &&
         rt_buf_put_u8(&body, 0) &&
         rt_buf_put_u8(&body, id3_popm_rating_byte(stars)) &&
         rt_buf_put_be32(&body, 0) &&
         id3_append_frame(out, major, "POPM", &body);
    rt_buf_free(&body);
    return ok;
}

static bool id3_rating_needs_rebuild(int stars, const id3_probe_t * probe) {
    bool has_rating = probe->txxx_count > 0 || probe->popm_count > 0;
    if (stars == 0) return has_rating;
    return !(probe->txxx_count == 1 && probe->txxx_exact == 1 &&
             probe->popm_count == 1 && probe->popm_exact == 1);
}

bool rt_id3_rating_rebuild(const uint8_t * old_tag, size_t old_len, int stars, rt_buf_t * out,
                           bool * changed) {
    *changed = false;
    if (stars < 0) stars = 0;
    if (stars > 5) stars = 5;
    id3_old_t old = { 3, NULL, 0, 0 };
    bool has_old = old_tag && old_len > 0;
    if (has_old && !id3_parse_old(old_tag, old_len, &old)) return false;
    rt_buf_t body = { 0 };
    id3_probe_t probe = { 0 };
    if (has_old && !id3_collect_frames(&old, stars, &body, &probe)) {
        rt_buf_free(&body);
        return false;
    }
    if (has_old) {
        if (!id3_rating_needs_rebuild(stars, &probe)) {
            rt_buf_free(&body);
            return true;
        }
    } else if (stars == 0) {
        rt_buf_free(&body);
        return true;
    }
    *changed = true;
    if (stars > 0 && !id3_append_rating_frames(&body, old.major, stars)) {
        rt_buf_free(&body);
        return false;
    }
    if (body.len == 0) {
        rt_buf_free(&body);
        return true;
    }
    uint8_t hdr[ID3_HEADER_LEN] = { 'I', 'D', '3', old.major, 0, 0, 0, 0, 0, 0 };
    bool ok = body.len <= 0x0FFFFFFFU;
    if (ok) {
        rt_store_be32_synchsafe(hdr + 6, (uint32_t) body.len);
        ok = rt_buf_append(out, hdr, sizeof(hdr)) && rt_buf_append(out, body.data, body.len);
    }
    rt_buf_free(&body);
    return ok;
}

static id3_old_state_t id3_read_old_prefix(FILE * in, uint64_t file_size, rt_buf_t * old,
                                            uint64_t * audio_off) {
    *audio_off = 0;
    if (file_size < ID3_HEADER_LEN) return ID3_OLD_NONE;
    uint8_t hdr[ID3_HEADER_LEN];
    if (!rt_read_exact(in, 0, hdr, sizeof(hdr))) return ID3_OLD_ERROR;
    if (memcmp(hdr, "ID3", 3) != 0) return ID3_OLD_NONE;
    if (hdr[3] < 3 || hdr[3] > 4) return ID3_OLD_UNSUPPORTED;
    uint32_t size = id3_synchsafe(hdr + 6);
    uint64_t total = (uint64_t) ID3_HEADER_LEN + size;
    if (size == 0 || total > file_size || total > ID3_MAX_BUFFERED_TAG) return ID3_OLD_ERROR;
    if (!rt_buf_reserve(old, (size_t) total)) return ID3_OLD_ERROR;
    if (!rt_read_exact(in, 0, old->data, (size_t) total)) return ID3_OLD_ERROR;
    old->len = (size_t) total;
    *audio_off = total;
    return ID3_OLD_LOADED;
}

rating_tags_result_t rt_id3_prefix_write_rating(const char * path, int stars) {
    FILE * in = fopen(path, "rb");
    if (!in) return RATING_TAGS_ERROR;
    uint64_t file_size = 0;
    rt_buf_t old = { 0 };
    rt_buf_t rebuilt = { 0 };
    uint64_t audio_off = 0;
    rating_tags_result_t result = RATING_TAGS_ERROR;
    if (!rt_file_size(in, &file_size)) goto done;
    id3_old_state_t old_state = id3_read_old_prefix(in, file_size, &old, &audio_off);
    if (old_state == ID3_OLD_UNSUPPORTED) { result = RATING_TAGS_UNSUPPORTED; goto done; }
    if (old_state == ID3_OLD_ERROR) goto done;
    bool changed = false;
    if (!rt_id3_rating_rebuild(old.data, old.len, stars, &rebuilt, &changed)) goto done;
    if (!changed) { result = RATING_TAGS_UNCHANGED; goto done; }
    rt_out_t out;
    if (!rt_out_open(&out, path)) goto done;
    bool ok = (rebuilt.len == 0 || fwrite(rebuilt.data, 1, rebuilt.len, out.f) == rebuilt.len) &&
              rt_copy_range(in, (off_t) audio_off, file_size - audio_off, out.f);
    if (ok) { fclose(in); in = NULL; }
    if (ok && rt_out_commit(&out)) result = RATING_TAGS_CHANGED;
    else rt_out_abort(&out);
done:
    rt_buf_free(&rebuilt);
    rt_buf_free(&old);
    if (in) fclose(in);
    return result;
}
