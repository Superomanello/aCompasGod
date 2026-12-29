#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "lvgl/lvgl.h"

#include "gui_zvuk.h"
#include "../../shell/gui_notifications.h"
#include "../../widgets/lists/compact_list.h"
#include "../../widgets/builders/screen_builders.h"
#include "../../../network/services/zvuk_api.h"
#include "../../../library/remote/remote_track.h"

/* Дедлайн одного фонового запроса каталога. */
#define ZVUK_REQUEST_TIMEOUT_MS 30000U
/* Сколько экранов-списков живёт одновременно. */
#define ZVUK_SLOT_COUNT 6

/* ---- модель строк экрана-списка ---- */
typedef enum {
    ZVUK_ROW_TRACK = 0,
    ZVUK_ROW_RELEASE,
    ZVUK_ROW_ARTIST,
    ZVUK_ROW_PLAYLIST,
    ZVUK_ROW_BOOK,
    ZVUK_ROW_PODCAST,
    ZVUK_ROW_PLAY_ALL,
    ZVUK_ROW_LOAD_MORE,
    ZVUK_ROW_ACTION,
    ZVUK_ROW_HEADER,
} zvuk_row_kind_t;

typedef enum {
    ZVUK_ACTION_NONE = 0,
    ZVUK_ACTION_CREATE_PLAYLIST,
    ZVUK_ACTION_CREATE_PLAYLIST_FOR_TRACK,
} zvuk_row_action_t;

typedef struct {
    zvuk_row_kind_t kind;
    int index;   /* индекс в tracks / entities слота */
    int action;  /* zvuk_row_action_t для ZVUK_ROW_ACTION */
} zvuk_row_t;

typedef struct {
    zvuk_entity_t entity;
    zvuk_row_kind_t kind;
} zvuk_slot_entity_t;

typedef struct {
    lv_obj_t * screen;
    lv_obj_t * list;
    lv_obj_t * title_label;
    char ** owned;               /* строки, на которые ссылаются строки списка */
    int owned_count;
    zvuk_row_t * rows;
    int row_count;
    zvuk_track_list_t tracks;
    zvuk_slot_entity_t * entities;
    int entity_count, entity_cap;
    bool has_play_all;
    bool has_load_more;
    bool editable_playlists;     /* «Мои плейлисты»: переименование и удаление */
    bool chooser;                /* выбор плейлиста для добавления трека */
    bool search_headers;         /* группы поиска с заголовками разделов */
    bool is_collection;          /* экран избранного: элемент можно убрать лайком */
    zvuk_row_kind_t collection_kind;
    const char * empty_heading;  /* статическая строка */
    char playlist_id[ZVUK_ID_MAX];
    char chooser_track_id[ZVUK_ID_MAX];
    char title[192];
} zvuk_slot_t;

extern zvuk_slot_t zvuk_slots[ZVUK_SLOT_COUNT];

/* ---- фоновые запросы ---- */
typedef enum {
    ZVUK_JOB_SEARCH = 0,
    ZVUK_JOB_COLLECTION_TRACKS,
    ZVUK_JOB_COLLECTION_RELEASES,
    ZVUK_JOB_COLLECTION_ARTISTS,
    ZVUK_JOB_COLLECTION_PLAYLISTS,
    ZVUK_JOB_MY_PLAYLISTS,
    ZVUK_JOB_EDITORIAL,
    ZVUK_JOB_POWER,
    ZVUK_JOB_RELEASE,
    ZVUK_JOB_ARTIST,
    ZVUK_JOB_PLAYLIST,
    ZVUK_JOB_PLAYLIST_MORE,
    ZVUK_JOB_BOOK,
    ZVUK_JOB_PODCAST,
    ZVUK_JOB_CHOOSER,
    ZVUK_JOB_LIKE,
    ZVUK_JOB_CREATE_PLAYLIST,
    ZVUK_JOB_RENAME_PLAYLIST,
    ZVUK_JOB_DELETE_PLAYLIST,
    ZVUK_JOB_ADD_TO_PLAYLIST,
    ZVUK_JOB_TEST_TOKEN,
    ZVUK_JOB_PLAY,
} zvuk_job_kind_t;

typedef struct {
    zvuk_job_kind_t kind;
    char id[ZVUK_ID_MAX * 2];      /* id объекта / плейлиста */
    char name[ZVUK_TITLE_MAX];     /* запрос поиска, имя плейлиста, его название для тоста */
    char extra[ZVUK_ID_MAX * 2];   /* тип лайка, id трека для добавления */
    int offset;                    /* догрузка плейлиста */
    bool add;                      /* лайк: добавить или убрать */
    const zvuk_track_t * play_tracks;
    int play_count, play_start;
} zvuk_job_request_t;

/* Итог фонового запроса. Воркер пишет его до done_flag, UI читает после join. */
typedef struct {
    zvuk_job_kind_t kind;
    bool ok;
    char error[256];
    char id[ZVUK_ID_MAX * 2];
    char name[ZVUK_TITLE_MAX];
    char extra[ZVUK_ID_MAX * 2];
    char like_type[16];
    bool add;
    int offset;
    bool has_collection;
    zvuk_id_list_t coll_tracks, coll_playlists, coll_releases, coll_artists;
    zvuk_track_list_t tracks;
    zvuk_entity_list_t entities;
    zvuk_search_t search;
    zvuk_spoken_work_t work;
    char title[ZVUK_TITLE_MAX];
    char subtitle[ZVUK_ARTISTS_MAX];
    char date[ZVUK_DATE_MAX];
    char entity_kind[16];
    int track_count;
    remote_track_meta_t * play_metas;
    int play_count, play_start;
} zvuk_job_result_t;

/* ---- кэш избранного (id-списки коллекции) ---- */
typedef struct {
    bool loaded;
    zvuk_id_list_t tracks, playlists, releases, artists;
} zvuk_collection_cache_t;

extern zvuk_collection_cache_t zvuk_collection;

/* gui_zvuk.c */
bool zvuk_wifi_guard(void);
void zvuk_dismiss_busy(int depth_before, gui_busy_handle_t token);

/* gui_zvuk_jobs.c */
void zvuk_jobs_init(void);
void zvuk_jobs_teardown(void);
void zvuk_jobs_cancel(void);
void zvuk_jobs_join(void);
bool zvuk_jobs_busy(void);
bool zvuk_job_start(const zvuk_job_request_t * request);
const char * zvuk_quality_short_label(void);
const char * zvuk_quality_option_label(int quality);
const char * zvuk_track_plural(int n);
void zvuk_collection_clear(void);
bool zvuk_collection_contains(zvuk_row_kind_t kind, const char * id);
void zvuk_collection_set(zvuk_row_kind_t kind, const char * id, bool present);
zvuk_row_kind_t zvuk_kind_from_like_type(const char * type);
const char * zvuk_like_type_for_kind(zvuk_row_kind_t kind);

/* gui_zvuk_views.c */
void zvuk_views_init(void);
void zvuk_views_teardown(void);
bool zvuk_views_commit(zvuk_job_result_t * res);
void zvuk_views_open_favorites_menu(void);
void zvuk_views_open_search_prompt(void);
void zvuk_views_start_collection(int section);
void zvuk_views_start_my_playlists(void);
void zvuk_views_start_editorial(void);
void zvuk_views_start_power(void);
void zvuk_views_open_entity(zvuk_row_kind_t kind, const char * id, const char * title);
void zvuk_views_start_load_more(zvuk_slot_t * slot);
void zvuk_views_start_chooser(const char * track_id, const char * track_title);
void zvuk_slot_clear(zvuk_slot_t * slot);
void zvuk_slot_reset(zvuk_slot_t * slot, const char * title, const char * empty_heading);
void zvuk_slot_rebuild(zvuk_slot_t * slot);
void zvuk_slot_push_entity(zvuk_slot_t * slot, const zvuk_entity_t * entity, zvuk_row_kind_t kind);
void zvuk_views_rename_playlist(const char * id, const char * title);
void zvuk_views_remove_playlist(const char * id);
void zvuk_views_add_playlist(const char * id, const char * title);
void zvuk_views_on_like_changed(zvuk_row_kind_t kind, const char * id, bool add);
void zvuk_views_refresh_now_playing(void);

/* gui_zvuk_actions.c */
void zvuk_actions_open_track_menu(zvuk_slot_t * slot, int track_index);
void zvuk_actions_open_entity_menu(zvuk_slot_t * slot, zvuk_row_kind_t kind, int entity_index);
bool zvuk_actions_commit(zvuk_job_result_t * res);
void zvuk_actions_teardown(void);
void zvuk_actions_start_create_prompt(const char * add_track_id);
void zvuk_actions_start_rename_prompt(const char * id, const char * title);
void zvuk_actions_start_delete_playlist(const char * id, const char * title);
void zvuk_actions_start_add_to_playlist(const char * playlist_id, const char * playlist_name,
                                        const char * track_id);
void zvuk_actions_start_like(zvuk_row_kind_t kind, const char * id);

/* gui_zvuk_play.c */
void zvuk_play_start(const zvuk_track_t * tracks, int count, int start_index);
bool zvuk_play_commit(zvuk_job_result_t * res);

/* gui_zvuk_download.c */
void zvuk_download_start(const zvuk_track_t * track);
void zvuk_download_cancel(void);
void zvuk_download_join(void);
bool zvuk_download_active(void);

/* gui_zvuk_settings.c */
void gui_zvuk_settings_build(void);
void gui_zvuk_settings_delete(void);
void gui_zvuk_settings_open_cb(lv_event_t * e);
bool zvuk_settings_commit(zvuk_job_result_t * res);
