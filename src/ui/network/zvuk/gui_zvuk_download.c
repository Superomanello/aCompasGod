#include "../../application/gui.h"
#include "../../../core/persistence/settings.h"
#include "../../../core/persistence/storage_paths.h"
#include "../../../core/process/worker_notify.h"
#include "../../../core/process/worker_thread.h"
#include "../../../core/text/utf8_util.h"
#include "../../../network/download/download.h"
#include "../../../network/http/client/http_client.h"
#include "../../../network/services/zvuk_api.h"
#include "../../../library/remote/zvuk/zvuk_resolve.h"
#include "../../library/browse/gui_library.h"
#include "gui_zvuk_internal.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define ZVUK_DOWNLOAD_CONNECT_TIMEOUT_MS 10000U
#define ZVUK_DOWNLOAD_READ_TIMEOUT_MS 30000U
#define ZVUK_DOWNLOAD_MAX_BYTES (UINT64_C(1) << 30)
#define ZVUK_DOWNLOAD_TIMEOUT_MS 900000U
#define ZVUK_MP4_HEAD_LIMIT (8u * 1024u * 1024u)
#define ZVUK_MP4_COPY_CHUNK (256u * 1024u)
#define ZVUK_MP4_MAX_DEPTH 16
#define ZVUK_DOWNLOAD_DIR_MAX 512
#define ZVUK_DOWNLOAD_PATH_MAX 1024

static pthread_t download_thread;
static http_cancel_token_t download_cancel;
static atomic_bool download_done_flag = false;
static atomic_uint download_received_kb;
static atomic_uint download_total_kb;
static bool download_active;
static bool download_abandoned;
static bool download_success_flag;
static gui_busy_handle_t download_token;
static uint32_t download_started_at;

static zvuk_track_t download_job_track;
static char download_dir[ZVUK_DOWNLOAD_DIR_MAX];
static char download_base[256];
static int download_last_percent = -1;

/* ---- пути и имена ---- */

static void sanitize_path_component(const char *in, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    utf8_truncate_safe_bounded(out, out_size, in ? in : "", in ? strlen(in) : 0);
    for (size_t i = 0; out[i]; i++) {
        unsigned char c = (unsigned char) out[i];
        if (c == '/' || c == '\\' || strchr(":*?\"<>|", c) || c < 0x20 || c == 0x7F ||
            (i == 0 && c == '.'))
            out[i] = '_';
    }
}

static bool ensure_dir(const char *path) {
    if (mkdir(path, 0755) == 0) return true;
    if (errno != EEXIST) return false;
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool ensure_download_dirs(void) {
    if (!ensure_dir(storage_sd_path("Zvuk"))) return false;
    return ensure_dir(storage_sd_path("Zvuk/downloads"));
}

static void build_download_base(const zvuk_track_t *track, char *out, size_t out_size) {
    char artist[96], title[132];
    sanitize_path_component(track->artists[0] ? track->artists : "Без исполнителя", artist, sizeof(artist));
    sanitize_path_component(track->title[0] ? track->title : "Без названия", title, sizeof(title));
    snprintf(out, out_size, "%s - %s", artist, title);
}

/* Складывает загрузки по папкам: Zvuk/downloads/<исполнитель>/<альбом>. */
static bool prepare_download_dir(const zvuk_track_t *track) {
    char artist[96], album[132];
    char artist_dir[ZVUK_DOWNLOAD_DIR_MAX];
    sanitize_path_component(track->artists[0] ? track->artists : "Без исполнителя", artist, sizeof(artist));
    sanitize_path_component(track->album[0] ? track->album : "Без альбома", album, sizeof(album));
    int n = snprintf(artist_dir, sizeof(artist_dir), "%s/%s", storage_sd_path("Zvuk/downloads"), artist);
    if (n < 0 || (size_t) n >= sizeof(artist_dir) || !ensure_dir(artist_dir)) return false;
    n = snprintf(download_dir, sizeof(download_dir), "%s/%s", artist_dir, album);
    if (n < 0 || (size_t) n >= sizeof(download_dir) || !ensure_dir(download_dir)) return false;
    return true;
}

/* ---- скачивание по HTTP ---- */

static bool download_progress_cb(uint64_t received, uint64_t total, void *user) {
    (void) user;
    atomic_store_explicit(&download_received_kb, (unsigned int) (received >> 10), memory_order_relaxed);
    if (total > 0)
        atomic_store_explicit(&download_total_kb, (unsigned int) (total >> 10), memory_order_relaxed);
    return !http_cancel_token_is_cancelled(&download_cancel);
}

static bool zvuk_download_file(const char *url, const char *path) {
    download_request_t request = {
        .url = url,
        .dest_path = path,
        .max_bytes = ZVUK_DOWNLOAD_MAX_BYTES,
        .verify_tls = true,
        .max_redirects = 3,
        .connect_timeout_ms = ZVUK_DOWNLOAD_CONNECT_TIMEOUT_MS,
        .read_timeout_ms = ZVUK_DOWNLOAD_READ_TIMEOUT_MS,
    };
    download_result_t result;
    memset(&result, 0, sizeof(result));
    download_error_t error = download_to_file(&request, &download_cancel, download_progress_cb, NULL, &result);
    if (error == DOWNLOAD_ERR_DIR_SYNC && result.committed) return true;
    return error == DOWNLOAD_OK;
}

/* ---- разбор FLAC в MP4 ---- */

typedef enum {
    ZVUK_MAGIC_OTHER = 0,
    ZVUK_MAGIC_FLAC,
    ZVUK_MAGIC_FTYP,
} zvuk_magic_t;

static zvuk_magic_t read_mp4_magic(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return ZVUK_MAGIC_OTHER;
    unsigned char head[12];
    size_t n = fread(head, 1, sizeof(head), f);
    fclose(f);
    if (n >= 4 && memcmp(head, "fLaC", 4) == 0) return ZVUK_MAGIC_FLAC;
    if (n >= 8 && memcmp(head + 4, "ftyp", 4) == 0) return ZVUK_MAGIC_FTYP;
    return ZVUK_MAGIC_OTHER;
}

static uint32_t be32(const unsigned char *p) {
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | p[3];
}

static uint32_t be24(const unsigned char *p) {
    return ((uint32_t) p[0] << 16) | ((uint32_t) p[1] << 8) | p[2];
}

static bool box_is(const unsigned char *type, const char *name) {
    return memcmp(type, name, 4) == 0;
}

static bool box_is_container(const unsigned char *type) {
    static const char * const names[] = {
        "moov", "trak", "mdia", "minf", "stbl", "moof", "traf", "edts", "mvex",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (box_is(type, names[i])) return true;
    return false;
}

static bool find_mp4_box(const unsigned char *data, size_t start, size_t size,
                         const char *name, int depth, size_t *out_body, size_t *out_len);

static bool find_mp4_box_stsd(const unsigned char *data, size_t body, size_t body_len,
                              const char *name, int depth, size_t *out_body, size_t *out_len) {
    if (body_len <= 8) return false;
    size_t end = body + body_len;
    size_t ep = body + 8;
    while (ep + 8 <= end) {
        uint32_t elen = be32(data + ep);
        if (elen < 8 || (size_t) elen > end - ep) break;
        if (elen > 36 && find_mp4_box(data, ep + 36, elen - 36, name, depth + 1, out_body, out_len))
            return true;
        ep += elen;
    }
    return false;
}

static bool find_mp4_box(const unsigned char *data, size_t start, size_t size,
                         const char *name, int depth, size_t *out_body, size_t *out_len) {
    if (depth > ZVUK_MP4_MAX_DEPTH) return false;
    size_t end = start + size;
    size_t pos = start;
    while (pos + 8 <= end) {
        uint32_t len = be32(data + pos);
        size_t header = 8;
        if (len == 0) {
            len = (uint32_t) (end - pos);
        } else if (len == 1) {
            if (pos + 16 > end || be32(data + pos + 8) != 0) return false;
            len = be32(data + pos + 12);
            header = 16;
        }
        if (len < header || (size_t) len > end - pos) return false;
        const unsigned char *type = data + pos + 4;
        size_t body = pos + header, body_len = (size_t) len - header;
        if (box_is(type, name)) {
            *out_body = body;
            *out_len = body_len;
            return true;
        }
        if (box_is(type, "stsd")) {
            if (find_mp4_box_stsd(data, body, body_len, name, depth, out_body, out_len)) return true;
        } else if (box_is_container(type)) {
            if (find_mp4_box(data, body, body_len, name, depth + 1, out_body, out_len)) return true;
        }
        pos += len;
    }
    return false;
}

/* Собирает FLAC-заголовок из метаблоков бокса dfLa. Бит «последний
 * метаблок» выставляем, если сервис его не выставил. */
static bool write_flac_header(const unsigned char *head, size_t head_len, FILE *out) {
    size_t dp = 0, dl = 0;
    if (!find_mp4_box(head, 0, head_len, "dfLa", 0, &dp, &dl)) return false;
    if (dl < 4 + 4 + 34) return false;
    size_t blocks = dp + 4, blocks_size = dl - 4;
    if (blocks_size <= 8) return false;
    unsigned char first = head[blocks];
    size_t first_len = 4u + be24(head + blocks + 1);
    if (first_len >= blocks_size && first < 128) first = (unsigned char) (first | 0x80);
    if (fwrite("fLaC", 1, 4, out) != 4) return false;
    if (fwrite(&first, 1, 1, out) != 1) return false;
    size_t rest = blocks_size - 1;
    return fwrite(head + blocks + 1, 1, rest, out) == rest;
}

typedef struct {
    unsigned char *head;
    size_t head_len, head_cap;
    long mdat_at;
    int64_t mdat_len;
    bool mdat_found;
} mp4_scan_t;

static bool scan_append(mp4_scan_t *scan, const unsigned char *data, size_t n) {
    if (scan->head_len + n > ZVUK_MP4_HEAD_LIMIT) return false;
    if (scan->head_len + n > scan->head_cap) {
        size_t cap = scan->head_cap ? scan->head_cap * 2 : 4096;
        while (cap < scan->head_len + n) cap *= 2;
        unsigned char *grown = realloc(scan->head, cap);
        if (!grown) return false;
        scan->head = grown;
        scan->head_cap = cap;
    }
    memcpy(scan->head + scan->head_len, data, n);
    scan->head_len += n;
    return true;
}

static bool buffer_contains(const unsigned char *buf, size_t len, const char *needle) {
    size_t n = strlen(needle);
    if (!n || len < n) return false;
    for (size_t i = 0; i + n <= len; i++)
        if (memcmp(buf + i, needle, n) == 0) return true;
    return false;
}

/* Проходит по верхним боксам MP4: пропускает mdat до moov, копит остальные
 * боксы в памяти (не больше 8 МиБ) и запоминает положение звуковых данных. */
static bool scan_mp4_boxes(FILE *in, long file_size, mp4_scan_t *scan) {
    unsigned char hdr[16];
    if (fread(hdr, 1, 8, in) != 8 || !box_is(hdr + 4, "ftyp")) return false;
    bool have_hdr = true;
    for (;;) {
        if (!have_hdr && fread(hdr, 1, 8, in) != 8) break;
        have_hdr = false;
        uint32_t size = be32(hdr);
        size_t hlen = 8;
        if (size == 1) {
            if (fread(hdr + 8, 1, 8, in) != 8 || be32(hdr + 8) != 0) break;
            size = be32(hdr + 12);
            hlen = 16;
        }
        long box_at = ftell(in) - (long) hlen;
        bool to_end = size == 0;
        int64_t total = to_end ? (int64_t) (file_size - box_at) : (int64_t) size;
        if (total < (int64_t) hlen) break;
        if (box_is(hdr + 4, "mdat") && !scan->mdat_found) {
            if (buffer_contains(scan->head, scan->head_len, "moov")) {
                scan->mdat_at = box_at + (long) hlen;
                scan->mdat_len = total - (int64_t) hlen;
                scan->mdat_found = true;
                break;
            }
            if (to_end) break;
            scan->mdat_at = box_at + (long) hlen;
            scan->mdat_len = total - (int64_t) hlen;
            scan->mdat_found = true;
            if (fseek(in, box_at + (long) total, SEEK_SET) != 0) break;
            continue;
        }
        if (to_end || (uint64_t) scan->head_len + (uint64_t) total > ZVUK_MP4_HEAD_LIMIT) break;
        if (!scan_append(scan, hdr, hlen)) break;
        size_t rest = (size_t) total - hlen;
        if (rest > 0) {
            unsigned char *tmp = malloc(rest);
            bool ok = tmp && fread(tmp, 1, rest, in) == rest && scan_append(scan, tmp, rest);
            free(tmp);
            if (!ok) break;
        }
        if (box_is(hdr + 4, "moov") && scan->mdat_found) break;
    }
    return true;
}

static bool copy_mdat(FILE *in, FILE *out, long offset, int64_t length) {
    unsigned char *buf = malloc(ZVUK_MP4_COPY_CHUNK);
    if (!buf) return false;
    bool ok = fseek(in, offset, SEEK_SET) == 0;
    int64_t left = length;
    while (ok && left > 0) {
        if (http_cancel_token_is_cancelled(&download_cancel)) { ok = false; break; }
        size_t chunk = left > (int64_t) ZVUK_MP4_COPY_CHUNK ? ZVUK_MP4_COPY_CHUNK : (size_t) left;
        size_t got = fread(buf, 1, chunk, in);
        if (got != chunk || fwrite(buf, 1, got, out) != got) ok = false;
        left -= (int64_t) got;
    }
    free(buf);
    return ok;
}

/* Распаковывает FLAC-в-MP4 в обычный .flac: fLaC + метаблоки из dfLa +
 * кадры из mdat. */
static bool unwrap_mp4_to_flac(const char *src, const char *dst) {
    FILE *in = fopen(src, "rb");
    if (!in) return false;
    if (fseek(in, 0, SEEK_END) != 0) { fclose(in); return false; }
    long file_size = ftell(in);
    if (file_size < 8 || fseek(in, 0, SEEK_SET) != 0) { fclose(in); return false; }
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return false; }
    mp4_scan_t scan;
    memset(&scan, 0, sizeof(scan));
    bool ok = scan_mp4_boxes(in, file_size, &scan) && scan.mdat_found && scan.mdat_len > 0 &&
              write_flac_header(scan.head, scan.head_len, out) &&
              copy_mdat(in, out, scan.mdat_at, scan.mdat_len);
    free(scan.head);
    if (fclose(out) != 0) ok = false;
    fclose(in);
    if (!ok) remove(dst);
    return ok;
}

/* ---- выбор источника и воркер ---- */

static bool download_mp3_with_quality(const zvuk_track_t *track, int quality) {
    if (http_cancel_token_is_cancelled(&download_cancel)) return false;
    zvuk_stream_t stream;
    if (!zvuk_api_resolve_stream(track->id, track->spoken, quality, &stream, NULL)) return false;
    char path[ZVUK_DOWNLOAD_PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/%s.mp3", download_dir, download_base);
    if (n < 0 || (size_t) n >= sizeof(path)) return false;
    if (http_cancel_token_is_cancelled(&download_cancel)) return false;
    if (!zvuk_download_file(stream.url, path)) {
        remove(path);
        return false;
    }
    return true;
}

static bool download_mp3_fallback(const zvuk_track_t *track, int first_quality) {
    if (download_mp3_with_quality(track, first_quality)) return true;
    if (http_cancel_token_is_cancelled(&download_cancel) || first_quality == ZVUK_QUALITY_MID)
        return false;
    return download_mp3_with_quality(track, ZVUK_QUALITY_MID);
}

static bool download_flac_track(const zvuk_track_t *track, const zvuk_stream_t *stream) {
    char tmp[ZVUK_DOWNLOAD_PATH_MAX], out[ZVUK_DOWNLOAD_PATH_MAX];
    int tn = snprintf(tmp, sizeof(tmp), "%s/%s.mp4", download_dir, download_base);
    int on = snprintf(out, sizeof(out), "%s/%s.flac", download_dir, download_base);
    if (tn < 0 || (size_t) tn >= sizeof(tmp) || on < 0 || (size_t) on >= sizeof(out)) return false;
    remove(tmp);
    remove(out);
    bool saved = zvuk_download_file(stream->url, tmp);
    if (saved) {
        zvuk_magic_t magic = read_mp4_magic(tmp);
        if (magic == ZVUK_MAGIC_FLAC && rename(tmp, out) == 0) {
            return true;
        }
        if (magic == ZVUK_MAGIC_FTYP && unwrap_mp4_to_flac(tmp, out)) {
            remove(tmp);
            return true;
        }
    }
    remove(tmp);
    remove(out);
    return false;
}

static bool download_worker_track(const zvuk_track_t *track) {
    if (http_cancel_token_is_cancelled(&download_cancel)) return false;
    zvuk_stream_t stream;
    if (!zvuk_api_resolve_stream(track->id, track->spoken, current_settings.zvuk_quality, &stream, NULL))
        return false;
    if (strcmp(stream.codec, "flac") != 0)
        return download_mp3_fallback(track, current_settings.zvuk_quality);
    if (download_flac_track(track, &stream)) return true;
    if (http_cancel_token_is_cancelled(&download_cancel)) return false;
    return download_mp3_fallback(track, ZVUK_QUALITY_HIGH);
}

static void * download_thread_func(void *arg) {
    (void) arg;
    bool ok = false;
    if (!http_cancel_token_is_cancelled(&download_cancel))
        ok = download_worker_track(&download_job_track);
    download_success_flag = ok && !http_cancel_token_is_cancelled(&download_cancel);
    atomic_store_explicit(&download_done_flag, true, memory_order_release);
    worker_notify_ui();
    return NULL;
}

static void download_cancel_cb(void *user) {
    http_cancel_token_cancel((http_cancel_token_t *) user);
}

/* ---- запуск, отмена и опрос ---- */

bool zvuk_download_active(void) {
    return download_active;
}

void zvuk_download_cancel(void) {
    if (download_active) http_cancel_token_cancel(&download_cancel);
}

void zvuk_download_start(const zvuk_track_t *track) {
    if (!track || !track->id[0]) return;
    if (download_active) {
        show_info_toast("Предыдущее скачивание ещё идёт");
        return;
    }
    if (!zvuk_wifi_guard()) return;
    if (!ensure_download_dirs() || !prepare_download_dir(track)) {
        show_error_toast("Не удалось создать папку в Zvuk/downloads");
        return;
    }
    download_job_track = *track;
    build_download_base(&download_job_track, download_base, sizeof(download_base));
    atomic_store_explicit(&download_done_flag, false, memory_order_relaxed);
    atomic_store_explicit(&download_received_kb, 0, memory_order_relaxed);
    atomic_store_explicit(&download_total_kb, 0, memory_order_relaxed);
    download_success_flag = false;
    download_abandoned = false;
    download_last_percent = -1;
    http_cancel_token_init(&download_cancel);
    download_active = true;
    char detail[ZVUK_TITLE_MAX + ZVUK_ARTISTS_MAX + 16];
    if (download_job_track.artists[0])
        snprintf(detail, sizeof(detail), "%s — %s", download_job_track.artists, download_job_track.title);
    else
        snprintf(detail, sizeof(detail), "%s", download_job_track.title);
    download_token = gui_busy_show("Скачиваю трек", detail);
    gui_busy_set_cancel(download_token, download_cancel_cb, &download_cancel);
    download_started_at = lv_tick_get();
    if (worker_thread_create(&download_thread, WORKER_STACK_HTTP, download_thread_func, NULL) != 0) {
        download_active = false;
        gui_busy_set_cancel(download_token, NULL, NULL);
        gui_busy_hide(download_token);
        download_token = 0;
        http_cancel_token_destroy(&download_cancel);
        show_error_toast("Не удалось запустить поток");
    }
}

void zvuk_download_join(void) {
    if (!download_active) return;
    http_cancel_token_cancel(&download_cancel);
    pthread_join(download_thread, NULL);
    download_active = false;
    if (download_token) {
        gui_busy_set_cancel(download_token, NULL, NULL);
        gui_busy_hide(download_token);
        download_token = 0;
    }
    http_cancel_token_destroy(&download_cancel);
}

static void download_update_progress(void) {
    if (!download_token) return;
    unsigned int total = atomic_load_explicit(&download_total_kb, memory_order_relaxed);
    if (!total) return;
    unsigned int got = atomic_load_explicit(&download_received_kb, memory_order_relaxed);
    int percent = (int) (((uint64_t) got * 100u) / total);
    if (percent > 100) percent = 100;
    if (percent == download_last_percent) return;
    download_last_percent = percent;
    download_started_at = lv_tick_get(); /* таймаут не срабатывает, пока идёт прогресс */
    gui_busy_set_progress(download_token, percent);
}

static void download_abandon_on_timeout(void) {
    download_abandoned = true;
    http_cancel_token_cancel(&download_cancel);
    if (!download_token) return;
    gui_busy_set_cancel(download_token, NULL, NULL);
    gui_busy_hide(download_token);
    download_token = 0;
    show_error_toast("Скачивание прервано: истекло время ожидания");
}

void poll_zvuk_download(void) {
    if (!download_active) return;
    if (gui_navigation_transition_in_progress()) return;
    download_update_progress();
    if (!download_abandoned && lv_tick_elaps(download_started_at) >= ZVUK_DOWNLOAD_TIMEOUT_MS)
        download_abandon_on_timeout();
    if (!atomic_load_explicit(&download_done_flag, memory_order_acquire)) return;
    download_active = false;
    pthread_join(download_thread, NULL);
    bool cancelled = http_cancel_token_is_cancelled(&download_cancel);
    bool success = download_success_flag && !cancelled;
    bool abandoned = download_abandoned;
    gui_busy_handle_t token = download_token;
    download_token = 0;
    if (token) {
        gui_busy_set_cancel(token, NULL, NULL);
        gui_busy_hide_immediate(token);
    }
    http_cancel_token_destroy(&download_cancel);
    download_abandoned = false;
    if (cancelled || abandoned) return;
    if (!success) {
        show_info_toast("Скачать не вышло");
        return;
    }
    show_info_toast("Трек сохранён в Zvuk/downloads");
    start_library_auto_rescan();
}
