#include "../../application/gui.h"
#include "../../appearance/gui_theme.h"
#include "../../shell/gui_navigation.h"
#include "../../text/rendering/gui_text_input.h"
#include "gui_zvuk_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static lv_obj_t * action_popup;
static lv_obj_t * action_backdrop;
static gui_popup_t zvuk_confirm_popup;

/* Цель, выбранная долгим нажатием: меню строится заново под каждый объект,
 * а колбэкам нужны его id и название. */
static zvuk_row_kind_t action_target_kind;
static char action_target_id[ZVUK_ID_MAX];
static char action_target_title[ZVUK_TITLE_MAX];
static zvuk_track_t action_target_track;

/* Параметры открытых текстовых вводов и подтверждения. */
static char action_add_track_id[ZVUK_ID_MAX];
static char action_rename_id[ZVUK_ID_MAX];
static char action_delete_id[ZVUK_ID_MAX];
static char action_delete_title[ZVUK_TITLE_MAX];

/* ---- вспомогательное ---- */

static void actions_menu_hide(void) {
    if (action_backdrop) gui_popup_backdrop_hide(action_backdrop);
}

static void actions_menu_backdrop_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) actions_menu_hide();
}

static void actions_menu_destroy(void) {
    if (action_backdrop) {
        lv_obj_delete(action_backdrop);
        action_backdrop = NULL;
        action_popup = NULL;
    }
}

static void actions_menu_show(const menu_popup_row_t *rows, int count) {
    actions_menu_destroy();
    action_popup = build_menu_popup(rows, count, actions_menu_backdrop_cb, &action_backdrop);
    if (!action_backdrop) return;
    gui_popup_backdrop_show(action_backdrop);
    if (action_popup) lv_obj_remove_flag(action_popup, LV_OBJ_FLAG_HIDDEN);
}

static void actions_menu_cancel_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) actions_menu_hide();
}

static bool actions_trim(char *out, size_t size, const char *in) {
    if (!out || size == 0) return false;
    out[0] = '\0';
    if (!in) return false;
    while (*in == ' ' || *in == '\t' || *in == '\n' || *in == '\r') in++;
    snprintf(out, size, "%s", in);
    size_t n = strlen(out);
    while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '\t' || out[n - 1] == '\n' || out[n - 1] == '\r'))
        out[--n] = '\0';
    return n > 0;
}

/* ---- запуск действий ---- */

void zvuk_actions_start_like(zvuk_row_kind_t kind, const char *id) {
    const char *type = zvuk_like_type_for_kind(kind);
    if (!type || !id || !id[0]) return;
    zvuk_job_request_t req = {0};
    req.kind = ZVUK_JOB_LIKE;
    snprintf(req.id, sizeof(req.id), "%s", id);
    snprintf(req.extra, sizeof(req.extra), "%s", type);
    req.add = !zvuk_collection_contains(kind, id);
    zvuk_job_start(&req);
}

static void create_prompt_done(const char *text, void * user_data) {
    (void) user_data;
    char name[ZVUK_TITLE_MAX];
    if (!actions_trim(name, sizeof(name), text)) return;
    zvuk_job_request_t req = {0};
    req.kind = ZVUK_JOB_CREATE_PLAYLIST;
    snprintf(req.name, sizeof(req.name), "%s", name);
    snprintf(req.extra, sizeof(req.extra), "%s", action_add_track_id);
    zvuk_job_start(&req);
}

void zvuk_actions_start_create_prompt(const char *add_track_id) {
    memset(action_add_track_id, 0, sizeof(action_add_track_id));
    if (add_track_id) snprintf(action_add_track_id, sizeof(action_add_track_id), "%s", add_track_id);
    show_text_entry("Новый плейлист", "", false, false, create_prompt_done, NULL);
}

static void rename_prompt_done(const char *text, void * user_data) {
    (void) user_data;
    char name[ZVUK_TITLE_MAX];
    if (!actions_trim(name, sizeof(name), text)) return;
    zvuk_job_request_t req = {0};
    req.kind = ZVUK_JOB_RENAME_PLAYLIST;
    snprintf(req.id, sizeof(req.id), "%s", action_rename_id);
    snprintf(req.name, sizeof(req.name), "%s", name);
    zvuk_job_start(&req);
}

void zvuk_actions_start_rename_prompt(const char *id, const char *title) {
    if (!id || !id[0]) return;
    snprintf(action_rename_id, sizeof(action_rename_id), "%s", id);
    show_text_entry("Переименовать плейлист", title ? title : "", false, false, rename_prompt_done, NULL);
}

void zvuk_actions_start_add_to_playlist(const char *playlist_id, const char *playlist_name,
                                        const char *track_id) {
    if (!playlist_id || !playlist_id[0] || !track_id || !track_id[0]) return;
    zvuk_job_request_t req = {0};
    req.kind = ZVUK_JOB_ADD_TO_PLAYLIST;
    snprintf(req.id, sizeof(req.id), "%s", playlist_id);
    snprintf(req.name, sizeof(req.name), "%s", playlist_name ? playlist_name : "");
    snprintf(req.extra, sizeof(req.extra), "%s", track_id);
    zvuk_job_start(&req);
}

/* ---- подтверждение удаления ---- */

static void delete_confirm_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    gui_popup_hide(&zvuk_confirm_popup);
    zvuk_job_request_t req = {0};
    req.kind = ZVUK_JOB_DELETE_PLAYLIST;
    snprintf(req.id, sizeof(req.id), "%s", action_delete_id);
    snprintf(req.name, sizeof(req.name), "%s", action_delete_title);
    zvuk_job_start(&req);
}

static void delete_cancel_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) gui_popup_hide(&zvuk_confirm_popup);
}

void zvuk_actions_start_delete_playlist(const char *id, const char *title) {
    if (!id || !id[0]) return;
    snprintf(action_delete_id, sizeof(action_delete_id), "%s", id);
    snprintf(action_delete_title, sizeof(action_delete_title), "%s", title ? title : "плейлист");
    gui_popup_teardown(&zvuk_confirm_popup);
    char question[160];
    snprintf(question, sizeof(question), "Удалить «%.110s»?", action_delete_title);
    zvuk_confirm_popup.popup = build_confirm_popup(
        question, LV_LABEL_LONG_WRAP, NULL, NULL, "Да, удалить", lv_color_hex(GUI_BREEZE_NEGATIVE),
        delete_confirm_cb, NULL, "Нет, отмена", accent_lv_color(), delete_cancel_cb, NULL,
        delete_cancel_cb, &zvuk_confirm_popup.backdrop);
    if (zvuk_confirm_popup.popup) gui_popup_show(&zvuk_confirm_popup);
}

/* ---- пункты меню долгого нажатия ---- */

static void menu_track_like_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    actions_menu_hide();
    zvuk_actions_start_like(ZVUK_ROW_TRACK, action_target_id);
}

static void menu_track_add_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    actions_menu_hide();
    zvuk_views_start_chooser(action_target_id, action_target_title);
}

static void menu_track_download_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    actions_menu_hide();
    zvuk_download_start(&action_target_track);
}

static void menu_entity_like_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    actions_menu_hide();
    zvuk_actions_start_like(action_target_kind, action_target_id);
}

static void menu_entity_rename_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    actions_menu_hide();
    zvuk_actions_start_rename_prompt(action_target_id, action_target_title);
}

static void menu_entity_delete_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    actions_menu_hide();
    zvuk_actions_start_delete_playlist(action_target_id, action_target_title);
}

void zvuk_actions_open_track_menu(zvuk_slot_t *slot, int track_index) {
    if (!slot || track_index < 0 || track_index >= slot->tracks.count) return;
    action_target_kind = ZVUK_ROW_TRACK;
    action_target_track = slot->tracks.items[track_index];
    snprintf(action_target_id, sizeof(action_target_id), "%s", action_target_track.id);
    snprintf(action_target_title, sizeof(action_target_title), "%s", action_target_track.title);
    bool liked = zvuk_collection_contains(ZVUK_ROW_TRACK, action_target_id);
    const menu_popup_row_t rows[] = {
        { liked ? "Убрать из избранного" : "В избранное", menu_track_like_cb, false, false, NULL },
        { "Добавить в плейлист…", menu_track_add_cb, false, false, NULL },
        { "Скачать", menu_track_download_cb, false, false, NULL },
        { "Отмена", actions_menu_cancel_cb, false, true, NULL },
    };
    actions_menu_show(rows, (int) (sizeof(rows) / sizeof(rows[0])));
}

void zvuk_actions_open_entity_menu(zvuk_slot_t *slot, zvuk_row_kind_t kind, int entity_index) {
    if (!slot || entity_index < 0 || entity_index >= slot->entity_count) return;
    if (kind != ZVUK_ROW_RELEASE && kind != ZVUK_ROW_ARTIST && kind != ZVUK_ROW_PLAYLIST) return;
    const zvuk_entity_t *entity = &slot->entities[entity_index].entity;
    action_target_kind = kind;
    snprintf(action_target_id, sizeof(action_target_id), "%s", entity->id);
    snprintf(action_target_title, sizeof(action_target_title), "%s", entity->title);
    bool liked = zvuk_collection_contains(kind, action_target_id);
    bool editable = kind == ZVUK_ROW_PLAYLIST && slot->editable_playlists;
    menu_popup_row_t rows[5];
    int count = 0;
    rows[count++] = (menu_popup_row_t){ liked ? "Убрать из избранного" : "В избранное",
                                        menu_entity_like_cb, false, false, NULL, false, false, false };
    if (editable) {
        rows[count++] = (menu_popup_row_t){ "Переименовать", menu_entity_rename_cb,
                                            false, false, NULL, false, false, false };
        rows[count++] = (menu_popup_row_t){ "Удалить", menu_entity_delete_cb,
                                            true, false, NULL, false, false, false };
    }
    rows[count++] = (menu_popup_row_t){ "Отмена", actions_menu_cancel_cb,
                                        false, true, NULL, false, false, false };
    actions_menu_show(rows, count);
}

/* ---- применение результатов действий ---- */

static void commit_like(zvuk_job_result_t *res) {
    zvuk_row_kind_t kind = zvuk_kind_from_like_type(res->like_type);
    if (kind == ZVUK_ROW_HEADER) return;
    zvuk_collection_set(kind, res->id, res->add);
    zvuk_views_on_like_changed(kind, res->id, res->add);
    if (res->add) show_info_toast("Добавлено в избранное");
    else show_info_toast("Убрано из избранного");
}

static void commit_create(zvuk_job_result_t *res) {
    if (res->id[0]) zvuk_views_add_playlist(res->id, res->name);
    if (res->extra[0]) show_info_toast("Плейлист создан, трек добавлен");
    else show_info_toast("Плейлист создан");
}

static void commit_rename(zvuk_job_result_t *res) {
    zvuk_views_rename_playlist(res->id, res->name);
    show_info_toast("Плейлист переименован");
}

static void commit_delete(zvuk_job_result_t *res) {
    zvuk_views_remove_playlist(res->id);
    show_info_toast("Плейлист удалён");
}

static void commit_add_to_playlist(zvuk_job_result_t *res) {
    char msg[200];
    if (res->name[0]) snprintf(msg, sizeof(msg), "Добавлено в «%s»", res->name);
    else snprintf(msg, sizeof(msg), "Добавлено в плейлист");
    show_info_toast(msg);
}

bool zvuk_actions_commit(zvuk_job_result_t *res) {
    if (!res) return false;
    switch (res->kind) {
        case ZVUK_JOB_LIKE: commit_like(res); return true;
        case ZVUK_JOB_CREATE_PLAYLIST: commit_create(res); return true;
        case ZVUK_JOB_RENAME_PLAYLIST: commit_rename(res); return true;
        case ZVUK_JOB_DELETE_PLAYLIST: commit_delete(res); return true;
        case ZVUK_JOB_ADD_TO_PLAYLIST: commit_add_to_playlist(res); return true;
        default: return false;
    }
}

void zvuk_actions_teardown(void) {
    actions_menu_destroy();
    gui_popup_teardown(&zvuk_confirm_popup);
    memset(&action_target_track, 0, sizeof(action_target_track));
    action_target_id[0] = '\0';
    action_target_title[0] = '\0';
    action_add_track_id[0] = '\0';
    action_rename_id[0] = '\0';
    action_delete_id[0] = '\0';
    action_delete_title[0] = '\0';
}
