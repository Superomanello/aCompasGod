#include "../../application/gui.h"
#include "../../shell/gui_navigation.h"
#include "../../../core/persistence/settings.h"
#include "../../../core/process/worker_notify.h"
#include "../../../core/process/worker_thread.h"
#include "../../../library/remote/zvuk/zvuk_resolve.h"
#include "gui_zvuk_internal.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- состояние единственного фонового запроса каталога ---- */

static gui_busy_handle_t job_token;
static pthread_t job_thread;
static bool job_busy;
static bool job_abandoned;
static uint32_t job_started_at;
static atomic_bool job_done = false;
static zvuk_job_result_t job_result;

zvuk_collection_cache_t zvuk_collection;

void zvuk_jobs_init(void) {
    memset(&job_result, 0, sizeof(job_result));
    job_token = 0;
    job_busy = false;
    job_abandoned = false;
    atomic_store_explicit(&job_done, false, memory_order_relaxed);
}

bool zvuk_jobs_busy(void) {
    return job_busy;
}

const char * zvuk_quality_short_label(void) {
    switch (current_settings.zvuk_quality) {
        case ZVUK_QUALITY_HIGH: return "MP3 320";
        case ZVUK_QUALITY_MID: return "MP3 128";
        default: return "FLAC";
    }
}

const char * zvuk_quality_option_label(int quality) {
    switch (quality) {
        case ZVUK_QUALITY_HIGH: return "MP3 320";
        case ZVUK_QUALITY_MID: return "MP3 128";
        default: return "FLAC, если нативный (рекомендуется)";
    }
}

const char * zvuk_track_plural(int n) {
    int mod100 = n % 100;
    if (mod100 >= 11 && mod100 <= 14) return "треков";
    switch (n % 10) {
        case 1: return "трек";
        case 2: case 3: case 4: return "трека";
        default: return "треков";
    }
}

/* ---- кэш id избранного ---- */

static zvuk_id_list_t * collection_list_for(zvuk_row_kind_t kind) {
    switch (kind) {
        case ZVUK_ROW_TRACK: return &zvuk_collection.tracks;
        case ZVUK_ROW_RELEASE: return &zvuk_collection.releases;
        case ZVUK_ROW_ARTIST: return &zvuk_collection.artists;
        case ZVUK_ROW_PLAYLIST: return &zvuk_collection.playlists;
        default: return NULL;
    }
}

void zvuk_collection_clear(void) {
    zvuk_id_list_free(&zvuk_collection.tracks);
    zvuk_id_list_free(&zvuk_collection.playlists);
    zvuk_id_list_free(&zvuk_collection.releases);
    zvuk_id_list_free(&zvuk_collection.artists);
    zvuk_collection.loaded = false;
}

bool zvuk_collection_contains(zvuk_row_kind_t kind, const char *id) {
    zvuk_id_list_t *list = collection_list_for(kind);
    if (!list || !id || !id[0]) return false;
    for (int i = 0; i < list->count; i++)
        if (strcmp(list->ids[i], id) == 0) return true;
    return false;
}

void zvuk_collection_set(zvuk_row_kind_t kind, const char *id, bool present) {
    zvuk_id_list_t *list = collection_list_for(kind);
    if (!list || !id || !id[0]) return;
    for (int i = 0; i < list->count; i++) {
        if (strcmp(list->ids[i], id) != 0) continue;
        if (present) return;
        for (int j = i; j + 1 < list->count; j++)
            memcpy(list->ids[j], list->ids[j + 1], sizeof(list->ids[j]));
        list->count--;
        return;
    }
    if (present) zvuk_id_list_push(list, id);
}

zvuk_row_kind_t zvuk_kind_from_like_type(const char *type) {
    if (!type) return ZVUK_ROW_HEADER;
    if (strcmp(type, "track") == 0) return ZVUK_ROW_TRACK;
    if (strcmp(type, "release") == 0) return ZVUK_ROW_RELEASE;
    if (strcmp(type, "artist") == 0) return ZVUK_ROW_ARTIST;
    if (strcmp(type, "playlist") == 0) return ZVUK_ROW_PLAYLIST;
    return ZVUK_ROW_HEADER;
}

const char * zvuk_like_type_for_kind(zvuk_row_kind_t kind) {
    switch (kind) {
        case ZVUK_ROW_TRACK: return "track";
        case ZVUK_ROW_RELEASE: return "release";
        case ZVUK_ROW_ARTIST: return "artist";
        case ZVUK_ROW_PLAYLIST: return "playlist";
        default: return NULL;
    }
}

/* ---- сборка результата в воркере ---- */

static void zvuk_job_result_free(zvuk_job_result_t *res) {
    if (!res) return;
    zvuk_id_list_free(&res->coll_tracks);
    zvuk_id_list_free(&res->coll_playlists);
    zvuk_id_list_free(&res->coll_releases);
    zvuk_id_list_free(&res->coll_artists);
    zvuk_track_list_free(&res->tracks);
    zvuk_entity_list_free(&res->entities);
    zvuk_search_free(&res->search);
    zvuk_spoken_work_free(&res->work);
    free(res->play_metas);
    res->play_metas = NULL;
    res->play_count = 0;
}

static bool run_collection(zvuk_job_request_t *req, zvuk_job_result_t *res, zvuk_error_t *err) {
    if (!zvuk_api_collection(&res->coll_tracks, &res->coll_playlists, &res->coll_releases,
                             &res->coll_artists, err)) return false;
    res->has_collection = true;
    switch (req->kind) {
        case ZVUK_JOB_COLLECTION_TRACKS:
            return zvuk_api_tracks_by_ids(&res->coll_tracks, &res->tracks, err);
        case ZVUK_JOB_COLLECTION_RELEASES:
            return zvuk_api_releases_by_ids(&res->coll_releases, &res->entities, err);
        case ZVUK_JOB_COLLECTION_ARTISTS:
            return zvuk_api_artists_by_ids(&res->coll_artists, &res->entities, err);
        default:
            return zvuk_api_playlists_by_ids(&res->coll_playlists, &res->entities, err);
    }
}

static void result_copy_meta(zvuk_job_result_t *res, const zvuk_entity_t *meta) {
    snprintf(res->title, sizeof(res->title), "%s", meta->title);
    snprintf(res->subtitle, sizeof(res->subtitle), "%s", meta->subtitle);
    snprintf(res->date, sizeof(res->date), "%s", meta->date);
    snprintf(res->entity_kind, sizeof(res->entity_kind), "%s", meta->kind);
    res->track_count = meta->track_count;
}

static bool run_release(zvuk_job_request_t *req, zvuk_job_result_t *res, zvuk_error_t *err) {
    zvuk_entity_t meta;
    memset(&meta, 0, sizeof(meta));
    if (!zvuk_api_release(req->id, &meta, &res->tracks, err)) return false;
    result_copy_meta(res, &meta);
    return true;
}

static bool run_artist(zvuk_job_request_t *req, zvuk_job_result_t *res, zvuk_error_t *err) {
    zvuk_entity_t meta;
    memset(&meta, 0, sizeof(meta));
    if (!zvuk_api_artist(req->id, &meta, &res->entities, err)) return false;
    result_copy_meta(res, &meta);
    return true;
}

static bool run_playlist(zvuk_job_request_t *req, zvuk_job_result_t *res, zvuk_error_t *err) {
    if (req->kind == ZVUK_JOB_PLAYLIST_MORE)
        return zvuk_api_playlist_tracks(req->id, req->offset, ZVUK_PLAYLIST_PAGE, &res->tracks, err);
    zvuk_entity_t meta;
    memset(&meta, 0, sizeof(meta));
    if (!zvuk_api_playlist_info(req->id, &meta, err)) return false;
    result_copy_meta(res, &meta);
    return zvuk_api_playlist_tracks(req->id, 0, ZVUK_PLAYLIST_PAGE, &res->tracks, err);
}

static bool run_editorial(zvuk_job_result_t *res, zvuk_error_t *err) {
    zvuk_id_list_t ids;
    memset(&ids, 0, sizeof(ids));
    bool ok = zvuk_api_editorial_ids(&ids, err);
    if (ok) ok = zvuk_api_playlists_by_ids(&ids, &res->entities, err);
    zvuk_id_list_free(&ids);
    return ok;
}

static bool run_like(zvuk_job_request_t *req, zvuk_job_result_t *res, zvuk_error_t *err) {
    snprintf(res->like_type, sizeof(res->like_type), "%s", req->extra);
    return zvuk_api_set_like(req->id, req->extra, req->add, err);
}

static bool run_create(zvuk_job_request_t *req, zvuk_job_result_t *res, zvuk_error_t *err) {
    if (!zvuk_api_create_playlist_id(req->name, res->id, sizeof(res->id), err)) return false;
    if (!req->extra[0]) return true;
    if (!res->id[0]) {
        zvuk_error_set_text(err, "Сервер не вернул id нового плейлиста");
        return false;
    }
    return zvuk_api_add_to_playlist(res->id, req->extra, err);
}

static bool run_test_token(zvuk_error_t *err) {
    cJSON *data = NULL;
    if (!zvuk_gql("zvukTest", "query zvukTest { __typename }", NULL, &data, err)) return false;
    cJSON_Delete(data);
    return true;
}

static bool run_play(zvuk_job_request_t *req, zvuk_job_result_t *res, zvuk_error_t *err) {
    int count = req->play_count, start = req->play_start;
    if (!req->play_tracks || count <= 0 || start < 0 || start >= count) {
        zvuk_error_set_text(err, "Нечего играть");
        return false;
    }
    remote_track_meta_t *metas = calloc((size_t) count, sizeof(*metas));
    if (!metas) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    for (int i = 0; i < count; i++) zvuk_track_fill_meta(&req->play_tracks[i], &metas[i]);
    remote_track_meta_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    if (!zvuk_resolve_sync(metas[start].track_id, current_settings.zvuk_quality, &tmp, err)) {
        free(metas);
        return false;
    }
    remote_track_meta_t *m = &metas[start];
    snprintf(m->stream_url, sizeof(m->stream_url), "%s", tmp.stream_url);
    snprintf(m->codec, sizeof(m->codec), "%s", tmp.codec);
    m->bitrate_kbps = tmp.bitrate_kbps;
    m->url_ttl_s = tmp.url_ttl_s;
    m->resolve_stream = true;
    m->verify_tls = true;
    res->play_metas = metas;
    res->play_count = count;
    res->play_start = start;
    return true;
}

static bool job_run(zvuk_job_request_t *req, zvuk_job_result_t *res, zvuk_error_t *err) {
    switch (req->kind) {
        case ZVUK_JOB_SEARCH:
            return zvuk_api_search(req->name, 40, &res->search, err);
        case ZVUK_JOB_COLLECTION_TRACKS:
        case ZVUK_JOB_COLLECTION_RELEASES:
        case ZVUK_JOB_COLLECTION_ARTISTS:
        case ZVUK_JOB_COLLECTION_PLAYLISTS:
        case ZVUK_JOB_MY_PLAYLISTS:
        case ZVUK_JOB_CHOOSER:
            return run_collection(req, res, err);
        case ZVUK_JOB_EDITORIAL:
            return run_editorial(res, err);
        case ZVUK_JOB_POWER:
            return zvuk_api_power(&res->entities, err);
        case ZVUK_JOB_RELEASE:
            return run_release(req, res, err);
        case ZVUK_JOB_ARTIST:
            return run_artist(req, res, err);
        case ZVUK_JOB_PLAYLIST:
        case ZVUK_JOB_PLAYLIST_MORE:
            return run_playlist(req, res, err);
        case ZVUK_JOB_BOOK:
            return zvuk_api_book(req->id, &res->work, err);
        case ZVUK_JOB_PODCAST:
            return zvuk_api_podcast(req->id, &res->work, err);
        case ZVUK_JOB_LIKE:
            return run_like(req, res, err);
        case ZVUK_JOB_CREATE_PLAYLIST:
            return run_create(req, res, err);
        case ZVUK_JOB_RENAME_PLAYLIST:
            return zvuk_api_rename_playlist(req->id, req->name, err);
        case ZVUK_JOB_DELETE_PLAYLIST:
            return zvuk_api_delete_playlist(req->id, err);
        case ZVUK_JOB_ADD_TO_PLAYLIST:
            return zvuk_api_add_to_playlist(req->id, req->extra, err);
        case ZVUK_JOB_TEST_TOKEN:
            return run_test_token(err);
        case ZVUK_JOB_PLAY:
            return run_play(req, res, err);
        default:
            return false;
    }
}

static void * job_thread_func(void *arg) {
    zvuk_job_request_t *req = arg;
    zvuk_error_t err;
    memset(&err, 0, sizeof(err));
    bool ok = job_run(req, &job_result, &err);
    job_result.ok = ok;
    if (!ok) {
        zvuk_error_text(&err, job_result.error, sizeof(job_result.error));
        zvuk_job_result_free(&job_result);
    }
    free((void *) req->play_tracks);
    free(req);
    atomic_store_explicit(&job_done, true, memory_order_release);
    worker_notify_ui();
    return NULL;
}

/* ---- запуск, отмена, опрос ---- */

static void job_busy_title(const zvuk_job_request_t *req, char *out, size_t size) {
    switch (req->kind) {
        case ZVUK_JOB_SEARCH:
            snprintf(out, size, "Ищу: %s", req->name);
            break;
        case ZVUK_JOB_COLLECTION_TRACKS:
        case ZVUK_JOB_COLLECTION_RELEASES:
        case ZVUK_JOB_COLLECTION_ARTISTS:
        case ZVUK_JOB_COLLECTION_PLAYLISTS:
            snprintf(out, size, "Загружаю избранное…");
            break;
        case ZVUK_JOB_MY_PLAYLISTS:
        case ZVUK_JOB_CHOOSER:
            snprintf(out, size, "Загружаю плейлисты…");
            break;
        case ZVUK_JOB_EDITORIAL:
            snprintf(out, size, "Загружаю подборки…");
            break;
        case ZVUK_JOB_POWER:
            snprintf(out, size, "Ищу «Сила Звука»…");
            break;
        case ZVUK_JOB_RELEASE:
            snprintf(out, size, "Загружаю альбом…");
            break;
        case ZVUK_JOB_ARTIST:
            snprintf(out, size, "Загружаю дискографию…");
            break;
        case ZVUK_JOB_PLAYLIST:
            snprintf(out, size, "Загружаю плейлист…");
            break;
        case ZVUK_JOB_PLAYLIST_MORE:
            snprintf(out, size, "Загружаю ещё…");
            break;
        case ZVUK_JOB_BOOK:
            snprintf(out, size, "Загружаю главы…");
            break;
        case ZVUK_JOB_PODCAST:
            snprintf(out, size, "Загружаю выпуски…");
            break;
        case ZVUK_JOB_LIKE:
            snprintf(out, size, "Обновляю…");
            break;
        case ZVUK_JOB_CREATE_PLAYLIST:
            snprintf(out, size, "Создаю плейлист…");
            break;
        case ZVUK_JOB_RENAME_PLAYLIST:
            snprintf(out, size, "Переименовываю…");
            break;
        case ZVUK_JOB_DELETE_PLAYLIST:
            snprintf(out, size, "Удаляю плейлист…");
            break;
        case ZVUK_JOB_ADD_TO_PLAYLIST:
            snprintf(out, size, "Добавляю…");
            break;
        case ZVUK_JOB_TEST_TOKEN:
            snprintf(out, size, "Проверяю токен…");
            break;
        case ZVUK_JOB_PLAY:
            snprintf(out, size, "Загружаю трек…");
            break;
        default:
            snprintf(out, size, "Звук…");
            break;
    }
}

static void job_cancel_cb(void *user) {
    (void) user;
    if (job_busy) job_abandoned = true;
}

bool zvuk_job_start(const zvuk_job_request_t *request) {
    if (!request) return false;
    if (job_busy) {
        show_info_toast("Предыдущий запрос ещё выполняется");
        return false;
    }
    if (!zvuk_wifi_guard()) return false;
    zvuk_job_request_t *copy = malloc(sizeof(*copy));
    if (!copy) {
        show_error_toast("Не хватило памяти");
        return false;
    }
    *copy = *request;
    copy->play_tracks = NULL;
    if (request->play_tracks && request->play_count > 0) {
        zvuk_track_t *tracks = malloc(sizeof(*tracks) * (size_t) request->play_count);
        if (!tracks) {
            free(copy);
            show_error_toast("Не хватило памяти");
            return false;
        }
        memcpy(tracks, request->play_tracks, sizeof(*tracks) * (size_t) request->play_count);
        copy->play_tracks = tracks;
    }
    memset(&job_result, 0, sizeof(job_result));
    job_result.kind = request->kind;
    job_result.add = request->add;
    job_result.offset = request->offset;
    snprintf(job_result.id, sizeof(job_result.id), "%s", request->id);
    snprintf(job_result.name, sizeof(job_result.name), "%s", request->name);
    snprintf(job_result.extra, sizeof(job_result.extra), "%s", request->extra);
    job_abandoned = false;
    atomic_store_explicit(&job_done, false, memory_order_relaxed);
    job_started_at = lv_tick_get();
    job_busy = true;
    char title[192];
    job_busy_title(request, title, sizeof(title));
    job_token = gui_busy_show(title, "");
    gui_busy_set_cancel(job_token, job_cancel_cb, NULL);
    if (worker_thread_create(&job_thread, WORKER_STACK_HTTP, job_thread_func, copy) != 0) {
        job_busy = false;
        gui_busy_set_cancel(job_token, NULL, NULL);
        gui_busy_hide(job_token);
        job_token = 0;
        free((void *) copy->play_tracks);
        free(copy);
        show_error_toast("Не удалось запустить поток");
        return false;
    }
    return true;
}

static bool job_commit(zvuk_job_result_t *res) {
    switch (res->kind) {
        case ZVUK_JOB_SEARCH:
        case ZVUK_JOB_COLLECTION_TRACKS:
        case ZVUK_JOB_COLLECTION_RELEASES:
        case ZVUK_JOB_COLLECTION_ARTISTS:
        case ZVUK_JOB_COLLECTION_PLAYLISTS:
        case ZVUK_JOB_MY_PLAYLISTS:
        case ZVUK_JOB_EDITORIAL:
        case ZVUK_JOB_POWER:
        case ZVUK_JOB_RELEASE:
        case ZVUK_JOB_ARTIST:
        case ZVUK_JOB_PLAYLIST:
        case ZVUK_JOB_PLAYLIST_MORE:
        case ZVUK_JOB_BOOK:
        case ZVUK_JOB_PODCAST:
        case ZVUK_JOB_CHOOSER:
            return zvuk_views_commit(res);
        case ZVUK_JOB_LIKE:
        case ZVUK_JOB_CREATE_PLAYLIST:
        case ZVUK_JOB_RENAME_PLAYLIST:
        case ZVUK_JOB_DELETE_PLAYLIST:
        case ZVUK_JOB_ADD_TO_PLAYLIST:
            return zvuk_actions_commit(res);
        case ZVUK_JOB_TEST_TOKEN:
            return zvuk_settings_commit(res);
        case ZVUK_JOB_PLAY:
            return zvuk_play_commit(res);
        default:
            return false;
    }
}

void poll_zvuk_busy(void) {
    if (!job_busy) return;
    if (gui_navigation_transition_in_progress()) return;
    if (job_abandoned && job_token) {
        gui_busy_hide(job_token);
        job_token = 0;
    }
    if (!job_abandoned && lv_tick_elaps(job_started_at) >= ZVUK_REQUEST_TIMEOUT_MS) {
        job_abandoned = true;
        gui_busy_hide(job_token);
        job_token = 0;
        show_error_toast("Сервер не ответил");
    }
    if (!atomic_load_explicit(&job_done, memory_order_acquire)) return;
    /* Ушли с экрана ожидания другим путём — считаем это отменой. */
    if (job_token && lv_screen_active() != gui_busy_get_screen()) job_abandoned = true;
    job_busy = false;
    pthread_join(job_thread, NULL);
    if (job_token) gui_busy_set_cancel(job_token, NULL, NULL);
    bool abandoned = job_abandoned;
    bool success = job_result.ok && !abandoned;
    int depth_before = gui_navigation_get_depth();
    if (success) success = job_commit(&job_result);
    if (!abandoned) {
        zvuk_dismiss_busy(depth_before, job_token);
        job_token = 0;
        if (!success) {
            const char *msg = job_result.error[0] ? job_result.error : "Не удалось выполнить запрос";
            show_error_toast(msg);
        }
    }
    zvuk_job_result_free(&job_result);
}

void zvuk_jobs_cancel(void) {
    if (job_busy) job_abandoned = true;
}

void zvuk_jobs_join(void) {
    if (!job_busy) return;
    pthread_join(job_thread, NULL);
    job_busy = false;
    if (job_token) {
        gui_busy_set_cancel(job_token, NULL, NULL);
        gui_busy_hide(job_token);
        job_token = 0;
    }
    zvuk_job_result_free(&job_result);
}

void zvuk_jobs_teardown(void) {
    zvuk_jobs_cancel();
    zvuk_jobs_join();
    zvuk_collection_clear();
}
