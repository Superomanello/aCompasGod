#define _FILE_OFFSET_BITS 64
#include "rating_tags_internal.h"

#include <stdlib.h>
#include <string.h>

#define OGG_MAX_PACKET_BYTES (32U * 1024U * 1024U)
#define OGG_MAX_HEADER_PAGES 256

typedef struct {
    uint8_t header_type;
    uint64_t granule;
    uint32_t serial;
    uint32_t seq;
    uint8_t nseg;
    uint8_t lacing[255];
    size_t body_len;
} ogg_page_t;

typedef struct {
    rt_buf_t pkt[3];
    int packet_count;
    uint32_t serial;
    off_t next_offset;
    int old_pages;
} ogg_headers_t;

typedef enum { OGG_HDR_OK, OGG_HDR_UNSUPPORTED, OGG_HDR_ERROR } ogg_hdr_result_t;

typedef struct {
    FILE * out;
    uint32_t serial;
    uint32_t seq;
    uint32_t pages;
} ogg_writer_t;

static uint32_t ogg_crc_update(uint32_t crc, const uint8_t * data, size_t len) {
    static const uint32_t table[16] = {
        0x00000000U, 0x04C11DB7U, 0x09823B6EU, 0x0D4326D9U,
        0x130476DCU, 0x17C56B6BU, 0x1A864DB2U, 0x1E475005U,
        0x2608EDB8U, 0x22C9F00FU, 0x2F8AD6D6U, 0x2B4BCB61U,
        0x350C9B64U, 0x31CD86D3U, 0x3C8EA00AU, 0x384FBDBDU
    };
    for (size_t i = 0; i < len; i++) {
        uint8_t b = data[i];
        crc = (crc << 4) ^ table[((crc >> 28) ^ (b >> 4)) & 0x0f];
        crc = (crc << 4) ^ table[((crc >> 28) ^ (b & 0x0f)) & 0x0f];
    }
    return crc;
}

static int ogg_read_page(FILE * f, uint64_t file_size, ogg_page_t * p, uint8_t ** body_out) {
    off_t start = ftello(f);
    if (start < 0 || (uint64_t) start >= file_size) return 0;
    if (file_size - (uint64_t) start < 27) return -1;
    uint8_t hdr[27];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) return -1;
    if (memcmp(hdr, "OggS", 4) != 0 || hdr[4] != 0) return -1;
    p->header_type = hdr[5];
    p->granule = load_le64(hdr + 6);
    p->serial = load_le32(hdr + 14);
    p->seq = load_le32(hdr + 18);
    p->nseg = hdr[26];
    if (fread(p->lacing, 1, p->nseg, f) != p->nseg) return -1;
    size_t body_len = 0;
    for (unsigned i = 0; i < p->nseg; i++) body_len += p->lacing[i];
    p->body_len = body_len;
    uint64_t pos = (uint64_t) start + 27U + p->nseg;
    if (body_len > file_size - pos) return -1;
    if (body_out) {
        uint8_t * data = malloc(body_len ? body_len : 1);
        if (!data) return -1;
        if (body_len && fread(data, 1, body_len, f) != body_len) {
            free(data);
            return -1;
        }
        *body_out = data;
    } else if (body_len && fseeko(f, (off_t) body_len, SEEK_CUR) != 0) {
        return -1;
    }
    return 1;
}

static int ogg_packet_format(const rt_buf_t * pkt) {
    if (pkt->len >= 7 && pkt->data[0] == 1 && memcmp(pkt->data + 1, "vorbis", 6) == 0) return 3;
    if (pkt->len >= 8 && memcmp(pkt->data, "OpusHead", 8) == 0) return 2;
    return 0;
}

static void ogg_headers_free(ogg_headers_t * h) {
    for (int i = 0; i < 3; i++) rt_buf_free(&h->pkt[i]);
}

static ogg_hdr_result_t ogg_append_segment(rt_buf_t * pkt, const uint8_t * src, uint8_t len) {
    if (pkt->len + len > OGG_MAX_PACKET_BYTES) return OGG_HDR_ERROR;
    return rt_buf_append(pkt, src, len) ? OGG_HDR_OK : OGG_HDR_ERROR;
}

static ogg_hdr_result_t ogg_collect_packets(FILE * in, uint64_t file_size, ogg_headers_t * h,
                                            const uint8_t * body, const ogg_page_t * pg, int * pidx) {
    int needed = h->packet_count;
    size_t bpos = 0;
    for (unsigned s = 0; s < pg->nseg; s++) {
        if (needed > 0 && *pidx >= needed) return OGG_HDR_UNSUPPORTED;
        uint8_t seg = pg->lacing[s];
        if (*pidx >= 3) return OGG_HDR_UNSUPPORTED;
        ogg_hdr_result_t r = ogg_append_segment(&h->pkt[*pidx], body + bpos, seg);
        if (r != OGG_HDR_OK) return r;
        bpos += seg;
        if (seg == 255) continue;
        (*pidx)++;
        if (*pidx == 1) {
            needed = ogg_packet_format(&h->pkt[0]);
            if (!needed) return OGG_HDR_UNSUPPORTED;
            h->packet_count = needed;
        }
        if (needed > 0 && *pidx == needed) {
            if (s + 1 < pg->nseg) return OGG_HDR_UNSUPPORTED;
            h->next_offset = (off_t) (0);
            return OGG_HDR_OK;
        }
    }
    h->packet_count = needed;
    return OGG_HDR_OK;
}

static ogg_hdr_result_t ogg_read_headers(FILE * in, uint64_t file_size, ogg_headers_t * h) {
    memset(h, 0, sizeof(*h));
    if (fseeko(in, 0, SEEK_SET) != 0) return OGG_HDR_ERROR;
    int pidx = 0;
    for (int pages = 0; pages < OGG_MAX_HEADER_PAGES; pages++) {
        off_t page_start = ftello(in);
        ogg_page_t pg;
        uint8_t * body = NULL;
        int r = ogg_read_page(in, file_size, &pg, &body);
        if (r <= 0) { ogg_headers_free(h); return OGG_HDR_ERROR; }
        if (pages == 0) h->serial = pg.serial;
        else if (pg.serial != h->serial) { free(body); ogg_headers_free(h); return OGG_HDR_UNSUPPORTED; }
        int before = pidx;
        ogg_hdr_result_t res = ogg_collect_packets(in, file_size, h, body, &pg, &pidx);
        free(body);
        if (res != OGG_HDR_OK) { ogg_headers_free(h); return res; }
        if (h->packet_count > 0 && pidx == h->packet_count) {
            h->next_offset = ftello(in);
            h->old_pages = pages + 1;
            (void) page_start;
            return OGG_HDR_OK;
        }
        if (pidx == before && pg.nseg == 0) continue;
    }
    ogg_headers_free(h);
    return OGG_HDR_ERROR;
}

static bool ogg_write_page(FILE * out, uint8_t htype, uint64_t granule, uint32_t serial, uint32_t seq,
                           const uint8_t * lacing, uint8_t nseg, const uint8_t * body, size_t body_len) {
    uint8_t hdr[27 + 255];
    memset(hdr, 0, 27);
    memcpy(hdr, "OggS", 4);
    hdr[5] = htype;
    rt_store_le64(hdr + 6, granule);
    rt_store_le32(hdr + 14, serial);
    rt_store_le32(hdr + 18, seq);
    hdr[26] = nseg;
    if (nseg) memcpy(hdr + 27, lacing, nseg);
    uint32_t crc = ogg_crc_update(0, hdr, 27 + (size_t) nseg);
    crc = ogg_crc_update(crc, body, body_len);
    rt_store_le32(hdr + 22, crc);
    size_t hdr_len = 27 + (size_t) nseg;
    return fwrite(hdr, 1, hdr_len, out) == hdr_len && (body_len == 0 || fwrite(body, 1, body_len, out) == body_len);
}

static bool ogg_write_range(ogg_writer_t * w, const rt_buf_t * pkts, int first, int last, bool bos) {
    int pidx = first;
    size_t poff = 0;
    bool continued = false;
    while (pidx < last) {
        uint8_t lacing[255];
        uint8_t nseg = 0;
        rt_buf_t body = { 0 };
        while (nseg < 255 && pidx < last) {
            size_t rem = pkts[pidx].len - poff;
            size_t chunk = rem >= 255 ? 255 : rem;
            lacing[nseg++] = (uint8_t) chunk;
            if (chunk && !rt_buf_append(&body, pkts[pidx].data + poff, chunk)) {
                rt_buf_free(&body);
                return false;
            }
            poff += chunk;
            if (chunk < 255) { pidx++; poff = 0; }
        }
        uint8_t htype = (w->pages == 0 && bos) ? 0x02 : 0;
        if (continued) htype |= 0x01;
        uint64_t granule = lacing[nseg - 1] < 255 ? 0 : UINT64_MAX;
        bool ok = ogg_write_page(w->out, htype, granule, w->serial, w->seq, lacing, nseg, body.data, body.len);
        rt_buf_free(&body);
        if (!ok) return false;
        w->seq++;
        w->pages++;
        continued = lacing[nseg - 1] == 255;
    }
    return true;
}

static bool ogg_rewrite_tail(FILE * in, FILE * out, uint64_t file_size, off_t offset, int64_t seq_delta) {
    if (seq_delta == 0) return rt_copy_range(in, offset, file_size - (uint64_t) offset, out);
    uint64_t pos = (uint64_t) offset;
    while (pos < file_size) {
        if (file_size - pos < 27) return rt_copy_range(in, (off_t) pos, file_size - pos, out);
        uint8_t hdr[27];
        if (!rt_read_exact(in, (off_t) pos, hdr, sizeof(hdr))) return false;
        if (memcmp(hdr, "OggS", 4) != 0 || hdr[4] != 0)
            return rt_copy_range(in, (off_t) pos, file_size - pos, out);
        uint8_t nseg = hdr[26];
        uint8_t lacing[255];
        if (!rt_read_exact(in, (off_t) pos + 27, lacing, nseg)) return false;
        size_t body_len = 0;
        for (unsigned i = 0; i < nseg; i++) body_len += lacing[i];
        uint64_t total = 27U + nseg + body_len;
        if (total > file_size - pos) return false;
        uint8_t * body = malloc(body_len ? body_len : 1);
        if (!body) return false;
        bool ok = body_len == 0 || rt_read_exact(in, (off_t) pos + 27 + nseg, body, body_len);
        if (ok) {
            rt_store_le32(hdr + 18, load_le32(hdr + 18) + (uint32_t) seq_delta);
            uint32_t crc = ogg_crc_update(0, hdr, 27);
            crc = ogg_crc_update(crc, lacing, nseg);
            crc = ogg_crc_update(crc, body, body_len);
            rt_store_le32(hdr + 22, crc);
            ok = fwrite(hdr, 1, sizeof(hdr), out) == sizeof(hdr) &&
                 (nseg == 0 || fwrite(lacing, 1, nseg, out) == nseg) &&
                 (body_len == 0 || fwrite(body, 1, body_len, out) == body_len);
        }
        free(body);
        if (!ok) return false;
        pos += total;
    }
    return true;
}

static bool ogg_comment_header_valid(const ogg_headers_t * h, size_t * prefix_len) {
    if (h->packet_count < 2) return false;
    const rt_buf_t * p = &h->pkt[1];
    if (h->packet_count == 3) {
        if (p->len < 7 || p->data[0] != 3 || memcmp(p->data + 1, "vorbis", 6) != 0) return false;
        *prefix_len = 7;
        return true;
    }
    if (p->len < 8 || memcmp(p->data, "OpusTags", 8) != 0) return false;
    *prefix_len = 8;
    return true;
}

rating_tags_result_t rt_ogg_write_rating(const char * path, int stars) {
    FILE * in = fopen(path, "rb");
    if (!in) return RATING_TAGS_ERROR;
    uint64_t file_size = 0;
    if (!rt_file_size(in, &file_size)) { fclose(in); return RATING_TAGS_ERROR; }
    ogg_headers_t hdr;
    ogg_hdr_result_t hr = ogg_read_headers(in, file_size, &hdr);
    if (hr != OGG_HDR_OK) {
        fclose(in);
        return hr == OGG_HDR_UNSUPPORTED ? RATING_TAGS_UNSUPPORTED : RATING_TAGS_ERROR;
    }
    rating_tags_result_t result = RATING_TAGS_ERROR;
    size_t prefix_len = 0;
    if (!ogg_comment_header_valid(&hdr, &prefix_len)) result = RATING_TAGS_UNSUPPORTED;
    if (result != RATING_TAGS_UNSUPPORTED) {
        rt_buf_t rebuilt = { 0 };
        bool changed = false;
        if (!rt_vorbis_comment_rebuild(hdr.pkt[1].data, hdr.pkt[1].len, prefix_len, stars, &rebuilt, &changed)) {
            rt_buf_free(&rebuilt);
        } else if (!changed) {
            rt_buf_free(&rebuilt);
            result = RATING_TAGS_UNCHANGED;
        } else {
            rt_buf_free(&hdr.pkt[1]);
            hdr.pkt[1] = rebuilt;
            rt_out_t out;
            if (rt_out_open(&out, path)) {
                ogg_writer_t w = { out.f, hdr.serial, 0, 0 };
                bool ok = ogg_write_range(&w, hdr.pkt, 0, 1, true) &&
                          ogg_write_range(&w, hdr.pkt, 1, hdr.packet_count, false);
                int64_t delta = (int64_t) w.pages - (int64_t) hdr.old_pages;
                ok = ok && ogg_rewrite_tail(in, out.f, file_size, hdr.next_offset, delta);
                if (ok) { fclose(in); in = NULL; }
                if (ok && rt_out_commit(&out)) result = RATING_TAGS_CHANGED;
                else rt_out_abort(&out);
            }
        }
    }
    ogg_headers_free(&hdr);
    if (in) fclose(in);
    return result;
}
