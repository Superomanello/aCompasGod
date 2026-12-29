#include "mp4_flac_stream.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Box lengths come from the network. Compare them as 64-bit numbers rather
 * than through pointer arithmetic: pointers are 32-bit on the MIPS target, so
 * a declared 4 GiB length would otherwise wrap to zero and pass a bounds
 * check. Same rule as the local MP4 unwrapper. */
#define MP4_FLAC_MAX_DEPTH 16
#define MP4_FLAC_MAX_MOOV (8u * 1024u * 1024u)
#define MP4_FLAC_MAX_SPANS 64
#define MP4_FLAC_MAX_BOXES 256
#define MP4_FLAC_STSD_HEADER 8
#define MP4_FLAC_AUDIO_ENTRY_HEADER 28

typedef struct {
    uint64_t file_offset; /* payload start in the HTTP entity */
    uint64_t length;      /* payload bytes */
    uint64_t audio_start; /* offset of this payload in the concatenated audio */
} mp4_flac_span_t;

struct mp4_flac_stream {
    http_stream_t * http;
    uint8_t * header;
    size_t header_len;
    uint64_t length;
    uint64_t pos;
    mp4_flac_span_t spans[MP4_FLAC_MAX_SPANS];
    int span_count;
    int span_hint;
};

typedef struct {
    const uint8_t * payload;
    size_t size;
} mp4_box_t;

typedef struct {
    const uint8_t * p;
    const uint8_t * end;
} mp4_walk_t;

static uint32_t be32(const uint8_t * p) {
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) |
           ((uint32_t) p[2] << 8) | (uint32_t) p[3];
}

static uint64_t be64(const uint8_t * p) {
    return ((uint64_t) be32(p) << 32) | (uint64_t) be32(p + 4);
}

static void walk_init(mp4_walk_t * w, const uint8_t * data, size_t size) {
    w->p = data;
    w->end = data + size;
}

/* Next child box. Rejects zero-length steps and impossible lengths. */
static bool walk_next(mp4_walk_t * w, const uint8_t ** name,
                      const uint8_t ** body, size_t * body_size, size_t * header_size) {
    if (w->p >= w->end) return false;
    uint64_t avail = (uint64_t) (w->end - w->p);
    if (avail < 8) return false;
    uint64_t len = be32(w->p);
    uint64_t header = 8;
    if (len == 0) {
        len = avail;
    } else if (len == 1) {
        if (avail < 16) return false;
        len = be64(w->p + 8);
        header = 16;
    }
    if (len < header || len > avail) return false;
    *name = w->p + 4;
    *body = w->p + header;
    *body_size = (size_t) (len - header);
    if (header_size) *header_size = (size_t) header;
    w->p += (size_t) len;
    return true;
}

static bool is_container(const uint8_t * name) {
    static const char * const names[] = {
        "moov", "trak", "mdia", "minf", "stbl", "edts", "mvex", "moof", "traf"
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (memcmp(name, names[i], 4) == 0) return true;
    return false;
}

static bool find_box(const uint8_t * data, size_t size, const char * name,
                     mp4_box_t * out, int depth);

/* stsd is a full box with an entry count, and each entry of an audio track is
 * a sample entry (AudioSampleEntry fixed fields before its child boxes). Those
 * two headers are skipped; everything else is ordinary box walking. */
static bool find_in_stsd(const uint8_t * data, size_t size, const char * name,
                         mp4_box_t * out, int depth) {
    if (size <= MP4_FLAC_STSD_HEADER) return false;
    mp4_walk_t w;
    walk_init(&w, data + MP4_FLAC_STSD_HEADER, size - MP4_FLAC_STSD_HEADER);
    const uint8_t *entry_name, *body;
    size_t body_size;
    while (walk_next(&w, &entry_name, &body, &body_size, NULL)) {
        (void) entry_name;
        if (body_size <= MP4_FLAC_AUDIO_ENTRY_HEADER) continue;
        if (find_box(body + MP4_FLAC_AUDIO_ENTRY_HEADER,
                     body_size - MP4_FLAC_AUDIO_ENTRY_HEADER, name, out, depth + 1))
            return true;
    }
    return false;
}

static bool find_box(const uint8_t * data, size_t size, const char * name,
                     mp4_box_t * out, int depth) {
    if (!data || depth > MP4_FLAC_MAX_DEPTH) return false;
    mp4_walk_t w;
    walk_init(&w, data, size);
    const uint8_t *box_name, *body;
    size_t body_size;
    while (walk_next(&w, &box_name, &body, &body_size, NULL)) {
        if (memcmp(box_name, name, 4) == 0) {
            out->payload = body;
            out->size = body_size;
            return true;
        }
        if (memcmp(box_name, "stsd", 4) == 0) {
            if (find_in_stsd(body, body_size, name, out, depth + 1)) return true;
        } else if (is_container(box_name)) {
            if (find_box(body, body_size, name, out, depth + 1)) return true;
        }
    }
    return false;
}

/* Validates the FLAC metadata blocks carried by `dfLa` and prefixes them with
 * the native stream marker. Only bytes up to the last declared block are
 * kept, and that block gets its last-metadata flag set: a dfLa padded to the
 * box size would otherwise leave the decoder reading padding as frames. */
static bool build_flac_header(const uint8_t * blocks, size_t blocks_size,
                              uint8_t ** out, size_t * out_len) {
    size_t off = 0;
    size_t last_header = 0;
    bool last = false;
    bool first = true;
    while (off + 4 <= blocks_size) {
        bool block_last = (blocks[off] & 0x80) != 0;
        unsigned type = blocks[off] & 0x7f;
        size_t len = ((size_t) blocks[off + 1] << 16) |
                     ((size_t) blocks[off + 2] << 8) | (size_t) blocks[off + 3];
        if (len > blocks_size - off - 4) return false;
        if (first) {
            if (type != 0 || len != 34) return false;
            first = false;
        }
        last_header = off;
        off += 4 + len;
        if (block_last) {
            last = true;
            break;
        }
    }
    if (first || !last) return false;
    uint8_t * header = malloc(4 + off);
    if (!header) return false;
    memcpy(header, "fLaC", 4);
    memcpy(header + 4, blocks, off);
    header[4 + last_header] |= 0x80;
    *out = header;
    *out_len = 4 + off;
    return true;
}

static bool http_read_exact(http_stream_t * http, uint8_t * buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        size_t r = http_stream_read(http, buf + got, n - got);
        if (!r) return false;
        got += r;
    }
    return true;
}

static bool http_seek_to(http_stream_t * http, uint64_t offset) {
    if (offset > (uint64_t) INT64_MAX) return false;
    if (http_stream_tell(http) == (int64_t) offset) return true;
    return http_stream_seek(http, (int64_t) offset, SEEK_SET);
}

/* Reads one top-level box header at `pos`. A size of 0 means "to the end of
 * the entity", the standard MP4 way to end a file with an mdat. */
static bool read_box_header(http_stream_t * http, uint64_t pos, uint64_t total,
                            uint64_t * out_size, uint64_t * out_payload,
                            char name[4], size_t * out_header) {
    uint8_t raw[16];
    if (total - pos < 8) return false;
    if (!http_seek_to(http, pos) || !http_read_exact(http, raw, 8)) return false;
    uint64_t size = be32(raw);
    size_t header = 8;
    if (size == 1) {
        if (total - pos < 16 || !http_read_exact(http, raw + 8, 8)) return false;
        size = be64(raw + 8);
        header = 16;
    } else if (size == 0) {
        size = total - pos;
    }
    if (size < header || size > total - pos) return false;
    memcpy(name, raw + 4, 4);
    *out_size = size;
    *out_payload = pos + header;
    *out_header = header;
    return true;
}

/* Parses the top-level boxes without pulling the media payload: mdat is
 * skipped by a range seek, moov is the only large body read. */
static bool scan_boxes(mp4_flac_stream_t * s, uint64_t total,
                       uint8_t ** moov_out, size_t * moov_size_out) {
    http_stream_t * http = s->http;
    uint64_t pos = 0;
    uint64_t audio = 0;
    bool have_moov = false;
    bool have_mdat = false;
    int boxes = 0;
    while (pos < total && boxes++ < MP4_FLAC_MAX_BOXES) {
        uint64_t size = 0, payload = 0;
        size_t header = 0;
        char name[4];
        if (!read_box_header(http, pos, total, &size, &payload, name, &header))
            return false;
        if (memcmp(name, "moov", 4) == 0) {
            if (have_moov || size > MP4_FLAC_MAX_MOOV || size > SIZE_MAX)
                return false;
            uint8_t * buf = malloc((size_t) size);
            if (!buf) return false;
            /* Parse the complete box, header included: find_box() walks it
             * from the top-level box. The header was just read, so rewind to
             * the box start (a ring-buffer seek, no new request). */
            if (!http_seek_to(http, pos) ||
                !http_read_exact(http, buf, (size_t) size)) {
                free(buf);
                return false;
            }
            *moov_out = buf;
            *moov_size_out = (size_t) size;
            have_moov = true;
        } else if (memcmp(name, "moof", 4) == 0) {
            /* Fragmented files keep their sample tables in moof/trun; this
             * adapter serves the progressive single-mdat layout only. */
            return false;
        } else if (memcmp(name, "mdat", 4) == 0) {
            uint64_t len = size - header;
            if (len) {
                if (s->span_count >= MP4_FLAC_MAX_SPANS) return false;
                if (len > UINT64_MAX - audio) return false;
                mp4_flac_span_t * span = &s->spans[s->span_count++];
                span->file_offset = payload;
                span->length = len;
                span->audio_start = audio;
                audio += len;
            }
            have_mdat = true;
        }
        /* Once both halves are known, later boxes cannot change the stream
         * (a fragmented file would have been rejected by its moov/moof). */
        if (have_moov && have_mdat) break;
        pos += size;
    }
    return have_moov && have_mdat && audio > 0;
}

static bool parse_moov_header(mp4_flac_stream_t * s, const uint8_t * moov, size_t moov_size) {
    mp4_box_t dfla;
    if (!find_box(moov, moov_size, "dfLa", &dfla, 0)) return false;
    if (dfla.size < 4 + 4 + 34) return false;
    uint8_t * header = NULL;
    size_t header_len = 0;
    if (!build_flac_header(dfla.payload + 4, dfla.size - 4, &header, &header_len))
        return false;
    s->header = header;
    s->header_len = header_len;
    return true;
}

mp4_flac_stream_t * mp4_flac_stream_open(http_stream_t * http) {
    if (!http || !http_stream_can_seek(http)) return NULL;
    int64_t length = http_stream_length(http);
    uint64_t total = length > 0 ? (uint64_t) length : 0;
    if (!total) return NULL;
    mp4_flac_stream_t * s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->http = http;
    uint8_t * moov = NULL;
    size_t moov_size = 0;
    if (!scan_boxes(s, total, &moov, &moov_size) ||
        !parse_moov_header(s, moov, moov_size)) {
        free(moov);
        mp4_flac_stream_close(s);
        return NULL;
    }
    free(moov);
    uint64_t audio = 0;
    for (int i = 0; i < s->span_count; i++) {
        if (s->spans[i].length > UINT64_MAX - audio) {
            mp4_flac_stream_close(s);
            return NULL;
        }
        audio = s->spans[i].audio_start + s->spans[i].length;
    }
    if (s->header_len > (size_t) INT64_MAX || audio > (uint64_t) INT64_MAX - s->header_len) {
        mp4_flac_stream_close(s);
        return NULL;
    }
    s->length = s->header_len + audio;
    s->pos = 0;
    s->span_hint = 0;
    return s;
}

static const mp4_flac_span_t * span_for_audio(mp4_flac_stream_t * s, uint64_t audio) {
    for (int i = s->span_hint; i < s->span_count; i++) {
        const mp4_flac_span_t * span = &s->spans[i];
        if (audio >= span->audio_start && audio < span->audio_start + span->length) {
            s->span_hint = i;
            return span;
        }
    }
    s->span_hint = 0;
    for (int i = 0; i < s->span_count; i++) {
        const mp4_flac_span_t * span = &s->spans[i];
        if (audio >= span->audio_start && audio < span->audio_start + span->length) {
            s->span_hint = i;
            return span;
        }
    }
    return NULL;
}

uint64_t mp4_flac_stream_length(const mp4_flac_stream_t * s) {
    return s ? s->length : 0;
}

int64_t mp4_flac_stream_tell(const mp4_flac_stream_t * s) {
    return (s && s->pos <= (uint64_t) INT64_MAX) ? (int64_t) s->pos : -1;
}

size_t mp4_flac_stream_read(mp4_flac_stream_t * s, void * buf, size_t n) {
    if (!s || !buf || !n || s->pos >= s->length) return 0;
    uint8_t * out = buf;
    size_t total = 0;
    while (total < n && s->pos < s->length) {
        if (s->pos < s->header_len) {
            size_t at = (size_t) s->pos;
            size_t take = s->header_len - at;
            if (take > n - total) take = n - total;
            memcpy(out + total, s->header + at, take);
            s->pos += take;
            total += take;
            continue;
        }
        uint64_t audio = s->pos - s->header_len;
        const mp4_flac_span_t * span = span_for_audio(s, audio);
        if (!span) break;
        uint64_t in_span = audio - span->audio_start;
        uint64_t avail = span->length - in_span;
        size_t want = n - total;
        if (avail < want) want = (size_t) avail;
        if (!want) break;
        uint64_t phys = span->file_offset + in_span;
        if (phys > (uint64_t) INT64_MAX) break;
        if (http_stream_tell(s->http) != (int64_t) phys) {
            if (!http_stream_seek(s->http, (int64_t) phys, SEEK_SET)) break;
        }
        size_t got = http_stream_read(s->http, out + total, want);
        if (!got) break;
        total += got;
        s->pos += got;
    }
    return total;
}

bool mp4_flac_stream_seek(mp4_flac_stream_t * s, int64_t offset, int origin) {
    if (!s) return false;
    uint64_t base;
    if (origin == SEEK_SET) base = 0;
    else if (origin == SEEK_CUR) base = s->pos;
    else if (origin == SEEK_END) base = s->length;
    else return false;
    uint64_t dest;
    if (offset >= 0) {
        uint64_t forward = (uint64_t) offset;
        if (base > s->length || forward > s->length - base) return false;
        dest = base + forward;
    } else {
        uint64_t backward = (uint64_t) (-(offset + 1)) + 1;
        if (backward > base) return false;
        dest = base - backward;
    }
    s->pos = dest;
    return true;
}

void mp4_flac_stream_close(mp4_flac_stream_t * s) {
    if (!s) return;
    free(s->header);
    free(s);
}
