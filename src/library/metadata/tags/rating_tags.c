#include "rating_tags_internal.h"
#include "../../artwork/support/library_endian.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

static bool add_overflows(size_t a, size_t b, size_t * out) {
    if (a > SIZE_MAX - b) return true;
    *out = a + b;
    return false;
}

bool rt_buf_reserve(rt_buf_t * b, size_t extra) {
    size_t need;
    if (add_overflows(b->len, extra, &need)) return false;
    if (need <= b->cap) return true;
    size_t cap = b->cap ? b->cap : 64;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) { cap = need; break; }
        cap *= 2;
    }
    uint8_t * data = realloc(b->data, cap);
    if (!data) return false;
    b->data = data;
    b->cap = cap;
    return true;
}

bool rt_buf_append(rt_buf_t * b, const void * src, size_t n) {
    if (n == 0) return true;
    if (!rt_buf_reserve(b, n)) return false;
    memcpy(b->data + b->len, src, n);
    b->len += n;
    return true;
}

bool rt_buf_put_u8(rt_buf_t * b, uint8_t v) {
    return rt_buf_append(b, &v, 1);
}

bool rt_buf_put_le32(rt_buf_t * b, uint32_t v) {
    uint8_t p[4];
    rt_store_le32(p, v);
    return rt_buf_append(b, p, sizeof(p));
}

bool rt_buf_put_be32(rt_buf_t * b, uint32_t v) {
    uint8_t p[4];
    rt_store_be32(p, v);
    return rt_buf_append(b, p, sizeof(p));
}

bool rt_buf_put_le64(rt_buf_t * b, uint64_t v) {
    uint8_t p[8];
    rt_store_le64(p, v);
    return rt_buf_append(b, p, sizeof(p));
}

bool rt_buf_put_be64(rt_buf_t * b, uint64_t v) {
    uint8_t p[8];
    rt_store_be32(p, (uint32_t) (v >> 32));
    rt_store_be32(p + 4, (uint32_t) v);
    return rt_buf_append(b, p, sizeof(p));
}

void rt_buf_free(rt_buf_t * b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

bool rt_file_size(FILE * f, uint64_t * size) {
    off_t cur = ftello(f);
    if (cur < 0 || fseeko(f, 0, SEEK_END) != 0) return false;
    off_t end = ftello(f);
    if (end < 0 || fseeko(f, cur, SEEK_SET) != 0) return false;
    *size = (uint64_t) end;
    return true;
}

bool rt_read_exact(FILE * f, off_t offset, void * dst, size_t len) {
    if (len == 0) return true;
    if (offset < 0 || fseeko(f, offset, SEEK_SET) != 0) return false;
    return fread(dst, 1, len, f) == len;
}

bool rt_write_at(FILE * f, off_t offset, const void * src, size_t len) {
    if (len == 0) return true;
    if (offset < 0 || fseeko(f, offset, SEEK_SET) != 0) return false;
    return fwrite(src, 1, len, f) == len;
}

bool rt_copy_stream(FILE * in, FILE * out, uint64_t len) {
    uint8_t * buf = malloc(32768);
    if (!buf) return false;
    bool ok = true;
    while (ok && len > 0) {
        size_t want = len > 32768 ? 32768 : (size_t) len;
        size_t got = fread(buf, 1, want, in);
        if (got != want || fwrite(buf, 1, got, out) != got) ok = false;
        len -= got;
    }
    free(buf);
    return ok;
}

bool rt_copy_range(FILE * in, off_t offset, uint64_t len, FILE * out) {
    if (offset < 0 || (uint64_t) offset > (uint64_t) INT64_MAX) return false;
    if (fseeko(in, offset, SEEK_SET) != 0) return false;
    return rt_copy_stream(in, out, len);
}

bool rt_out_open(rt_out_t * out, const char * path) {
    memset(out, 0, sizeof(*out));
    int n = snprintf(out->tmp, sizeof(out->tmp), "%s.rtXXXXXX", path);
    if (n < 0 || (size_t) n >= sizeof(out->tmp)) return false;
    int fd = mkstemp(out->tmp);
    if (fd < 0) return false;
    out->f = fdopen(fd, "wb");
    if (!out->f) {
        close(fd);
        unlink(out->tmp);
        out->tmp[0] = 0;
        return false;
    }
    out->path = path;
    return true;
}

static void fsync_parent_dir(const char * path) {
    char dir[1024];
    size_t n = strlen(path);
    if (n >= sizeof(dir)) return;
    memcpy(dir, path, n + 1);
    char * slash = strrchr(dir, '/');
    if (slash) *slash = 0;
    else snprintf(dir, sizeof(dir), ".");
    if (dir[0]) (void) library_fsync_dir(dir);
}

bool rt_out_commit(rt_out_t * out) {
    if (!out->f) return false;
    bool ok = fflush(out->f) == 0 && fsync(fileno(out->f)) == 0;
    if (fclose(out->f) != 0) ok = false;
    out->f = NULL;
    if (!ok) {
        unlink(out->tmp);
        out->tmp[0] = 0;
        return false;
    }
    if (rename(out->tmp, out->path) != 0) {
        unlink(out->tmp);
        out->tmp[0] = 0;
        return false;
    }
    fsync_parent_dir(out->path);
    out->tmp[0] = 0;
    return true;
}

void rt_out_abort(rt_out_t * out) {
    if (out->f) {
        fclose(out->f);
        out->f = NULL;
    }
    if (out->tmp[0]) {
        unlink(out->tmp);
        out->tmp[0] = 0;
    }
}

const char * rt_rating_text(int stars) {
    static const char * const values[6] = { "", "0.2", "0.4", "0.6", "0.8", "1.0" };
    if (stars < 0) stars = 0;
    if (stars > 5) stars = 5;
    return values[stars];
}

bool rt_rating_text_matches(int stars, const uint8_t * value, size_t len) {
    const char * text = rt_rating_text(stars);
    size_t n = strlen(text);
    return n == len && (n == 0 || memcmp(value, text, n) == 0);
}

static bool has_ext(const char * path, const char * ext) {
    const char * dot = strrchr(path, '.');
    return dot && strcasecmp(dot, ext) == 0;
}

static rating_tags_result_t dispatch_write(const char * path, int stars) {
    if (has_ext(path, ".flac")) return rt_flac_write_rating(path, stars);
    if (has_ext(path, ".ogg") || has_ext(path, ".oga") || has_ext(path, ".opus")) return rt_ogg_write_rating(path, stars);
    if (has_ext(path, ".mp3") || has_ext(path, ".aac")) return rt_id3_prefix_write_rating(path, stars);
    if (has_ext(path, ".wav") || has_ext(path, ".rf64")) return rt_wav_write_rating(path, stars);
    if (has_ext(path, ".aiff") || has_ext(path, ".aif") || has_ext(path, ".aifc")) return rt_aiff_write_rating(path, stars);
    if (has_ext(path, ".dsf")) return rt_dsf_write_rating(path, stars);
    if (has_ext(path, ".dff")) return rt_dff_write_rating(path, stars);
    if (has_ext(path, ".ape") || has_ext(path, ".wv")) return rt_ape_write_rating(path, stars);
    if (has_ext(path, ".m4a") || has_ext(path, ".m4b") || has_ext(path, ".mp4") || has_ext(path, ".alac"))
        return rt_mp4_write_rating(path, stars);
    return RATING_TAGS_UNSUPPORTED;
}

rating_tags_result_t rating_tags_write_file(const char * path, int stars) {
    if (!path || !path[0]) return RATING_TAGS_ERROR;
    if (stars < 0) stars = 0;
    if (stars > 5) stars = 5;
    return dispatch_write(path, stars);
}
