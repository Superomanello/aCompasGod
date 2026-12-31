#include "rating_tag_sync.h"
#include "rating_tags.h"
#include "../db/album_rating.h"
#include "../db/metadata_db.h"
#include "../../playlists/rating_writer.h"
#include "../../../core/persistence/storage_paths.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#define SYNC_PAGE_ROWS 64
#define SYNC_QUEUE_INITIAL_CAPACITY 8
#define SYNC_WORKER_STACK_SIZE (512 * 1024)
#define SYNC_WORKER_NAME "rtagsync"

/* Запрос на перезапись оценки одного альбома во всех его песнях. */
typedef struct {
    char * album_artist;
    char * album;
    int stars;
} rating_album_req_t;

static pthread_mutex_t sync_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sync_cond = PTHREAD_COND_INITIALIZER;
static pthread_once_t sync_once = PTHREAD_ONCE_INIT;
static bool sync_worker_ready;
static bool sync_full_requested;
static bool sync_full_running;
static bool sync_full_cancel;
static rating_tag_sync_status_t sync_stats;
static rating_album_req_t * sync_queue;
static int sync_queue_count;
static int sync_queue_capacity;

static bool sync_cancel_requested(void) {
    pthread_mutex_lock(&sync_mu);
    bool cancel = sync_full_cancel;
    pthread_mutex_unlock(&sync_mu);
    return cancel;
}

static void sync_note_song(rating_tags_result_t result) {
    pthread_mutex_lock(&sync_mu);
    sync_stats.songs_done++;
    if (result == RATING_TAGS_CHANGED) sync_stats.songs_changed++;
    else if (result == RATING_TAGS_UNCHANGED) sync_stats.songs_unchanged++;
    else if (result == RATING_TAGS_UNSUPPORTED) sync_stats.songs_unsupported++;
    else sync_stats.songs_failed++;
    pthread_mutex_unlock(&sync_mu);
}

static void sync_write_album(const char * album_artist, const char * album, int stars, bool count) {
    song_row_t rows[SYNC_PAGE_ROWS];
    int offset = 0;
    for (;;) {
        if (count && sync_cancel_requested()) return;
        int got = metadata_db_get_album_songs(album, album_artist, offset, rows, SYNC_PAGE_ROWS);
        if (got <= 0) return;
        for (int i = 0; i < got; i++) {
            if (count && sync_cancel_requested()) return;
            char mapped[1024];
            const char * path = storage_stored_path(rows[i].path, mapped, sizeof(mapped));
            rating_tags_result_t result = rating_tags_write_file(path, stars);
            if (count) sync_note_song(result);
            else if (result == RATING_TAGS_ERROR)
                fprintf(stderr, "rating_tag_sync: could not write rating to '%s'\n", path);
        }
        offset += SYNC_PAGE_ROWS;
    }
}

static void sync_mark_cancel_flag(void) {
    pthread_mutex_lock(&sync_mu);
    sync_stats.cancelled = sync_full_cancel;
    pthread_mutex_unlock(&sync_mu);
}

/* Полная синхронизация: снимок оценённых альбомов и запись каждой песни. */
static void sync_run_full(void) {
    (void) rating_writer_flush();
    rated_album_t * albums = NULL;
    int count = 0;
    metadata_db_load_rated_albums(&albums, &count);
    pthread_mutex_lock(&sync_mu);
    sync_stats.albums_total = count;
    pthread_mutex_unlock(&sync_mu);
    for (int i = 0; i < count; i++) {
        if (sync_cancel_requested()) break;
        if (!metadata_db_storage_current()) {
            pthread_mutex_lock(&sync_mu);
            sync_stats.songs_failed++;
            pthread_mutex_unlock(&sync_mu);
            break;
        }
        sync_write_album(albums[i].album_artist, albums[i].album, albums[i].stars, true);
        pthread_mutex_lock(&sync_mu);
        if (!sync_full_cancel) sync_stats.albums_done = i + 1;
        pthread_mutex_unlock(&sync_mu);
    }
    sync_mark_cancel_flag();
    metadata_db_free_rated_albums(albums, count);
}

static void * sync_worker_main(void * unused) {
    (void) unused;
#ifdef __linux__
    (void) prctl(PR_SET_NAME, SYNC_WORKER_NAME);
#endif
    for (;;) {
        pthread_mutex_lock(&sync_mu);
        while (sync_queue_count == 0 && !sync_full_requested)
            pthread_cond_wait(&sync_cond, &sync_mu);
        if (sync_queue_count > 0) {
            rating_album_req_t req = sync_queue[0];
            memmove(&sync_queue[0], &sync_queue[1], sizeof(*sync_queue) * (size_t) (sync_queue_count - 1));
            sync_queue_count--;
            pthread_mutex_unlock(&sync_mu);
            sync_write_album(req.album_artist, req.album, req.stars, false);
            free(req.album_artist);
            free(req.album);
            continue;
        }
        sync_full_requested = false;
        sync_full_running = true;
        pthread_mutex_unlock(&sync_mu);
        sync_run_full();
        pthread_mutex_lock(&sync_mu);
        sync_full_running = false;
        sync_full_cancel = false;
        pthread_cond_broadcast(&sync_cond);
        pthread_mutex_unlock(&sync_mu);
    }
    return NULL;
}

static void sync_worker_init(void) {
    pthread_attr_t attr;
    bool have_attr = pthread_attr_init(&attr) == 0;
    if (have_attr) (void) pthread_attr_setstacksize(&attr, SYNC_WORKER_STACK_SIZE);
    pthread_t thread;
    int rc = pthread_create(&thread, have_attr ? &attr : NULL, sync_worker_main, NULL);
    if (have_attr) pthread_attr_destroy(&attr);
    if (rc == 0) {
        pthread_detach(thread);
        sync_worker_ready = true;
    } else {
        fprintf(stderr, "rating_tag_sync: failed to spawn worker thread\n");
    }
}

void rating_tag_sync_start(void) {
    pthread_once(&sync_once, sync_worker_init);
}

static bool sync_album_enqueue(const char * album_artist, const char * album, int stars) {
    for (int i = 0; i < sync_queue_count; i++) {
        if (strcmp(sync_queue[i].album_artist, album_artist) == 0 &&
            strcmp(sync_queue[i].album, album) == 0) {
            sync_queue[i].stars = stars;
            return true;
        }
    }
    if (sync_queue_count >= sync_queue_capacity) {
        int cap = sync_queue_capacity ? sync_queue_capacity * 2 : SYNC_QUEUE_INITIAL_CAPACITY;
        rating_album_req_t * grown = realloc(sync_queue, sizeof(*sync_queue) * (size_t) cap);
        if (!grown) return false;
        sync_queue = grown;
        sync_queue_capacity = cap;
    }
    char * artist_copy = strdup(album_artist);
    char * album_copy = strdup(album);
    if (!artist_copy || !album_copy) {
        free(artist_copy);
        free(album_copy);
        return false;
    }
    sync_queue[sync_queue_count++] = (rating_album_req_t) { artist_copy, album_copy, stars };
    return true;
}

void rating_tag_sync_album(const char * album_artist, const char * album, int stars) {
    if (!album_artist || !*album_artist || !album || !*album) return;
    if (stars < 0) stars = 0;
    if (stars > 5) stars = 5;
    rating_tag_sync_start();
    pthread_mutex_lock(&sync_mu);
    if (!sync_worker_ready) {
        pthread_mutex_unlock(&sync_mu);
        fprintf(stderr, "rating_tag_sync: worker not ready; skipping album rating write\n");
        return;
    }
    if (sync_album_enqueue(album_artist, album, stars)) pthread_cond_broadcast(&sync_cond);
    else fprintf(stderr, "rating_tag_sync: failed to queue album rating write\n");
    pthread_mutex_unlock(&sync_mu);
}

bool rating_tag_sync_all_start(void) {
    rating_tag_sync_start();
    pthread_mutex_lock(&sync_mu);
    if (!sync_worker_ready || sync_full_requested || sync_full_running) {
        pthread_mutex_unlock(&sync_mu);
        return false;
    }
    memset(&sync_stats, 0, sizeof(sync_stats));
    sync_full_requested = true;
    sync_full_cancel = false;
    pthread_cond_broadcast(&sync_cond);
    pthread_mutex_unlock(&sync_mu);
    return true;
}

void rating_tag_sync_cancel(void) {
    pthread_mutex_lock(&sync_mu);
    if (sync_full_requested || sync_full_running) sync_full_cancel = true;
    pthread_mutex_unlock(&sync_mu);
}

bool rating_tag_sync_active(void) {
    pthread_mutex_lock(&sync_mu);
    bool active = sync_full_requested || sync_full_running || sync_queue_count > 0;
    pthread_mutex_unlock(&sync_mu);
    return active;
}

void rating_tag_sync_status(rating_tag_sync_status_t * out) {
    if (!out) return;
    pthread_mutex_lock(&sync_mu);
    *out = sync_stats;
    out->full_active = sync_full_requested || sync_full_running;
    pthread_mutex_unlock(&sync_mu);
}
