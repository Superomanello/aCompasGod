#include "../../application/gui.h"
#include "../../../core/persistence/settings.h"
#include "../../../core/text/utf8_util.h"
#include "../../appearance/gui_theme.h"
#include "../../shell/gui_navigation.h"
#include "../../text/rendering/gui_text_input.h"
#include "../../player/queue/player_queue_model.h"
#include "../../../library/remote/zvuk/zvuk_resolve.h"
#include "gui_zvuk_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

zvuk_slot_t zvuk_slots[ZVUK_SLOT_COUNT];

/* id своих плейлистов: по ним «Мои плейлисты» и выбор плейлиста отличают
 * редактируемые списки от чужих подборок. */
static zvuk_id_list_t zvuk_my_playlists;

static lv_obj_t * zvuk_fav_popup;
static lv_obj_t * zvuk_fav_backdrop;

/* ---- строки, которыми владеет слот ---- */

typedef struct {
    char **items;
    int count, cap;
} zvuk_owned_t;

static char * owned_add(zvuk_owned_t *ol, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (ol->count == ol->cap) {
        int cap = ol->cap ? ol->cap * 2 : 16;
        char **items = realloc(ol->items, sizeof(*items) * (size_t) cap);
        if (!items) return NULL;
        ol->items = items;
        ol->cap = cap;
    }
    char *copy = strdup(buf);
    if (!copy) return NULL;
    ol->items[ol->count++] = copy;
    return copy;
}

static void owned_free(zvuk_owned_t *ol) {
    for (int i = 0; i < ol->count; i++) free(ol->items[i]);
    free(ol->items);
    memset(ol, 0, sizeof(*ol));
}

/* ---- построение строк слота ---- */

static const char * const zvuk_header_labels[] = {
    "Треки", "Альбомы", "Исполнители", "Плейлисты", "Книги", "Подкасты"
};

static bool slot_add_row(zvuk_slot_t *slot, zvuk_row_kind_t kind, int index, int action) {
    zvuk_row_t *rows = realloc(slot->rows, sizeof(*rows) * (size_t) (slot->row_count + 1));
    if (!rows) return false;
    slot->rows = rows;
    slot->rows[slot->row_count].kind = kind;
    slot->rows[slot->row_count].index = index;
    slot->rows[slot->row_count].action = action;
    slot->row_count++;
    return true;
}

static bool slot_append_entity(zvuk_slot_t *slot, const zvuk_entity_t *entity) {
    if (slot->entity_count == slot->entity_cap) {
        int cap = slot->entity_cap ? slot->entity_cap * 2 : 8;
        zvuk_slot_entity_t *items = realloc(slot->entities, sizeof(*items) * (size_t) cap);
        if (!items) return false;
        slot->entities = items;
        slot->entity_cap = cap;
    }
    slot->entities[slot->entity_count].entity = *entity;
    slot->entities[slot->entity_count].kind = ZVUK_ROW_RELEASE;
    return true;
}

void zvuk_slot_push_entity(zvuk_slot_t *slot, const zvuk_entity_t *entity, zvuk_row_kind_t kind) {
    if (!slot || !entity) return;
    if (!slot_append_entity(slot, entity)) return;
    int index = slot->entity_count;
    slot->entities[index].kind = kind;
    slot->entity_count++;
    slot_add_row(slot, kind, index, 0);
}

static void build_entity_item(compact_list_item_t *item, zvuk_owned_t *ol,
                              const zvuk_slot_entity_t *se) {
    const zvuk_entity_t *e = &se->entity;
    item->label = owned_add(ol, "%s", e->title[0] ? e->title : "Без названия");
    if (se->kind == ZVUK_ROW_PLAYLIST && e->track_count > 0)
        item->subtitle = owned_add(ol, "%d %s", e->track_count, zvuk_track_plural(e->track_count));
    else if (se->kind == ZVUK_ROW_RELEASE && e->subtitle[0] && e->date[0])
        item->subtitle = owned_add(ol, "%.4s · %s", e->date, e->subtitle);
    else if (se->kind != ZVUK_ROW_ARTIST && e->subtitle[0])
        item->subtitle = owned_add(ol, "%s", e->subtitle);
    else if (se->kind == ZVUK_ROW_RELEASE && e->date[0])
        item->subtitle = owned_add(ol, "%.4s", e->date);
}

static const char * build_track_subtitle(zvuk_owned_t *ol, const zvuk_track_t *t) {
    if (current_settings.zvuk_show_format && t->has_flac && !t->spoken) {
        if (t->artists[0]) return owned_add(ol, "%s · FLAC", t->artists);
        return owned_add(ol, "FLAC");
    }
    return owned_add(ol, "%s", t->artists);
}

static void build_row_item(zvuk_slot_t *slot, const zvuk_row_t *row, compact_list_item_t *item,
                           zvuk_owned_t *ol) {
    switch (row->kind) {
        case ZVUK_ROW_TRACK: {
            if (row->index < 0 || row->index >= slot->tracks.count) break;
            const zvuk_track_t *t = &slot->tracks.items[row->index];
            item->label = owned_add(ol, "%s", t->title[0] ? t->title : "Без названия");
            item->subtitle = build_track_subtitle(ol, t);
            break;
        }
        case ZVUK_ROW_PLAY_ALL:
            item->label = owned_add(ol, "Играть всё: %d %s · %s", slot->tracks.count,
                                    zvuk_track_plural(slot->tracks.count), zvuk_quality_short_label());
            item->is_action = true;
            break;
        case ZVUK_ROW_LOAD_MORE:
            item->label = owned_add(ol, "Загрузить ещё…");
            item->is_action = true;
            break;
        case ZVUK_ROW_ACTION:
            item->label = owned_add(ol, "%s", row->action == ZVUK_ACTION_CREATE_PLAYLIST_FOR_TRACK
                                              ? "Создать плейлист и добавить трек"
                                              : "Создать плейлист");
            item->is_action = true;
            break;
        case ZVUK_ROW_HEADER: {
            int h = row->index;
            if (h < 0 || h >= (int) (sizeof(zvuk_header_labels) / sizeof(zvuk_header_labels[0]))) break;
            item->label = zvuk_header_labels[h];
            item->is_section_header = true;
            break;
        }
        default:
            if (row->index >= 0 && row->index < slot->entity_count)
                build_entity_item(item, ol, &slot->entities[row->index]);
            break;
    }
    if (!item->label) item->label = "";
}

void zvuk_slot_rebuild(zvuk_slot_t *slot) {
    if (!slot || !slot->list) return;
    zvuk_owned_t ol = {0};
    int count = slot->row_count;
    compact_list_item_t *items = calloc((size_t) (count > 0 ? count : 1), sizeof(*items));
    if (!items) return;
    for (int i = 0; i < count; i++) build_row_item(slot, &slot->rows[i], &items[i], &ol);
    compact_list_set_items(slot->list, items, count);
    free(items);
    for (int i = 0; i < slot->owned_count; i++) free(slot->owned[i]);
    free(slot->owned);
    slot->owned = ol.items;
    slot->owned_count = ol.count;
}

void zvuk_slot_clear(zvuk_slot_t *slot) {
    if (!slot) return;
    lv_obj_t *screen = slot->screen, *list = slot->list, *title = slot->title_label;
    if (list) {
        compact_list_set_items(list, NULL, 0);
        compact_list_set_empty_heading(list, NULL);
    }
    for (int i = 0; i < slot->owned_count; i++) free(slot->owned[i]);
    free(slot->owned);
    free(slot->rows);
    zvuk_track_list_free(&slot->tracks);
    free(slot->entities);
    memset(slot, 0, sizeof(*slot));
    slot->screen = screen;
    slot->list = list;
    slot->title_label = title;
}

void zvuk_slot_reset(zvuk_slot_t *slot, const char *title, const char *empty_heading) {
    zvuk_slot_clear(slot);
    snprintf(slot->title, sizeof(slot->title), "%s", title ? title : "");
    slot->empty_heading = empty_heading;
    if (slot->title_label) {
        lv_label_set_text(slot->title_label, slot->title);
        screen_title_fit(slot->title_label);
    }
    if (slot->list) compact_list_set_empty_heading(slot->list, empty_heading);
}

/* ---- выбор слота и открытие экранов ---- */

static zvuk_slot_t * views_acquire_slot(void) {
    for (int i = 0; i < ZVUK_SLOT_COUNT; i++) {
        if (zvuk_slots[i].screen && !gui_navigation_contains(zvuk_slots[i].screen))
            return &zvuk_slots[i];
    }
    zvuk_slot_t *slot = &zvuk_slots[0];
    if (slot->screen) gui_navigation_remove_screen_instances(&slot->screen, 1);
    return slot;
}

static zvuk_slot_t * slot_for_screen(lv_obj_t *screen) {
    for (int i = 0; i < ZVUK_SLOT_COUNT; i++)
        if (zvuk_slots[i].screen == screen) return &zvuk_slots[i];
    return NULL;
}

static void slot_push_entity_list(zvuk_slot_t *slot, const zvuk_entity_list_t *list,
                                  zvuk_row_kind_t kind) {
    for (int i = 0; i < list->count; i++) zvuk_slot_push_entity(slot, &list->items[i], kind);
}

static void slot_fill_tracks(zvuk_slot_t *slot, const zvuk_track_list_t *src, bool play_all,
                             bool load_more) {
    for (int i = 0; i < src->count; i++) {
        if (!zvuk_track_list_push(&slot->tracks, &src->items[i])) break;
    }
    slot->has_play_all = play_all && slot->tracks.count > 0;
    slot->has_load_more = load_more;
    if (slot->has_play_all) slot_add_row(slot, ZVUK_ROW_PLAY_ALL, 0, 0);
    for (int i = 0; i < slot->tracks.count; i++) slot_add_row(slot, ZVUK_ROW_TRACK, i, 0);
    if (slot->has_load_more) slot_add_row(slot, ZVUK_ROW_LOAD_MORE, 0, 0);
}

static void views_open_slot(zvuk_slot_t *slot) {
    zvuk_slot_rebuild(slot);
    if (slot->list) compact_list_scroll_to_index(slot->list, 0);
    if (slot->screen) nav_push(slot->screen);
}

/* ---- кэш избранного и своих плейлистов ---- */

static void collection_cache_apply(zvuk_job_result_t *res) {
    zvuk_id_list_free(&zvuk_collection.tracks);
    zvuk_id_list_free(&zvuk_collection.playlists);
    zvuk_id_list_free(&zvuk_collection.releases);
    zvuk_id_list_free(&zvuk_collection.artists);
    zvuk_collection.tracks = res->coll_tracks;
    zvuk_collection.playlists = res->coll_playlists;
    zvuk_collection.releases = res->coll_releases;
    zvuk_collection.artists = res->coll_artists;
    memset(&res->coll_tracks, 0, sizeof(res->coll_tracks));
    memset(&res->coll_playlists, 0, sizeof(res->coll_playlists));
    memset(&res->coll_releases, 0, sizeof(res->coll_releases));
    memset(&res->coll_artists, 0, sizeof(res->coll_artists));
    zvuk_collection.loaded = true;
}

static void my_playlists_replace(const zvuk_id_list_t *ids) {
    zvuk_id_list_free(&zvuk_my_playlists);
    for (int i = 0; i < ids->count; i++) zvuk_id_list_push(&zvuk_my_playlists, ids->ids[i]);
}

static bool my_playlists_contains(const char *id) {
    if (!id) return false;
    for (int i = 0; i < zvuk_my_playlists.count; i++)
        if (strcmp(zvuk_my_playlists.ids[i], id) == 0) return true;
    return false;
}

/* ---- запуск фоновых запросов ---- */

void zvuk_views_start_collection(int section) {
    static const zvuk_job_kind_t kinds[] = {
        ZVUK_JOB_COLLECTION_TRACKS, ZVUK_JOB_COLLECTION_RELEASES,
        ZVUK_JOB_COLLECTION_ARTISTS, ZVUK_JOB_COLLECTION_PLAYLISTS,
    };
    if (section < 0 || section >= (int) (sizeof(kinds) / sizeof(kinds[0]))) return;
    zvuk_job_request_t req = {0};
    req.kind = kinds[section];
    zvuk_job_start(&req);
}

void zvuk_views_start_my_playlists(void) {
    zvuk_job_request_t req = {0};
    req.kind = ZVUK_JOB_MY_PLAYLISTS;
    zvuk_job_start(&req);
}

void zvuk_views_start_editorial(void) {
    zvuk_job_request_t req = {0};
    req.kind = ZVUK_JOB_EDITORIAL;
    zvuk_job_start(&req);
}

void zvuk_views_start_power(void) {
    zvuk_job_request_t req = {0};
    req.kind = ZVUK_JOB_POWER;
    zvuk_job_start(&req);
}

void zvuk_views_start_chooser(const char *track_id, const char *track_title) {
    if (!track_id || !track_id[0]) return;
    zvuk_job_request_t req = {0};
    req.kind = ZVUK_JOB_CHOOSER;
    snprintf(req.id, sizeof(req.id), "%s", track_id);
    snprintf(req.name, sizeof(req.name), "%s", track_title ? track_title : "");
    zvuk_job_start(&req);
}

void zvuk_views_open_entity(zvuk_row_kind_t kind, const char *id, const char *title) {
    if (!id || !id[0]) return;
    zvuk_job_request_t req = {0};
    switch (kind) {
        case ZVUK_ROW_RELEASE: req.kind = ZVUK_JOB_RELEASE; break;
        case ZVUK_ROW_ARTIST: req.kind = ZVUK_JOB_ARTIST; break;
        case ZVUK_ROW_PLAYLIST: req.kind = ZVUK_JOB_PLAYLIST; break;
        case ZVUK_ROW_BOOK: req.kind = ZVUK_JOB_BOOK; break;
        case ZVUK_ROW_PODCAST: req.kind = ZVUK_JOB_PODCAST; break;
        default: return;
    }
    snprintf(req.id, sizeof(req.id), "%s", id);
    if (title) snprintf(req.name, sizeof(req.name), "%s", title);
    zvuk_job_start(&req);
}

void zvuk_views_start_load_more(zvuk_slot_t *slot) {
    if (!slot || !slot->has_load_more || !slot->playlist_id[0]) return;
    zvuk_job_request_t req = {0};
    req.kind = ZVUK_JOB_PLAYLIST_MORE;
    snprintf(req.id, sizeof(req.id), "%s", slot->playlist_id);
    req.offset = slot->tracks.count;
    zvuk_job_start(&req);
}

/* ---- поиск ---- */

static void trim_copy(char *out, size_t size, const char *in) {
    if (!out || size == 0) return;
    out[0] = '\0';
    if (!in) return;
    while (*in == ' ' || *in == '\t' || *in == '\n' || *in == '\r') in++;
    snprintf(out, size, "%s", in);
    size_t n = strlen(out);
    while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '\t' || out[n - 1] == '\n' || out[n - 1] == '\r'))
        out[--n] = '\0';
}

static void search_prompt_done(const char *text, void *user_data) {
    (void) user_data;
    char query[ZVUK_TITLE_MAX];
    trim_copy(query, sizeof(query), text);
    if (!query[0]) return;
    zvuk_job_request_t req = {0};
    req.kind = ZVUK_JOB_SEARCH;
    snprintf(req.name, sizeof(req.name), "%s", query);
    zvuk_job_start(&req);
}

void zvuk_views_open_search_prompt(void) {
    show_text_entry("Поиск в Звуке", "", false, false, search_prompt_done, NULL);
}

/* ---- меню «Избранное» ---- */

static void favorites_hide(void) {
    if (zvuk_fav_backdrop) gui_popup_backdrop_hide(zvuk_fav_backdrop);
}

static void favorites_backdrop_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) favorites_hide();
}

static void favorites_section_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    favorites_hide();
    zvuk_views_start_collection((int) (intptr_t) lv_event_get_user_data(e));
}

static void favorites_cancel_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) favorites_hide();
}

static void favorites_ensure_popup(void) {
    if (zvuk_fav_backdrop) return;
    const menu_popup_row_t rows[] = {
        { "Треки", favorites_section_cb, false, false, (void *) (intptr_t) 0 },
        { "Альбомы", favorites_section_cb, false, false, (void *) (intptr_t) 1 },
        { "Исполнители", favorites_section_cb, false, false, (void *) (intptr_t) 2 },
        { "Плейлисты", favorites_section_cb, false, false, (void *) (intptr_t) 3 },
        { "Отмена", favorites_cancel_cb, false, true, NULL },
    };
    zvuk_fav_popup = build_menu_popup(rows, (int) (sizeof(rows) / sizeof(rows[0])),
                                      favorites_backdrop_cb, &zvuk_fav_backdrop);
}

void zvuk_views_open_favorites_menu(void) {
    favorites_ensure_popup();
    if (!zvuk_fav_backdrop) return;
    gui_popup_backdrop_show(zvuk_fav_backdrop);
    if (zvuk_fav_popup) lv_obj_remove_flag(zvuk_fav_popup, LV_OBJ_FLAG_HIDDEN);
}

/* ---- клики и долгие нажатия ---- */

static void slot_handle_action(zvuk_slot_t *slot, const zvuk_row_t *row) {
    if (row->action == ZVUK_ACTION_CREATE_PLAYLIST_FOR_TRACK)
        zvuk_actions_start_create_prompt(slot->chooser_track_id);
    else
        zvuk_actions_start_create_prompt(NULL);
}

static void slot_handle_click(zvuk_slot_t *slot, const zvuk_row_t *row) {
    switch (row->kind) {
        case ZVUK_ROW_TRACK:
            zvuk_play_start(slot->tracks.items, slot->tracks.count, row->index);
            break;
        case ZVUK_ROW_PLAY_ALL:
            zvuk_play_start(slot->tracks.items, slot->tracks.count, 0);
            break;
        case ZVUK_ROW_LOAD_MORE:
            zvuk_views_start_load_more(slot);
            break;
        case ZVUK_ROW_ACTION:
            slot_handle_action(slot, row);
            break;
        case ZVUK_ROW_RELEASE:
        case ZVUK_ROW_ARTIST:
        case ZVUK_ROW_PLAYLIST:
        case ZVUK_ROW_BOOK:
        case ZVUK_ROW_PODCAST:
            if (row->index < 0 || row->index >= slot->entity_count) break;
            {
                const zvuk_entity_t *e = &slot->entities[row->index].entity;
                if (slot->chooser && row->kind == ZVUK_ROW_PLAYLIST)
                    zvuk_actions_start_add_to_playlist(e->id, e->title, slot->chooser_track_id);
                else
                    zvuk_views_open_entity(row->kind, e->id, e->title);
            }
            break;
        default:
            break;
    }
}

static void zvuk_slot_click_cb(int index) {
    zvuk_slot_t *slot = slot_for_screen(lv_screen_active());
    if (!slot || index < 0 || index >= slot->row_count) return;
    slot_handle_click(slot, &slot->rows[index]);
}

static void zvuk_slot_long_cb(int index) {
    zvuk_slot_t *slot = slot_for_screen(lv_screen_active());
    if (!slot || index < 0 || index >= slot->row_count) return;
    const zvuk_row_t *row = &slot->rows[index];
    if (row->kind == ZVUK_ROW_TRACK) {
        zvuk_actions_open_track_menu(slot, row->index);
        return;
    }
    if (slot->chooser) return;
    if (row->kind == ZVUK_ROW_RELEASE || row->kind == ZVUK_ROW_ARTIST ||
        row->kind == ZVUK_ROW_PLAYLIST || row->kind == ZVUK_ROW_BOOK ||
        row->kind == ZVUK_ROW_PODCAST)
        zvuk_actions_open_entity_menu(slot, row->kind, row->index);
}

/* ---- применение результатов каталога ---- */

static void commit_search(zvuk_job_result_t *res) {
    zvuk_slot_t *slot = views_acquire_slot();
    char title[sizeof(slot->title)];
    snprintf(title, sizeof(title), "Звук: %s", res->name);
    zvuk_slot_reset(slot, title, "Ничего не найдено");
    for (int i = 0; i < res->search.tracks.count; i++)
        zvuk_track_list_push(&slot->tracks, &res->search.tracks.items[i]);
    for (int i = 0; i < slot->tracks.count; i++) slot_add_row(slot, ZVUK_ROW_TRACK, i, 0);
    if (res->search.tracks.count > 0) {
        /* Заголовок «Треки» ставится перед уже добавленными строками треков. */
        slot_add_row(slot, ZVUK_ROW_HEADER, 0, 0);
        int last = slot->row_count - 1;
        zvuk_row_t header = slot->rows[last];
        memmove(&slot->rows[1], &slot->rows[0], sizeof(zvuk_row_t) * (size_t) (last));
        slot->rows[0] = header;
    }
    struct { const zvuk_entity_list_t *list; zvuk_row_kind_t kind; int header; } groups[] = {
        { &res->search.releases, ZVUK_ROW_RELEASE, 1 },
        { &res->search.artists, ZVUK_ROW_ARTIST, 2 },
        { &res->search.playlists, ZVUK_ROW_PLAYLIST, 3 },
        { &res->search.books, ZVUK_ROW_BOOK, 4 },
        { &res->search.podcasts, ZVUK_ROW_PODCAST, 5 },
    };
    for (int g = 0; g < (int) (sizeof(groups) / sizeof(groups[0])); g++) {
        if (groups[g].list->count <= 0) continue;
        slot_add_row(slot, ZVUK_ROW_HEADER, groups[g].header, 0);
        slot_push_entity_list(slot, groups[g].list, groups[g].kind);
    }
    views_open_slot(slot);
}

static void commit_collection(zvuk_job_result_t *res) {
    if (res->has_collection) collection_cache_apply(res);
    zvuk_slot_t *slot = views_acquire_slot();
    const char *title = "Избранное: треки";
    zvuk_row_kind_t kind = ZVUK_ROW_TRACK;
    switch (res->kind) {
        case ZVUK_JOB_COLLECTION_RELEASES:
            title = "Избранное: альбомы"; kind = ZVUK_ROW_RELEASE; break;
        case ZVUK_JOB_COLLECTION_ARTISTS:
            title = "Избранное: исполнители"; kind = ZVUK_ROW_ARTIST; break;
        case ZVUK_JOB_COLLECTION_PLAYLISTS:
            title = "Избранное: плейлисты"; kind = ZVUK_ROW_PLAYLIST; break;
        default:
            break;
    }
    zvuk_slot_reset(slot, title, "В избранном пока пусто");
    slot->is_collection = true;
    slot->collection_kind = kind;
    if (kind == ZVUK_ROW_TRACK) slot_fill_tracks(slot, &res->tracks, true, false);
    else slot_push_entity_list(slot, &res->entities, kind);
    views_open_slot(slot);
}

static void commit_my_playlists(zvuk_job_result_t *res, bool chooser) {
    if (res->has_collection) collection_cache_apply(res);
    my_playlists_replace(&zvuk_collection.playlists);
    zvuk_slot_t *slot = views_acquire_slot();
    zvuk_slot_reset(slot, chooser ? "Добавить в плейлист" : "Мои плейлисты", "Сначала создайте плейлист");
    slot->chooser = chooser;
    slot->editable_playlists = !chooser;
    if (chooser) {
        snprintf(slot->chooser_track_id, sizeof(slot->chooser_track_id), "%s", res->id);
        slot_add_row(slot, ZVUK_ROW_ACTION, 0, ZVUK_ACTION_CREATE_PLAYLIST_FOR_TRACK);
    } else {
        slot_add_row(slot, ZVUK_ROW_ACTION, 0, ZVUK_ACTION_CREATE_PLAYLIST);
    }
    slot_push_entity_list(slot, &res->entities, ZVUK_ROW_PLAYLIST);
    views_open_slot(slot);
}

static void commit_entity_slot(zvuk_job_result_t *res) {
    zvuk_slot_t *slot = views_acquire_slot();
    switch (res->kind) {
        case ZVUK_JOB_EDITORIAL:
            zvuk_slot_reset(slot, "Подборки Звука", "Подборки не найдены");
            slot_push_entity_list(slot, &res->entities, ZVUK_ROW_PLAYLIST);
            break;
        case ZVUK_JOB_POWER:
            zvuk_slot_reset(slot, "Сила Звука", "Подборки не найдены");
            slot_push_entity_list(slot, &res->entities, ZVUK_ROW_PLAYLIST);
            break;
        case ZVUK_JOB_ARTIST:
            zvuk_slot_reset(slot, res->title[0] ? res->title : "Исполнитель", "Нет альбомов");
            slot_push_entity_list(slot, &res->entities, ZVUK_ROW_RELEASE);
            break;
        default:
            break;
    }
    views_open_slot(slot);
}

static void release_title(char *out, size_t size, const zvuk_job_result_t *res) {
    const char *name = res->title[0] ? res->title : "Без названия";
    if (strcmp(res->entity_kind, "single") == 0) snprintf(out, size, "Сингл: %s", name);
    else if (res->date[0]) snprintf(out, size, "Альбом: %s (%.4s)", name, res->date);
    else snprintf(out, size, "Альбом: %s", name);
}

static void commit_release(zvuk_job_result_t *res) {
    zvuk_slot_t *slot = views_acquire_slot();
    char title[sizeof(slot->title)];
    release_title(title, sizeof(title), res);
    zvuk_slot_reset(slot, title, "В альбоме нет треков");
    slot_fill_tracks(slot, &res->tracks, true, false);
    views_open_slot(slot);
}

static void commit_playlist(zvuk_job_result_t *res) {
    zvuk_slot_t *slot = views_acquire_slot();
    zvuk_slot_reset(slot, res->title[0] ? res->title : "Плейлист", "Плейлист пуст");
    snprintf(slot->playlist_id, sizeof(slot->playlist_id), "%s", res->id);
    slot->editable_playlists = my_playlists_contains(res->id);
    bool more = res->tracks.count >= ZVUK_PLAYLIST_PAGE;
    slot_fill_tracks(slot, &res->tracks, true, more);
    views_open_slot(slot);
}

static void commit_spoken(zvuk_job_result_t *res) {
    zvuk_slot_t *slot = views_acquire_slot();
    char title[sizeof(slot->title)];
    bool book = res->kind == ZVUK_JOB_BOOK;
    const char *name = res->work.title[0] ? res->work.title : "Без названия";
    snprintf(title, sizeof(title), "%s: %s", book ? "Аудиокнига" : "Подкаст", name);
    zvuk_slot_reset(slot, title, book ? "В книге нет глав" : "У подкаста нет выпусков");
    slot_fill_tracks(slot, &res->work.tracks, true, false);
    views_open_slot(slot);
}

static void commit_playlist_more(zvuk_job_result_t *res) {
    for (int i = 0; i < ZVUK_SLOT_COUNT; i++) {
        zvuk_slot_t *slot = &zvuk_slots[i];
        if (!slot->playlist_id[0] || strcmp(slot->playlist_id, res->id) != 0) continue;
        int old_count = slot->tracks.count;
        for (int j = 0; j < res->tracks.count; j++) {
            if (!zvuk_track_list_push(&slot->tracks, &res->tracks.items[j])) break;
        }
        if (slot->has_load_more && slot->row_count > 0 &&
            slot->rows[slot->row_count - 1].kind == ZVUK_ROW_LOAD_MORE)
            slot->row_count--;
        slot->has_load_more = res->tracks.count >= ZVUK_PLAYLIST_PAGE;
        for (int j = old_count; j < slot->tracks.count; j++)
            slot_add_row(slot, ZVUK_ROW_TRACK, j, 0);
        if (slot->has_load_more) slot_add_row(slot, ZVUK_ROW_LOAD_MORE, 0, 0);
        int32_t scroll_y = lv_obj_get_scroll_y(slot->list);
        zvuk_slot_rebuild(slot);
        lv_obj_update_layout(slot->list);
        lv_obj_scroll_to_y(slot->list, scroll_y, LV_ANIM_OFF);
        return;
    }
}

bool zvuk_views_commit(zvuk_job_result_t *res) {
    if (!res) return false;
    switch (res->kind) {
        case ZVUK_JOB_SEARCH: commit_search(res); return true;
        case ZVUK_JOB_COLLECTION_TRACKS:
        case ZVUK_JOB_COLLECTION_RELEASES:
        case ZVUK_JOB_COLLECTION_ARTISTS:
        case ZVUK_JOB_COLLECTION_PLAYLISTS: commit_collection(res); return true;
        case ZVUK_JOB_MY_PLAYLISTS: commit_my_playlists(res, false); return true;
        case ZVUK_JOB_CHOOSER: commit_my_playlists(res, true); return true;
        case ZVUK_JOB_EDITORIAL:
        case ZVUK_JOB_POWER:
        case ZVUK_JOB_ARTIST: commit_entity_slot(res); return true;
        case ZVUK_JOB_RELEASE: commit_release(res); return true;
        case ZVUK_JOB_PLAYLIST: commit_playlist(res); return true;
        case ZVUK_JOB_PLAYLIST_MORE: commit_playlist_more(res); return true;
        case ZVUK_JOB_BOOK:
        case ZVUK_JOB_PODCAST: commit_spoken(res); return true;
        default: return false;
    }
}

/* ---- изменения открытых слотов после действий ---- */

void zvuk_views_rename_playlist(const char *id, const char *title) {
    if (!id || !title) return;
    for (int i = 0; i < ZVUK_SLOT_COUNT; i++) {
        zvuk_slot_t *slot = &zvuk_slots[i];
        bool changed = false;
        if (slot->playlist_id[0] && strcmp(slot->playlist_id, id) == 0) {
            snprintf(slot->title, sizeof(slot->title), "%s", title);
            if (slot->title_label) {
                lv_label_set_text(slot->title_label, slot->title);
                screen_title_fit(slot->title_label);
            }
        }
        for (int e = 0; e < slot->entity_count; e++) {
            zvuk_slot_entity_t *se = &slot->entities[e];
            if (se->kind != ZVUK_ROW_PLAYLIST || strcmp(se->entity.id, id) != 0) continue;
            snprintf(se->entity.title, sizeof(se->entity.title), "%s", title);
            changed = true;
        }
        if (changed) zvuk_slot_rebuild(slot);
    }
}

static void slot_remove_entity_index(zvuk_slot_t *slot, int ei, zvuk_row_kind_t kind) {
    for (int e = ei; e + 1 < slot->entity_count; e++) slot->entities[e] = slot->entities[e + 1];
    slot->entity_count--;
    int w = 0;
    for (int r = 0; r < slot->row_count; r++) {
        zvuk_row_t row = slot->rows[r];
        if (row.kind == kind && row.index == ei) continue;
        if (row.kind == kind && row.index > ei) row.index--;
        slot->rows[w++] = row;
    }
    slot->row_count = w;
}

static bool slot_remove_entity_id(zvuk_slot_t *slot, zvuk_row_kind_t kind, const char *id) {
    for (int e = 0; e < slot->entity_count; e++) {
        zvuk_slot_entity_t *se = &slot->entities[e];
        if (se->kind != kind || strcmp(se->entity.id, id) != 0) continue;
        slot_remove_entity_index(slot, e, kind);
        return true;
    }
    return false;
}

static bool slot_remove_track_id(zvuk_slot_t *slot, const char *id) {
    int found = -1;
    for (int t = 0; t < slot->tracks.count; t++) {
        if (strcmp(slot->tracks.items[t].id, id) == 0) {
            found = t;
            break;
        }
    }
    if (found < 0) return false;
    for (int t = found; t + 1 < slot->tracks.count; t++)
        slot->tracks.items[t] = slot->tracks.items[t + 1];
    slot->tracks.count--;
    slot->has_play_all = slot->tracks.count > 0;
    int w = 0;
    for (int r = 0; r < slot->row_count; r++) {
        zvuk_row_t row = slot->rows[r];
        if (row.kind == ZVUK_ROW_PLAY_ALL && !slot->has_play_all) continue;
        if (row.kind == ZVUK_ROW_TRACK) {
            if (row.index == found) continue;
            if (row.index > found) row.index--;
        }
        slot->rows[w++] = row;
    }
    slot->row_count = w;
    return true;
}

void zvuk_views_on_like_changed(zvuk_row_kind_t kind, const char *id, bool add) {
    if (add || !id || !id[0]) return;
    for (int i = 0; i < ZVUK_SLOT_COUNT; i++) {
        zvuk_slot_t *slot = &zvuk_slots[i];
        if (!slot->is_collection || slot->collection_kind != kind) continue;
        bool changed = kind == ZVUK_ROW_TRACK ? slot_remove_track_id(slot, id)
                                              : slot_remove_entity_id(slot, kind, id);
        if (changed) zvuk_slot_rebuild(slot);
    }
}

void zvuk_views_remove_playlist(const char *id) {
    if (!id || !id[0]) return;
    zvuk_collection_set(ZVUK_ROW_PLAYLIST, id, false);
    for (int i = 0; i < ZVUK_SLOT_COUNT; i++) {
        zvuk_slot_t *slot = &zvuk_slots[i];
        bool changed = slot_remove_entity_id(slot, ZVUK_ROW_PLAYLIST, id);
        if (slot->playlist_id[0] && strcmp(slot->playlist_id, id) == 0) {
            zvuk_slot_reset(slot, "Плейлист удалён", "Плейлист пуст");
            changed = false;
        }
        if (changed) zvuk_slot_rebuild(slot);
    }
    for (int i = 0; i < zvuk_my_playlists.count; i++) {
        if (strcmp(zvuk_my_playlists.ids[i], id) != 0) continue;
        for (int j = i; j + 1 < zvuk_my_playlists.count; j++)
            memcpy(zvuk_my_playlists.ids[j], zvuk_my_playlists.ids[j + 1], sizeof(zvuk_my_playlists.ids[j]));
        zvuk_my_playlists.count--;
        break;
    }
}

void zvuk_views_add_playlist(const char *id, const char *title) {
    if (!id || !id[0]) return;
    zvuk_collection_set(ZVUK_ROW_PLAYLIST, id, true);
    if (!my_playlists_contains(id)) zvuk_id_list_push(&zvuk_my_playlists, id);
    for (int i = 0; i < ZVUK_SLOT_COUNT; i++) {
        zvuk_slot_t *slot = &zvuk_slots[i];
        if (!slot->editable_playlists && !slot->chooser) continue;
        bool exists = false;
        for (int e = 0; e < slot->entity_count; e++)
            if (slot->entities[e].kind == ZVUK_ROW_PLAYLIST && strcmp(slot->entities[e].entity.id, id) == 0)
                exists = true;
        if (exists) continue;
        zvuk_entity_t entity;
        memset(&entity, 0, sizeof(entity));
        snprintf(entity.id, sizeof(entity.id), "%s", id);
        snprintf(entity.title, sizeof(entity.title), "%s", title ? title : "Плейлист");
        snprintf(entity.kind, sizeof(entity.kind), "playlist");
        zvuk_slot_push_entity(slot, &entity, ZVUK_ROW_PLAYLIST);
        zvuk_slot_rebuild(slot);
    }
}

/* ---- метка играющего трека ---- */

static int slot_now_playing_row(const zvuk_slot_t *slot, const char *playing_path) {
    if (!playing_path || strncmp(playing_path, "remote://" ZVUK_PROVIDER "/", strlen("remote://" ZVUK_PROVIDER "/")) != 0)
        return -1;
    const char *playing_key = playing_path + strlen("remote://" ZVUK_PROVIDER "/");
    int track_index = -1;
    for (int t = 0; t < slot->tracks.count; t++) {
        char key[128];
        if (!zvuk_track_key_make(&slot->tracks.items[t], key, sizeof(key))) continue;
        if (strcmp(key, playing_key) == 0) {
            track_index = t;
            break;
        }
    }
    if (track_index < 0) return -1;
    for (int r = 0; r < slot->row_count; r++)
        if (slot->rows[r].kind == ZVUK_ROW_TRACK && slot->rows[r].index == track_index) return r;
    return -1;
}

void zvuk_views_refresh_now_playing(void) {
    int current = player_queue_model_current();
    const char *playing = current >= 0 ? player_queue_model_path_at(current) : NULL;
    for (int i = 0; i < ZVUK_SLOT_COUNT; i++) {
        zvuk_slot_t *slot = &zvuk_slots[i];
        if (!slot->list || !compact_list_is_live(slot->list)) continue;
        compact_list_set_now_playing(slot->list, slot_now_playing_row(slot, playing));
    }
}

/* ---- жизненный цикл ---- */

void zvuk_views_init(void) {
    memset(zvuk_slots, 0, sizeof(zvuk_slots));
    memset(&zvuk_my_playlists, 0, sizeof(zvuk_my_playlists));
    zvuk_fav_popup = NULL;
    zvuk_fav_backdrop = NULL;
    for (int i = 0; i < ZVUK_SLOT_COUNT; i++) {
        zvuk_slot_t *slot = &zvuk_slots[i];
        slot->screen = build_compact_list_screen("Звук", generic_back_cb, NULL, 0, zvuk_slot_click_cb,
                                                 zvuk_slot_long_cb, &slot->list, &slot->title_label,
                                                 LIST_ROW_WIDTH_WIDE, true, gui_theme_accent_style());
        if (slot->screen) finalize_screen_navigation(slot->screen);
    }
}

void zvuk_views_teardown(void) {
    for (int i = 0; i < ZVUK_SLOT_COUNT; i++) {
        zvuk_slot_clear(&zvuk_slots[i]);
        ui_delete(&zvuk_slots[i].screen);
        zvuk_slots[i].list = NULL;
        zvuk_slots[i].title_label = NULL;
    }
    if (zvuk_fav_backdrop) {
        lv_obj_delete(zvuk_fav_backdrop);
        zvuk_fav_backdrop = NULL;
        zvuk_fav_popup = NULL;
    }
    zvuk_id_list_free(&zvuk_my_playlists);
}
