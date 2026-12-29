#include "zvuk_resolve.h"
#include "../../../core/persistence/settings.h"
#include "../../../core/text/utf8_util.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define ZVUK_KEY_CHAPTER "chapter:"
#define ZVUK_KEY_EPISODE "episode:"
/* The remote_track table has 3 request slots; a few extra queued jobs let the
 * pump drain requests that arrive while the worker is mid-request. */
#define ZVUK_JOB_CAP 8

typedef struct {
    uint64_t request_id;
    uintptr_t owner;
    char key[128];
} resolve_job_t;

static pthread_mutex_t job_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t job_cond = PTHREAD_COND_INITIALIZER;
static resolve_job_t jobs[ZVUK_JOB_CAP];
static int job_head, job_count;
static bool worker_started, worker_quit;
static pthread_t worker_thread;

bool zvuk_track_key_make(const zvuk_track_t *track, char *out, size_t size) {
    if (!out || !size) return false;
    out[0] = '\0';
    if (!track || !track->id[0]) return false;
    const char *prefix = track->spoken ? (track->spoken_episode ? ZVUK_KEY_EPISODE : ZVUK_KEY_CHAPTER) : "";
    int n = snprintf(out, size, "%s%s", prefix, track->id);
    return n > 0 && (size_t) n < size;
}

void zvuk_track_key_parse(const char *key, char *media_id, size_t size, bool *spoken) {
    if (spoken) *spoken = false;
    if (!media_id || !size) return;
    media_id[0] = '\0';
    if (!key) return;
    size_t clen = strlen(ZVUK_KEY_CHAPTER);
    if (strncmp(key, ZVUK_KEY_CHAPTER, clen) == 0) {
        if (spoken) *spoken = true;
        key += clen;
    } else if (strncmp(key, ZVUK_KEY_EPISODE, clen) == 0) {
        if (spoken) *spoken = true;
        key += clen;
    }
    snprintf(media_id, size, "%s", key);
}

void zvuk_track_fill_meta(const zvuk_track_t *track, remote_track_meta_t *meta) {
    if (!track || !meta) return;
    memset(meta, 0, sizeof(*meta));
    snprintf(meta->provider, sizeof(meta->provider), "%s", ZVUK_PROVIDER);
    zvuk_track_key_make(track, meta->track_id, sizeof(meta->track_id));
    utf8_truncate_safe(meta->title, track->title, sizeof(meta->title));
    utf8_truncate_safe(meta->artist, track->artists, sizeof(meta->artist));
    utf8_truncate_safe(meta->album, track->album, sizeof(meta->album));
    meta->duration_ms = track->duration_s * 1000u;
    snprintf(meta->artwork_url, sizeof(meta->artwork_url), "%s", track->artwork);
    int quality = current_settings.zvuk_quality;
    if (!track->spoken && track->has_flac && quality == ZVUK_QUALITY_FLAC) {
        snprintf(meta->codec, sizeof(meta->codec), "flac");
        meta->bitrate_kbps = 0;
    } else {
        /* 320 is the first MP3 candidate in FLAC mode, so it is the best
         * guess until the resolver overwrites these fields. */
        snprintf(meta->codec, sizeof(meta->codec), "mp3");
        meta->bitrate_kbps = quality == ZVUK_QUALITY_MID ? 128 : 320;
    }
    meta->resolve_stream = true;
    meta->resolver_owner = ZVUK_RESOLVER_OWNER;
    snprintf(meta->resolver_plugin, sizeof(meta->resolver_plugin), "%s", ZVUK_PROVIDER);
}

static bool resolve_into_meta(const char *track_key, int quality, remote_track_meta_t *meta, zvuk_error_t *err) {
    if (!track_key || !track_key[0]) {
        zvuk_error_set(err, ZVUK_ERR_NO_STREAM, 0, NULL);
        return false;
    }
    char media_id[128];
    bool spoken = false;
    zvuk_track_key_parse(track_key, media_id, sizeof(media_id), &spoken);
    zvuk_stream_t stream;
    if (!zvuk_api_resolve_stream(media_id, spoken, quality, &stream, err)) return false;
    if (meta) {
        memset(meta, 0, sizeof(*meta));
        snprintf(meta->stream_url, sizeof(meta->stream_url), "%s", stream.url);
        snprintf(meta->codec, sizeof(meta->codec), "%s", stream.codec);
        meta->bitrate_kbps = stream.bitrate_kbps;
        meta->url_ttl_s = stream.ttl_s;
        meta->resolve_stream = true;
    }
    return true;
}

bool zvuk_resolve_sync(const char *track_key, int quality, remote_track_meta_t *meta, zvuk_error_t *err) {
    return resolve_into_meta(track_key, quality, meta, err);
}

static void process_job(const resolve_job_t *job) {
    remote_track_meta_t meta;
    zvuk_error_t err = { 0 };
    if (resolve_into_meta(job->key, current_settings.zvuk_quality, &meta, &err)) {
        remote_track_stream_provide(job->owner, job->request_id, &meta, NULL);
        return;
    }
    char text[256];
    zvuk_error_text(&err, text, sizeof(text));
    remote_track_stream_provide(job->owner, job->request_id, NULL, text);
}

static void *worker_main(void *arg) {
    (void) arg;
    for (;;) {
        pthread_mutex_lock(&job_mutex);
        while (job_count == 0 && !worker_quit) pthread_cond_wait(&job_cond, &job_mutex);
        if (worker_quit) {
            pthread_mutex_unlock(&job_mutex);
            break;
        }
        resolve_job_t job = jobs[job_head];
        job_head = (job_head + 1) % ZVUK_JOB_CAP;
        job_count--;
        pthread_mutex_unlock(&job_mutex);
        process_job(&job);
    }
    return NULL;
}

/* job_mutex held. */
static bool ensure_worker_locked(void) {
    if (worker_started) return true;
    worker_quit = false;
    if (pthread_create(&worker_thread, NULL, worker_main, NULL) != 0) return false;
    worker_started = true;
    return true;
}

void zvuk_resolve_poll(void) {
    pthread_mutex_lock(&job_mutex);
    bool alive = ensure_worker_locked();
    pthread_mutex_unlock(&job_mutex);
    if (!alive) {
        /* Without a worker the UI thread would keep the requests forever;
         * fail them right away so the player reports an error. */
        remote_stream_request_t req;
        while (remote_track_stream_take_request_provider(ZVUK_PROVIDER, &req))
            remote_track_stream_provide(req.owner, req.request_id, NULL, "Не удалось запустить поток Звука");
        return;
    }
    for (;;) {
        pthread_mutex_lock(&job_mutex);
        bool space = job_count < ZVUK_JOB_CAP;
        pthread_mutex_unlock(&job_mutex);
        if (!space) break;
        remote_stream_request_t req;
        if (!remote_track_stream_take_request_provider(ZVUK_PROVIDER, &req)) break;
        pthread_mutex_lock(&job_mutex);
        resolve_job_t *job = &jobs[(job_head + job_count) % ZVUK_JOB_CAP];
        job->request_id = req.request_id;
        job->owner = req.owner;
        snprintf(job->key, sizeof(job->key), "%s", req.track_id);
        job_count++;
        pthread_cond_signal(&job_cond);
        pthread_mutex_unlock(&job_mutex);
    }
}

void zvuk_resolve_shutdown(void) {
    pthread_t th;
    pthread_mutex_lock(&job_mutex);
    if (!worker_started) {
        pthread_mutex_unlock(&job_mutex);
        return;
    }
    worker_quit = true;
    th = worker_thread;
    worker_started = false;
    pthread_cond_broadcast(&job_cond);
    pthread_mutex_unlock(&job_mutex);
    pthread_join(th, NULL);
}
