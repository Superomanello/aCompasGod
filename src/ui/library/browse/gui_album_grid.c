/* Сетка альбомов 3×N для экрана «Альбомы»: собственный вертикальный скролл, пул плиток,
 * фоновая загрузка страниц через albums_fetch_page() и обложки из общего кэша миниатюр. */
#include "gui_album_grid.h"
#include "gui_library_internal.h"
#include "../../../core/persistence/settings.h"
#include "../../../core/process/worker_thread.h"
#include "../../../core/system/logging/db_log.h"
#include "../../../core/system/runtime/board_config.h"
#include "../../../core/ui/display/ui_wake.h"
#include "../../appearance/gui_theme.h"
#include "../../assets/assets.h"
#include "../../assets/gui_image_dsc.h"
#include "../../shell/gui_navigation.h"
#include "../../text/i18n/i18n.h"
#include "../../widgets/builders/screen_builders.h"
#include "../../widgets/builders/screen_builders_internal.h"
#include "../../widgets/controls/star_rating.h"
#include "../../widgets/lists/scroll_blit.h"
#include "../library_thumbnails.h"
#include "../../../library/metadata/db/song_rating.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define GRID_COLS 3
#define GRID_POOL_ROWS 6
#define GRID_POOL_SIZE (GRID_COLS * GRID_POOL_ROWS)
#define GRID_PAGE_SIZE 128
#define GRID_FETCH_POLL_MS 50
#define GRID_FETCH_TIMEOUT_MS 5000L
#define GRID_PRESS_AFTER_SCROLL_MS 150
#define GRID_PRESS_NOTICE_MS 24
#define GRID_COVER_REQUEST_MS 400
#define GRID_EXTRA_RATING_ROWS 6
#define GRID_MAGIC 0xA1B2C3D4u
#define GRID_TILE_BYTES ((size_t) ALBUM_THUMBNAIL_PX * ALBUM_THUMBNAIL_PX * 2)

typedef struct grid_data_s grid_data_t;

typedef struct {
    grid_data_t * d;
    int slot;
} grid_tile_ctx_t;

typedef struct grid_fetch_job_s {
    pthread_t thread;
    int offset;
    int count;
    compact_list_page_row_t rows[GRID_PAGE_SIZE];
    atomic_int result_count;
    atomic_int refs;
} grid_fetch_job_t;

struct grid_data_s {
    uint32_t magic;
    lv_obj_t * self;
    lv_obj_t * proxy_list;
    gui_album_grid_index_cb_t on_click;
    gui_album_grid_index_cb_t on_long_press;
    gui_album_grid_press_cb_t on_press;
    grid_data_t * next_live;

    int32_t side, gap, cell_w, cover_px, label_gap, label_h, row_gap, row_stride;
    int32_t header_h, star_px;
    const lv_font_t * font;
    const lv_font_t * header_font;

    /* Раскладка по секциям оценок: заголовок секции на всю ширину, плитки с новой строки. */
    bool rating_layout;
    int section_counts[SONG_RATING_SECTION_COUNT];
    int section_first_cell[SONG_RATING_SECTION_COUNT];
    int32_t section_y[SONG_RATING_SECTION_COUNT];
    int32_t content_height;
    lv_obj_t * section_box[SONG_RATING_SECTION_COUNT];
    lv_obj_t * section_star[SONG_RATING_SECTION_COUNT];
    lv_obj_t * section_label;
    /* Полоса прокрутки: прозрачная область захвата справа поверх сетки, бегунок и цифры секций оценок. */
    lv_obj_t * rail;
    lv_obj_t * track;
    lv_obj_t * thumb;
    lv_obj_t * marker[SONG_RATING_SECTION_COUNT];
    int32_t bar_w, rail_w, rail_hit_w, marker_w, marker_h;
    int32_t sb_thumb_h, sb_grab_dy;
    bool sb_dragging;

    lv_obj_t * tiles[GRID_POOL_SIZE];
    lv_obj_t * tile_img[GRID_POOL_SIZE];
    lv_obj_t * tile_label[GRID_POOL_SIZE];
    grid_tile_ctx_t tile_ctx[GRID_POOL_SIZE];
    int tile_cell[GRID_POOL_SIZE];
    uint64_t tile_key[GRID_POOL_SIZE];
    int64_t tile_song[GRID_POOL_SIZE];
    int64_t tile_identity[GRID_POOL_SIZE];
    uint32_t tile_label_hash[GRID_POOL_SIZE];
    uint16_t * tile_pixels[GRID_POOL_SIZE];
    lv_image_dsc_t tile_dsc[GRID_POOL_SIZE];
    uint8_t tile_state[GRID_POOL_SIZE]; /* 0 ждём, 1 обложка показана, 2 обложки нет */
    uint8_t tile_shown[GRID_POOL_SIZE]; /* 0 ничего, 1 заглушка, 2 пиксели */

    lv_obj_t * spacer;
    lv_obj_t * message;

    int total;
    int window_start;
    int cache_start;
    int cache_count;
    int cache_requested_count;
    compact_list_page_row_t * cache_rows;
    grid_fetch_job_t * pending_job;
    struct timespec pending_job_started_at;
    lv_timer_t * poll_timer;

    bool visible;
    bool want_top;
    bool covers_due;
    int waiting_covers;
    uint32_t thumb_commits;
    uint32_t request_tick;

    uint32_t bind_gen;
    int press_slot;
    int press_cell;
    int press_logical;
    uint32_t press_bind_gen;
    int64_t press_identity;
    uint32_t press_label_hash;
    bool press_notified;
    lv_timer_t * press_timer;
    uint32_t last_scroll_tick;
    bool scrolled;
};

static grid_data_t * grid_live_head;

static void grid_press_cancel(grid_data_t * d);
static void grid_cell_position(const grid_data_t * d, int cell, int32_t * out_x, int32_t * out_y);
static void grid_update_window(lv_obj_t * grid, grid_data_t * d);

static void grid_register(grid_data_t * d) {
    d->next_live = grid_live_head;
    grid_live_head = d;
}

static void grid_unregister(grid_data_t * d) {
    grid_data_t ** link = &grid_live_head;
    while (*link) {
        if (*link == d) {
            *link = d->next_live;
            d->next_live = NULL;
            return;
        }
        link = &(*link)->next_live;
    }
}

/* Живые данные по указателю объекта: сравниваем адреса, не разыменовывая объект. */
static grid_data_t * grid_live_data(lv_obj_t * grid) {
    if (!grid) return NULL;
    for (grid_data_t * d = grid_live_head; d; d = d->next_live)
        if (d->self == grid && d->magic == GRID_MAGIC) return d;
    return NULL;
}

static int grid_total_cells(void) {
    if (albums_rating_mode() && albums_rating_active()) {
        int rated = albums_rating_album_total();
        if (rated >= 0) return rated;
    }
    int artists = 0, album_artists = 0, albums = 0;
    metadata_db_get_group_counts(&artists, &album_artists, &albums);
    return albums > 0 ? albums : 0;
}

/* Логический номер строки в albums_fetch_page(): в режиме оценок пропускаем заголовки секций. */
static int grid_cell_logical(int cell) {
    if (cell < 0) return -1;
    if (albums_rating_mode() && albums_rating_active()) return albums_rating_album_logical_row(cell);
    return cell;
}

static int grid_fetch_cells(void * ctx, int offset, int count, compact_list_page_row_t out_rows[]) {
    (void) ctx;
    if (offset < 0 || count <= 0) return 0;
    if (count > GRID_PAGE_SIZE) count = GRID_PAGE_SIZE;
    if (!(albums_rating_mode() && albums_rating_active())) {
        int got = albums_fetch_page(NULL, offset, count, out_rows);
        if (got <= 0) return 0;
        return got > count ? count : got;
    }
    int logical = albums_rating_album_logical_row(offset);
    if (logical < 0) return 0;
    int want = count + GRID_EXTRA_RATING_ROWS;
    compact_list_page_row_t * tmp = malloc(sizeof(*tmp) * (size_t) want);
    if (!tmp) return 0;
    memset(tmp, 0, sizeof(*tmp) * (size_t) want);
    int got = albums_fetch_page(NULL, logical, want, tmp);
    if (got < 0) got = 0;
    int n = 0;
    for (int i = 0; i < got && n < count; i++) {
        if (tmp[i].is_section_header) continue;
        out_rows[n++] = tmp[i];
    }
    free(tmp);
    return n;
}

/* ---- Фоновая загрузка страниц (по образцу compact_list) ---- */

static void grid_job_release(grid_fetch_job_t * job) {
    if (atomic_fetch_sub(&job->refs, 1) == 1) free(job);
}

static void * grid_fetch_worker(void * arg) {
    grid_fetch_job_t * job = (grid_fetch_job_t *) arg;
    worker_lower_priority(WORKER_NICE_BACKGROUND);
    memset(job->rows, 0, sizeof(job->rows));
    int count = grid_fetch_cells(NULL, job->offset, job->count, job->rows);
    job->result_count = count;
    grid_job_release(job);
    ui_wake_notify();
    return NULL;
}

static void grid_abandon_job(grid_fetch_job_t * job) {
    if (job->result_count >= 0) pthread_join(job->thread, NULL);
    else pthread_detach(job->thread);
    grid_job_release(job);
}

static void grid_cancel_pending_job(grid_data_t * d) {
    if (!d->pending_job) return;
    grid_abandon_job(d->pending_job);
    d->pending_job = NULL;
    if (d->poll_timer) lv_timer_pause(d->poll_timer);
}

static int grid_page_range(const grid_data_t * d, int first_cell, int * out_start) {
    int fetch_start = first_cell - (GRID_PAGE_SIZE - GRID_POOL_SIZE) / 2;
    if (fetch_start < 0) fetch_start = 0;
    int max_start = d->total - GRID_PAGE_SIZE;
    if (max_start < 0) max_start = 0;
    if (fetch_start > max_start) fetch_start = max_start;
    int want = GRID_PAGE_SIZE;
    if (fetch_start + want > d->total) want = d->total - fetch_start;
    if (want < 0) want = 0;
    *out_start = fetch_start;
    return want;
}

static void grid_ensure_cache(grid_data_t * d, int first_cell) {
    int window_end = first_cell + GRID_POOL_SIZE;
    if (window_end > d->total) window_end = d->total;
    bool covered = d->cache_start >= 0 && first_cell >= d->cache_start &&
                   window_end <= d->cache_start + d->cache_requested_count;
    if (covered || d->pending_job || d->total <= 0) return;
    int fetch_start = 0;
    int want = grid_page_range(d, first_cell, &fetch_start);
    if (want <= 0) {
        d->cache_count = 0;
        d->cache_requested_count = 0;
        d->cache_start = fetch_start;
        return;
    }
    if (!d->cache_rows) {
        d->cache_rows = malloc(GRID_PAGE_SIZE * sizeof(*d->cache_rows));
        if (!d->cache_rows) return;
    }
    grid_fetch_job_t * job = malloc(sizeof(*job));
    if (!job) return;
    job->offset = fetch_start;
    job->count = want;
    atomic_init(&job->result_count, -1);
    atomic_init(&job->refs, 2);
    if (pthread_create(&job->thread, NULL, grid_fetch_worker, job) != 0) {
        DBG_LOG("album_grid: pthread_create failed offset=%d want=%d\n", fetch_start, want);
        free(job);
        return;
    }
    d->pending_job = job;
    clock_gettime(CLOCK_MONOTONIC, &d->pending_job_started_at);
    if (d->poll_timer) lv_timer_resume(d->poll_timer);
}

/* ---- Обложки ---- */

static uint32_t grid_hash_label(const char * text) {
    uint32_t h = 2166136261u;
    for (const unsigned char * c = (const unsigned char *) (text ? text : ""); *c; c++)
        h = (h ^ *c) * 16777619u;
    return h;
}

static void grid_show_tile(grid_data_t * d, int slot) {
    if (!d->tile_img[slot]) return;
    uint8_t want = d->tile_state[slot] == 1 && d->tile_pixels[slot] ? 2 : 1;
    if (d->tile_shown[slot] == want) return;
    d->tile_shown[slot] = want;
    if (want == 2) lv_image_set_src(d->tile_img[slot], &d->tile_dsc[slot]);
    else lv_image_set_src(d->tile_img[slot], asset_path("touch_list/list_default_album.png"));
}

static void grid_fill_covers(grid_data_t * d) {
    d->waiting_covers = 0;
    for (int slot = 0; slot < GRID_POOL_SIZE; slot++) {
        if (d->tile_cell[slot] < 0 || d->tile_state[slot] != 0) continue;
        uint64_t key = d->tile_key[slot];
        int64_t song = d->tile_song[slot];
        if (!key || song <= 0) {
            d->tile_state[slot] = 2;
            grid_show_tile(d, slot);
            continue;
        }
        if (!d->tile_pixels[slot]) d->tile_pixels[slot] = malloc(GRID_TILE_BYTES);
        if (!d->tile_pixels[slot]) {
            d->waiting_covers++;
            continue;
        }
        bool no_art = false;
        if (library_thumbnails_copy_album(key, d->tile_pixels[slot], &no_art)) {
            gui_image_dsc_init_rgb565(&d->tile_dsc[slot], d->tile_pixels[slot], ALBUM_THUMBNAIL_PX);
            d->tile_state[slot] = 1;
            d->tile_shown[slot] = 0;
            grid_show_tile(d, slot);
            lv_obj_invalidate(d->tile_img[slot]);
        } else if (no_art) {
            d->tile_state[slot] = 2;
            grid_show_tile(d, slot);
        } else {
            d->waiting_covers++;
        }
    }
}

static void grid_tick_covers(grid_data_t * d, bool allow_request) {
    uint32_t commits = library_thumbnails_commit_count();
    if (commits != d->thumb_commits) {
        d->thumb_commits = commits;
        d->covers_due = true;
    }
    if (d->covers_due) {
        d->covers_due = false;
        grid_fill_covers(d);
    }
    if (!allow_request || d->waiting_covers <= 0 || !d->proxy_list) return;
    if (lv_tick_elaps(d->request_tick) < GRID_COVER_REQUEST_MS) return;
    d->request_tick = lv_tick_get();
    for (int slot = 0; slot < GRID_POOL_SIZE; slot++) {
        if (d->tile_cell[slot] < 0 || d->tile_state[slot] != 0) continue;
        if (!d->tile_key[slot] || d->tile_song[slot] <= 0) continue;
        library_thumbnails_request_album(d->proxy_list, d->tile_song[slot], d->tile_key[slot]);
    }
}

/* ---- Пул плиток и окно видимых ячеек ---- */

static void grid_hide_tile(grid_data_t * d, int slot) {
    if (d->tile_cell[slot] < 0) return;
    lv_obj_add_flag(d->tiles[slot], LV_OBJ_FLAG_HIDDEN);
    d->tile_cell[slot] = -1;
}

static void grid_bind_tile(grid_data_t * d, int slot, int cell, const compact_list_page_row_t * row) {
    lv_obj_t * tile = d->tiles[slot];
    int32_t x = d->side, y = 0;
    grid_cell_position(d, cell, &x, &y);
    lv_obj_set_pos(tile, x, y);
    lv_label_set_text(d->tile_label[slot], row->label);
    d->tile_cell[slot] = cell;
    d->tile_identity[slot] = row->identity;
    d->tile_label_hash[slot] = grid_hash_label(row->label);
    uint64_t key = row->artwork_key;
    int64_t song = row->identity;
    if (d->tile_key[slot] != key || d->tile_song[slot] != song) {
        d->tile_key[slot] = key;
        d->tile_song[slot] = song;
        d->tile_state[slot] = key && song > 0 ? 0 : 2;
        d->tile_shown[slot] = 0;
    }
    d->covers_due = true;
    lv_obj_remove_flag(tile, LV_OBJ_FLAG_HIDDEN);
    grid_show_tile(d, slot);
}

static void grid_reset_tiles(grid_data_t * d) {
    for (int slot = 0; slot < GRID_POOL_SIZE; slot++) {
        lv_obj_add_flag(d->tiles[slot], LV_OBJ_FLAG_HIDDEN);
        d->tile_cell[slot] = -1;
    }
    d->window_start = -1;
}

static void grid_update_message(lv_obj_t * grid, grid_data_t * d) {
    bool any_visible = false;
    for (int slot = 0; slot < GRID_POOL_SIZE; slot++)
        if (d->tile_cell[slot] >= 0 && !lv_obj_has_flag(d->tiles[slot], LV_OBJ_FLAG_HIDDEN)) any_visible = true;
    if (any_visible) {
        lv_obj_add_flag(d->message, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    const char * heading = d->total == 0 ? TR("No items")
                          : d->pending_job ? TR("Loading...") : TR("Unable to load items");
    const char * detail = d->total == 0 ? TR("There are no entries in this view.")
                         : d->pending_job ? TR("Your library is being loaded.")
                         : TR("Leave this view and try again.");
    lv_label_set_text(lv_obj_get_child(d->message, 0), heading);
    if (lv_obj_get_child_count(d->message) > 1) lv_label_set_text(lv_obj_get_child(d->message, 1), detail);
    lv_obj_set_y(d->message, lv_obj_get_scroll_y(grid));
    lv_obj_remove_flag(d->message, LV_OBJ_FLAG_HIDDEN);
}

/* Цвет свойства стиля темы; `fallback` — если свойство не задано. */
static lv_color_t grid_style_color(const lv_style_t * style, lv_style_prop_t prop, uint32_t fallback) {
    lv_style_value_t value;
    if (lv_style_get_prop(style, prop, &value) == LV_STYLE_RES_FOUND) return value.color;
    return lv_color_hex(fallback);
}

/* Координаты плитки `cell` в содержимом сетки: в режиме оценок каждая секция начинается
 * с заголовка на всю ширину, поэтому первая строка секции сдвигается вниз. */
static void grid_cell_position(const grid_data_t * d, int cell, int32_t * out_x, int32_t * out_y) {
    if (d->rating_layout) {
        for (int s = SONG_RATING_MAX_STARS; s >= 0; s--) {
            int n = d->section_counts[s];
            if (!n) continue;
            int first = d->section_first_cell[s];
            if (cell < first || cell >= first + n) continue;
            int k = cell - first;
            *out_x = d->side + (k % GRID_COLS) * (d->cell_w + d->gap);
            *out_y = d->section_y[s] + d->header_h + (k / GRID_COLS) * d->row_stride;
            return;
        }
        *out_x = d->side;
        *out_y = 0;
        return;
    }
    *out_x = d->side + (cell % GRID_COLS) * (d->cell_w + d->gap);
    *out_y = (cell / GRID_COLS) * d->row_stride;
}

/* Снимок секций оценок и расчёт высоты содержимого сетки. */
static void grid_rebuild_layout(grid_data_t * d) {
    d->rating_layout = false;
    d->content_height = 0;
    for (int s = 0; s < SONG_RATING_SECTION_COUNT; s++) {
        d->section_counts[s] = 0;
        d->section_first_cell[s] = 0;
        d->section_y[s] = 0;
    }
    if (albums_rating_mode() && albums_rating_active() &&
        albums_rating_section_counts(d->section_counts)) {
        int32_t y = 0;
        int pos = 0;
        bool any = false;
        for (int s = SONG_RATING_MAX_STARS; s >= 0; s--) {
            int n = d->section_counts[s] < 0 ? 0 : d->section_counts[s];
            d->section_counts[s] = n;
            if (!n) continue;
            any = true;
            d->section_first_cell[s] = pos;
            d->section_y[s] = y;
            y += d->header_h;
            y += ((n + GRID_COLS - 1) / GRID_COLS) * d->row_stride;
            pos += n;
        }
        if (any) {
            d->rating_layout = true;
            d->total = pos;
            d->content_height = y;
            return;
        }
    }
    d->total = grid_total_cells();
    int rows = (d->total + GRID_COLS - 1) / GRID_COLS;
    d->content_height = rows * d->row_stride;
}

/* Показывает/прячет заголовки секций оценок и расставляет их по раскладке. */
static void grid_update_headers(grid_data_t * d) {
    int32_t w = GRID_COLS * d->cell_w + (GRID_COLS - 1) * d->gap;
    for (int s = 0; s < SONG_RATING_SECTION_COUNT; s++) {
        lv_obj_t * box = d->section_box[s];
        if (!box) continue;
        if (!d->rating_layout || d->section_counts[s] <= 0) {
            lv_obj_add_flag(box, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_set_size(box, w, d->header_h);
        lv_obj_set_pos(box, d->side, d->section_y[s]);
        if (s == 0) {
            if (d->section_label) lv_label_set_text(d->section_label, TR("Unrated"));
        } else if (d->section_star[s]) {
            star_rating_set_lit_color(d->section_star[s], lv_color_hex(gui_theme_accent_rgb()));
            star_rating_set(d->section_star[s], s);
        }
        lv_obj_remove_flag(box, LV_OBJ_FLAG_HIDDEN);
    }
}

/* Высота бегунка полосы прокрутки для окна высотой `vh` и хода прокрутки `range`. */
static int32_t grid_thumb_height(const grid_data_t * d, int32_t vh, int32_t range) {
    (void) d;
    int32_t content = vh + range;
    int32_t thumb = content > 0 ? (int32_t) (((int64_t) vh * vh) / content) : vh;
    int32_t min_thumb = BOARD_SCALE_PX(28);
    if (thumb < min_thumb) thumb = min_thumb;
    if (thumb > vh) thumb = vh;
    return thumb;
}

/* Раскладывает цифры секций оценок на полосе прокрутки без наложения друг на друга. */
static void grid_place_markers(grid_data_t * d, int32_t vh, int32_t range, int32_t thumb_h) {
    for (int s = 0; s < SONG_RATING_SECTION_COUNT; s++)
        if (d->marker[s]) lv_obj_add_flag(d->marker[s], LV_OBJ_FLAG_HIDDEN);
    if (range <= 0 || !d->rating_layout) return;
    int order[SONG_RATING_SECTION_COUNT];
    int n = 0;
    for (int s = SONG_RATING_MAX_STARS; s >= 0; s--)
        if (d->section_counts[s] > 0 && d->marker[s]) order[n++] = s;
    if (!n) return;
    int32_t mh = d->marker_h;
    int32_t step = mh + BOARD_SCALE_PX(1);
    int32_t max_top = vh - mh;
    if (max_top < 0) max_top = 0;
    int32_t min_center = thumb_h / 2;
    int32_t max_center = vh - thumb_h / 2;
    int32_t ys[SONG_RATING_SECTION_COUNT];
    for (int i = 0; i < n; i++) {
        int s = order[i];
        int32_t center = min_center;
        if (max_center > min_center)
            center += (int32_t) (((int64_t) (max_center - min_center) * d->section_y[s]) / range);
        int32_t top = center - mh / 2;
        if (top < 0) top = 0;
        if (top > max_top) top = max_top;
        if (i > 0 && top < ys[i - 1] + step) top = ys[i - 1] + step;
        ys[i] = top;
    }
    if (ys[n - 1] > max_top) {
        ys[n - 1] = max_top;
        for (int i = n - 2; i >= 0; i--)
            if (ys[i] > ys[i + 1] - step) ys[i] = ys[i + 1] - step;
        if (ys[0] < 0) {
            int32_t shift = -ys[0];
            for (int i = 0; i < n; i++) ys[i] += shift;
            if (ys[n - 1] > max_top) ys[n - 1] = max_top;
        }
    }
    for (int i = 0; i < n; i++) {
        lv_obj_t * label = d->marker[order[i]];
        lv_obj_align(label, LV_ALIGN_TOP_RIGHT, -(d->bar_w + BOARD_SCALE_PX(2)), ys[i]);
        lv_obj_remove_flag(label, LV_OBJ_FLAG_HIDDEN);
    }
}

/* Двигает бегунок полосы прокрутки под текущее положение сетки. */
static void grid_update_thumb(grid_data_t * d) {
    if (!d->rail || !d->thumb || lv_obj_has_flag(d->rail, LV_OBJ_FLAG_HIDDEN)) return;
    int32_t vh = lv_obj_get_height(d->self);
    int32_t range = lv_obj_get_scroll_top(d->self) + lv_obj_get_scroll_bottom(d->self);
    if (vh <= 0 || range <= 0) return;
    int32_t thumb_h = grid_thumb_height(d, vh, range);
    int32_t usable = vh - thumb_h;
    int32_t offset = lv_obj_get_scroll_top(d->self);
    if (offset < 0) offset = 0;
    if (offset > range) offset = range;
    int32_t y = usable > 0 ? (int32_t) (((int64_t) usable * offset) / range) : 0;
    lv_obj_set_pos(d->thumb, d->rail_hit_w - d->bar_w - BOARD_SCALE_PX(2), y);
    lv_obj_set_height(d->thumb, thumb_h);
    d->sb_thumb_h = thumb_h;
}

/* Обновляет полосу прокрутки, её бегунок и цифры секций оценок после перезагрузки. */
static void grid_update_scrollbar(grid_data_t * d) {
    if (!d->rail) return;
    int32_t vh = lv_obj_get_height(d->self);
    int32_t range = lv_obj_get_scroll_top(d->self) + lv_obj_get_scroll_bottom(d->self);
    if (range < 0) range = 0;
    if (vh <= 0 || range <= 0) {
        d->sb_dragging = false;
        lv_obj_add_flag(d->rail, LV_OBJ_FLAG_HIDDEN);
        for (int s = 0; s < SONG_RATING_SECTION_COUNT; s++)
            if (d->marker[s]) lv_obj_add_flag(d->marker[s], LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_color_t accent = lv_color_hex(gui_theme_accent_rgb());
    lv_color_t text = grid_style_color(&style_theme_text_primary, LV_STYLE_TEXT_COLOR, 0xE8ECF1);
    lv_color_t bg = grid_style_color(&style_theme_screen_bg, LV_STYLE_BG_COLOR, 0x0E1116);
    int32_t thumb_h = grid_thumb_height(d, vh, range);
    int32_t bar_x = d->rail_hit_w - d->bar_w - BOARD_SCALE_PX(2);
    if (d->track) {
        lv_obj_set_pos(d->track, bar_x, 0);
        lv_obj_set_size(d->track, d->bar_w, vh);
        lv_obj_set_style_bg_color(d->track, text, 0);
    }
    if (d->thumb) {
        lv_obj_set_pos(d->thumb, bar_x, 0);
        lv_obj_set_size(d->thumb, d->bar_w, thumb_h);
        lv_obj_set_style_bg_color(d->thumb, accent, 0);
    }
    for (int s = 0; s < SONG_RATING_SECTION_COUNT; s++) {
        lv_obj_t * label = d->marker[s];
        if (!label) continue;
        lv_obj_set_style_text_color(label, accent, 0);
        lv_obj_set_style_bg_color(label, bg, 0);
    }
    lv_obj_remove_flag(d->rail, LV_OBJ_FLAG_HIDDEN);
    grid_place_markers(d, vh, range, thumb_h);
    grid_update_thumb(d);
}

/* Переводит касание на полосе прокрутки в смещение сетки. */
static void grid_rail_apply(grid_data_t * d, int32_t pointer_y) {
    int32_t vh = lv_obj_get_height(d->self);
    int32_t range = lv_obj_get_scroll_top(d->self) + lv_obj_get_scroll_bottom(d->self);
    if (vh <= 0 || range <= 0) return;
    int32_t thumb_h = grid_thumb_height(d, vh, range);
    int32_t usable = vh - thumb_h;
    if (usable <= 0) return;
    int32_t top = pointer_y - d->sb_grab_dy;
    if (top < 0) top = 0;
    if (top > usable) top = usable;
    int32_t target = (int32_t) (((int64_t) top * range) / usable);
    int32_t current = lv_obj_get_scroll_top(d->self);
    if (current < 0) current = 0;
    if (target != current) lv_obj_scroll_to_y(d->self, target, LV_ANIM_OFF);
    grid_update_window(d->self, d);
    grid_update_thumb(d);
}

static bool grid_rail_point(grid_data_t * d, int32_t * out_x, int32_t * out_y) {
    lv_indev_t * indev = lv_indev_active();
    if (!indev || !d->rail) return false;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    lv_area_t area;
    lv_obj_get_coords(d->rail, &area);
    *out_x = p.x - area.x1;
    *out_y = p.y - area.y1;
    return true;
}

/* Нажатие на полосу: бегунок под пальцем или скачок в точку нажатия; протяжка ведёт сетку.
 * Левее видимой полосы (расширенная зона захвата) — относительный захват без скачка. */
static void grid_rail_event_cb(lv_event_t * e) {
    grid_data_t * d = lv_event_get_user_data(e);
    if (!d || d->magic != GRID_MAGIC) return;
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        d->sb_dragging = false;
        return;
    }
    int32_t x = 0, y = 0;
    if (!grid_rail_point(d, &x, &y)) return;
    if (code == LV_EVENT_PRESSED) {
        int32_t vh = lv_obj_get_height(d->self);
        int32_t range = lv_obj_get_scroll_top(d->self) + lv_obj_get_scroll_bottom(d->self);
        if (vh <= 0 || range <= 0) return;
        int32_t thumb_h = grid_thumb_height(d, vh, range);
        int32_t usable = vh - thumb_h;
        int32_t offset = lv_obj_get_scroll_top(d->self);
        if (offset < 0) offset = 0;
        if (offset > range) offset = range;
        int32_t top = usable > 0 ? (int32_t) (((int64_t) usable * offset) / range) : 0;
        d->sb_dragging = true;
        if (x >= d->rail_hit_w - d->rail_w) {
            d->sb_grab_dy = (y >= top && y <= top + thumb_h) ? (y - top) : (thumb_h / 2);
            grid_rail_apply(d, y);
        } else {
            d->sb_grab_dy = y - top;
        }
    } else if (code == LV_EVENT_PRESSING && d->sb_dragging) {
        grid_rail_apply(d, y);
    }
}

static void grid_place_spacer(grid_data_t * d) {
    lv_obj_set_pos(d->spacer, 0, d->content_height > 0 ? d->content_height - 1 : 0);
}

/* Первый индекс плитки в окне: верхняя видимая ячейка минус строка запаса. */
static int grid_first_visible_cell(const grid_data_t * d, int32_t scroll_y) {
    int first = 0;
    if (d->rating_layout) {
        first = -1;
        for (int s = SONG_RATING_MAX_STARS; s >= 0; s--) {
            int n = d->section_counts[s];
            if (!n) continue;
            int32_t top = d->section_y[s];
            int32_t bottom = top + d->header_h + ((n + GRID_COLS - 1) / GRID_COLS) * d->row_stride;
            if (scroll_y >= bottom) continue;
            int32_t rel = scroll_y - (top + d->header_h);
            int row = rel <= 0 ? 0 : (int) (rel / d->row_stride);
            first = d->section_first_cell[s] + row * GRID_COLS;
            break;
        }
        if (first < 0) first = 0;
    } else {
        int row = d->row_stride > 0 ? (int) (scroll_y / d->row_stride) : 0;
        first = row * GRID_COLS;
    }
    first -= GRID_COLS;
    if (first < 0) first = 0;
    int max_first = d->total - GRID_POOL_SIZE;
    if (max_first < 0) max_first = 0;
    if (first > max_first) first = max_first;
    return first;
}

static void grid_update_window(lv_obj_t * grid, grid_data_t * d) {
    int32_t scroll_y = lv_obj_get_scroll_y(grid);
    if (scroll_y < 0) scroll_y = 0;
    int first_cell = grid_first_visible_cell(d, scroll_y);
    int max_first = d->total - GRID_POOL_SIZE;
    if (max_first < 0) max_first = 0;
    if (first_cell > max_first) first_cell = max_first;
    grid_ensure_cache(d, first_cell);
    if (first_cell == d->window_start) {
        grid_update_message(grid, d);
        return;
    }
    d->window_start = first_cell;
    int end = first_cell + GRID_POOL_SIZE;
    if (end > d->total) end = d->total;
    for (int slot = 0; slot < GRID_POOL_SIZE; slot++) {
        int cell = d->tile_cell[slot];
        if (cell < first_cell || cell >= end) grid_hide_tile(d, slot);
    }
    for (int cell = first_cell; cell < end; cell++) {
        int slot = cell % GRID_POOL_SIZE;
        if (d->tile_cell[slot] == cell) continue;
        int at = cell - d->cache_start;
        if (!d->cache_rows || d->cache_start < 0 || at < 0 || at >= d->cache_count) {
            grid_hide_tile(d, slot);
            continue;
        }
        grid_bind_tile(d, slot, cell, &d->cache_rows[at]);
    }
    grid_fill_covers(d);
    grid_update_message(grid, d);
}

static void grid_poll_fetch_cb(lv_timer_t * timer) {
    if (gui_navigation_transition_in_progress()) return;
    lv_obj_t * grid = lv_timer_get_user_data(timer);
    grid_data_t * d = grid_live_data(grid);
    if (!d) {
        lv_timer_pause(timer);
        return;
    }
    grid_fetch_job_t * job = d->pending_job;
    if (!job) {
        lv_timer_pause(timer);
        return;
    }
    if (job->result_count >= 0) {
        pthread_join(job->thread, NULL);
        d->pending_job = NULL;
        int got = job->result_count;
        if (got < 0) got = 0;
        if (got > job->count) got = job->count;
        if (got > GRID_PAGE_SIZE) got = GRID_PAGE_SIZE;
        if (d->cache_rows) {
            memcpy(d->cache_rows, job->rows, (size_t) got * sizeof(*d->cache_rows));
            d->cache_count = got;
            d->cache_start = job->offset;
            d->cache_requested_count = job->count;
        }
        grid_job_release(job);
        d->window_start = -1;
        grid_update_window(grid, d);
        if (!d->pending_job) lv_timer_pause(timer);
        return;
    }
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long elapsed_ms = (now.tv_sec - d->pending_job_started_at.tv_sec) * 1000L +
                      (now.tv_nsec - d->pending_job_started_at.tv_nsec) / 1000000L;
    if (elapsed_ms >= GRID_FETCH_TIMEOUT_MS) {
        grid_abandon_job(job);
        d->pending_job = NULL;
        lv_timer_pause(timer);
        grid_update_message(grid, d);
    }
}

/* ---- Перезагрузка и видимость ---- */

static void grid_reload(lv_obj_t * grid, grid_data_t * d) {
    grid_cancel_pending_job(d);
    d->bind_gen++;
    grid_press_cancel(d);
    int32_t scroll_y = lv_obj_get_scroll_y(grid);
    if (scroll_y < 0) scroll_y = 0;
    grid_rebuild_layout(d);
    grid_update_headers(d);
    d->cache_start = -1;
    d->cache_count = 0;
    d->cache_requested_count = 0;
    grid_place_spacer(d);
    lv_obj_update_layout(grid);
    if (d->want_top) {
        scroll_y = 0;
        d->want_top = false;
    }
    lv_obj_scroll_to_y(grid, scroll_y, LV_ANIM_OFF);
    grid_reset_tiles(d);
    d->covers_due = true;
    grid_update_window(grid, d);
    grid_update_scrollbar(d);
}

void gui_album_grid_set_visible(lv_obj_t * grid, bool visible) {
    grid_data_t * d = grid_live_data(grid);
    if (!d || d->visible == visible) return;
    d->visible = visible;
    if (visible) {
        lv_obj_remove_flag(grid, LV_OBJ_FLAG_HIDDEN);
        d->thumb_commits = library_thumbnails_commit_count();
        d->covers_due = true;
        grid_reload(grid, d);
        if (d->poll_timer && d->pending_job) lv_timer_resume(d->poll_timer);
    } else {
        grid_cancel_pending_job(d);
        grid_press_cancel(d);
        if (d->press_timer) {
            lv_timer_delete(d->press_timer);
            d->press_timer = NULL;
        }
        if (d->poll_timer) lv_timer_pause(d->poll_timer);
        lv_obj_add_flag(grid, LV_OBJ_FLAG_HIDDEN);
        if (d->rail) lv_obj_add_flag(d->rail, LV_OBJ_FLAG_HIDDEN);
        d->sb_dragging = false;
    }
}

void gui_album_grid_rearm(lv_obj_t * grid) {
    grid_data_t * d = grid_live_data(grid);
    if (!d || !d->visible) return;
    grid_reload(grid, d);
}

void gui_album_grid_scroll_to_top(lv_obj_t * grid) {
    grid_data_t * d = grid_live_data(grid);
    if (!d) return;
    d->want_top = true;
    if (!d->visible) return;
    lv_obj_scroll_to_y(grid, 0, LV_ANIM_OFF);
    d->want_top = false;
    d->window_start = -1;
    grid_update_window(grid, d);
    grid_update_thumb(d);
}

void gui_album_grid_poll(lv_obj_t * grid, bool visible) {
    grid_data_t * d = grid_live_data(grid);
    if (!d || !d->visible || !visible) return;
    grid_tick_covers(d, true);
}

void gui_album_grid_dispatch_ready(void) {
    for (grid_data_t * d = grid_live_head; d; d = d->next_live) {
        if (d->pending_job && d->poll_timer && !lv_timer_get_paused(d->poll_timer) &&
            d->pending_job->result_count >= 0)
            lv_timer_ready(d->poll_timer);
    }
}

bool gui_album_grid_busy(void) {
    for (grid_data_t * d = grid_live_head; d; d = d->next_live)
        if (d->pending_job) return true;
    return false;
}

/* ---- Касания плиток ---- */

static void grid_press_unnotify(grid_data_t * d) {
    if (d->press_timer) {
        lv_timer_delete(d->press_timer);
        d->press_timer = NULL;
    }
    if (!d->press_notified) return;
    d->press_notified = false;
    if (d->on_press) d->on_press(d->press_logical, false);
}

static void grid_press_cancel(grid_data_t * d) {
    grid_press_unnotify(d);
    d->press_slot = -1;
    d->press_cell = -1;
}

static bool grid_press_matches(const grid_data_t * d, int slot) {
    if (d->press_slot < 0) return false;
    return d->press_slot == slot && d->press_bind_gen == d->bind_gen &&
           d->tile_cell[slot] == d->press_cell &&
           d->tile_identity[slot] == d->press_identity &&
           d->tile_label_hash[slot] == d->press_label_hash;
}

static bool grid_press_settle(grid_data_t * d, int slot) {
    bool same = grid_press_matches(d, slot);
    if (same) {
        if (d->press_timer) {
            lv_timer_delete(d->press_timer);
            d->press_timer = NULL;
        }
        d->press_slot = -1;
        d->press_cell = -1;
        d->press_notified = false;
    } else {
        grid_press_cancel(d);
    }
    return same;
}

static void grid_press_record(grid_data_t * d, int slot) {
    grid_press_cancel(d);
    int cell = d->tile_cell[slot];
    if (cell < 0) return;
    d->press_slot = slot;
    d->press_cell = cell;
    d->press_bind_gen = d->bind_gen;
    d->press_identity = d->tile_identity[slot];
    d->press_label_hash = d->tile_label_hash[slot];
}

static void grid_press_notice_cb(lv_timer_t * timer) {
    grid_data_t * d = lv_timer_get_user_data(timer);
    d->press_timer = NULL;
    if (d->press_slot < 0 || !d->on_press) return;
    if (!grid_press_matches(d, d->press_slot)) return;
    int logical = grid_cell_logical(d->press_cell);
    if (logical < 0) return;
    d->press_notified = true;
    d->press_logical = logical;
    d->on_press(logical, true);
}

static void grid_tile_click_cb(lv_event_t * e) {
    grid_tile_ctx_t * ctx = lv_event_get_user_data(e);
    grid_data_t * d = ctx->d;
    lv_event_code_t code = lv_event_get_code(e);
    if (code != (d->on_long_press ? LV_EVENT_SHORT_CLICKED : LV_EVENT_CLICKED)) return;
    if (!grid_press_settle(d, ctx->slot)) return;
    int cell = d->tile_cell[ctx->slot];
    if (cell < 0) return;
    int logical = grid_cell_logical(cell);
    if (logical < 0 || !d->on_click) return;
    d->on_click(logical);
}

static void grid_tile_press_cb(lv_event_t * e) {
    lv_event_code_t code = lv_event_get_code(e);
    grid_tile_ctx_t * ctx = lv_event_get_user_data(e);
    grid_data_t * d = ctx->d;
    if (code == LV_EVENT_PRESSED) {
        grid_press_record(d, ctx->slot);
        if (d->press_slot < 0 || !d->on_press) return;
        if (d->scrolled && lv_tick_elaps(d->last_scroll_tick) < GRID_PRESS_AFTER_SCROLL_MS) return;
        d->press_timer = lv_timer_create(grid_press_notice_cb, GRID_PRESS_NOTICE_MS, d);
        if (d->press_timer) lv_timer_set_repeat_count(d->press_timer, 1);
    } else if (code == LV_EVENT_LONG_PRESSED) {
        grid_press_unnotify(d);
    } else {
        grid_press_cancel(d);
    }
}

static void grid_tile_long_press_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_LONG_PRESSED) return;
    grid_tile_ctx_t * ctx = lv_event_get_user_data(e);
    grid_data_t * d = ctx->d;
    int cell = d->tile_cell[ctx->slot];
    if (cell < 0) return;
    if (!grid_press_matches(d, ctx->slot)) {
        grid_press_cancel(d);
        return;
    }
    int logical = grid_cell_logical(cell);
    if (logical >= 0 && d->on_long_press) d->on_long_press(logical);
}

static void grid_tile_menu_release_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    grid_tile_ctx_t * ctx = lv_event_get_user_data(e);
    grid_press_cancel(ctx->d);
}

static bool grid_finger_scrolling(const lv_obj_t * grid) {
    for (lv_indev_t * indev = lv_indev_get_next(NULL); indev; indev = lv_indev_get_next(indev))
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER && lv_indev_get_scroll_obj(indev) == grid) return true;
    return false;
}

static void grid_scroll_begin_cb(lv_event_t * e) {
    grid_data_t * d = lv_event_get_user_data(e);
    if (!d) return;
    if (grid_finger_scrolling(d->self)) grid_press_cancel(d);
    else grid_press_unnotify(d);
}

static void grid_scroll_event_cb(lv_event_t * e) {
    lv_obj_t * grid = lv_event_get_target(e);
    grid_data_t * d = grid_live_data(grid);
    if (!d) return;
    d->last_scroll_tick = lv_tick_get();
    d->scrolled = true;
    grid_update_window(grid, d);
    grid_update_thumb(d);
}

static void grid_delete_event_cb(lv_event_t * e) {
    lv_obj_t * grid = lv_event_get_target(e);
    grid_data_t * d = lv_obj_get_user_data(grid);
    if (!d) return;
    grid_unregister(d);
    if (d->rail) {
        lv_obj_delete(d->rail);
        d->rail = NULL;
    }
    grid_press_unnotify(d);
    if (d->press_timer) {
        lv_timer_delete(d->press_timer);
        d->press_timer = NULL;
    }
    if (d->poll_timer) {
        lv_timer_delete(d->poll_timer);
        d->poll_timer = NULL;
    }
    if (d->pending_job) {
        grid_abandon_job(d->pending_job);
        d->pending_job = NULL;
    }
    for (int slot = 0; slot < GRID_POOL_SIZE; slot++) free(d->tile_pixels[slot]);
    free(d->cache_rows);
    d->magic = 0;
    lv_obj_set_user_data(grid, NULL);
    free(d);
}

/* ---- Создание виджета ---- */

/* Заголовки секций оценок внутри прокручиваемого содержимого сетки (скрыты вне режима оценок). */
static void grid_create_headers(grid_data_t * d) {
    int32_t w = GRID_COLS * d->cell_w + (GRID_COLS - 1) * d->gap;
    for (int s = 0; s < SONG_RATING_SECTION_COUNT; s++) {
        lv_obj_t * box = lv_obj_create(d->self);
        if (!box) continue;
        lv_obj_remove_style_all(box);
        lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(box, w, d->header_h);
        lv_obj_add_flag(box, LV_OBJ_FLAG_HIDDEN);
        d->section_box[s] = box;
        if (s == 0) {
            lv_obj_t * label = lv_label_create(box);
            if (!label) continue;
            lv_obj_remove_flag(label, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_style(label, &style_theme_text_muted, 0);
            lv_obj_set_style_text_font(label, d->header_font, 0);
            lv_label_set_text(label, TR("Unrated"));
            lv_obj_align(label, LV_ALIGN_LEFT_MID, 0, 0);
            d->section_label = label;
        } else {
            lv_obj_t * stars = star_rating_create(box, d->star_px, false);
            if (!stars) continue;
            star_rating_set_filled_only(stars);
            lv_obj_align(stars, LV_ALIGN_LEFT_MID, 0, 0);
            d->section_star[s] = stars;
        }
    }
}

static void grid_create_marker(grid_data_t * d, lv_obj_t * rail, int stars) {
    lv_obj_t * label = lv_label_create(rail);
    if (!label) return;
    char text[4];
    snprintf(text, sizeof(text), "%d", stars);
    lv_label_set_text(label, text);
    lv_obj_remove_flag(label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(label, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_size(label, d->marker_w, d->marker_h);
    lv_obj_set_style_text_font(label, gui_theme_font(GUI_FONT_ROLE_SUBTEXT), 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_bg_opa(label, LV_OPA_80, 0);
    lv_obj_set_style_radius(label, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_all(label, 0, 0);
    d->marker[stars] = label;
}

static void grid_rail_delete_cb(lv_event_t * e) {
    grid_data_t * d = lv_obj_get_user_data(lv_event_get_target(e));
    if (!d || d->magic != GRID_MAGIC) return;
    d->rail = NULL;
    d->track = NULL;
    d->thumb = NULL;
    for (int s = 0; s < SONG_RATING_SECTION_COUNT; s++) d->marker[s] = NULL;
    d->sb_dragging = false;
}

/* Полоса прокрутки — прозрачная область захвата поверх правого края сетки (сестра сетки на экране). */
static void grid_create_rail(grid_data_t * d, lv_obj_t * parent, int32_t height) {
    if (!parent || height <= 0) return;
    lv_obj_t * rail = lv_obj_create(parent);
    if (!rail) return;
    lv_obj_remove_style_all(rail);
    lv_obj_remove_flag(rail, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(rail, LV_OBJ_FLAG_CLICKABLE);
    /* Ширина области захвата больше видимой полосы: тянется и чуть левее, сама полоса не растёт. */
    lv_obj_set_size(rail, d->rail_hit_w, height);
    lv_obj_align(rail, LV_ALIGN_BOTTOM_RIGHT, 0, -HOME_INDICATOR_CONTENT_INSET);
    lv_obj_set_user_data(rail, d);
    d->rail = rail;
    d->track = lv_obj_create(rail);
    if (d->track) {
        lv_obj_remove_style_all(d->track);
        lv_obj_remove_flag(d->track, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_radius(d->track, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(d->track, LV_OPA_20, 0);
    }
    d->thumb = lv_obj_create(rail);
    if (d->thumb) {
        lv_obj_remove_style_all(d->thumb);
        lv_obj_remove_flag(d->thumb, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_radius(d->thumb, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(d->thumb, LV_OPA_COVER, 0);
    }
    for (int s = 0; s <= SONG_RATING_MAX_STARS; s++) grid_create_marker(d, rail, s);
    lv_obj_add_event_cb(rail, grid_rail_event_cb, LV_EVENT_PRESSED, d);
    lv_obj_add_event_cb(rail, grid_rail_event_cb, LV_EVENT_PRESSING, d);
    lv_obj_add_event_cb(rail, grid_rail_event_cb, LV_EVENT_RELEASED, d);
    lv_obj_add_event_cb(rail, grid_rail_event_cb, LV_EVENT_PRESS_LOST, d);
    lv_obj_add_event_cb(rail, grid_rail_delete_cb, LV_EVENT_DELETE, NULL);
    lv_obj_set_scroll_blit_fixed_column(d->self, rail);
    lv_obj_add_flag(rail, LV_OBJ_FLAG_HIDDEN);
}

static void grid_measure(grid_data_t * d) {
    int32_t width = lv_display_get_horizontal_resolution(lv_display_get_default());
    d->side = BOARD_SCALE_PX(12);
    d->gap = BOARD_SCALE_PX(10);
    d->row_gap = BOARD_SCALE_PX(14);
    d->label_gap = BOARD_SCALE_PX(6);
    d->font = gui_theme_font(GUI_FONT_ROLE_SUBTEXT);
    d->cell_w = (width - 2 * d->side - 2 * d->gap) / GRID_COLS;
    if (d->cell_w < 1) d->cell_w = 1;
    d->cover_px = d->cell_w;
    d->label_h = lv_font_get_line_height(d->font) * 2;
    d->row_stride = d->cover_px + d->label_gap + d->label_h + d->row_gap;
    d->header_font = gui_theme_font(GUI_FONT_ROLE_BODY);
    d->star_px = BOARD_SCALE_PX(28);
    d->header_h = d->star_px + BOARD_SCALE_PX(16);
    d->bar_w = BOARD_SCALE_PX(6);
    d->rail_w = BOARD_SCALE_PX(28);
    d->rail_hit_w = d->rail_w + BOARD_SCALE_PX(28);
    d->marker_w = BOARD_SCALE_PX(18);
    d->marker_h = lv_font_get_line_height(gui_theme_font(GUI_FONT_ROLE_SUBTEXT));
}

static void grid_create_tile(grid_data_t * d, int slot) {
    lv_obj_t * tile = lv_obj_create(d->self);
    lv_obj_remove_style_all(tile);
    lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(tile, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(tile, d->cell_w, d->cover_px + d->label_gap + d->label_h);
    lv_obj_t * cover = lv_obj_create(tile);
    lv_obj_remove_style_all(cover);
    lv_obj_remove_flag(cover, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(cover, d->cover_px, d->cover_px);
    lv_obj_set_pos(cover, 0, 0);
    lv_obj_set_style_radius(cover, BOARD_SCALE_PX(14), 0);
    lv_obj_set_style_clip_corner(cover, true, 0);
    lv_obj_add_style(cover, &style_theme_card_bg, 0);
    lv_obj_set_style_bg_opa(cover, LV_OPA_COVER, 0);
    lv_obj_t * img = lv_image_create(cover);
    lv_obj_remove_flag(img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(img, d->cover_px, d->cover_px);
    lv_obj_set_pos(img, 0, 0);
    lv_image_set_inner_align(img, LV_IMAGE_ALIGN_STRETCH);
    lv_obj_t * label = lv_label_create(tile);
    lv_obj_remove_flag(label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_style(label, &style_theme_text_primary, 0);
    lv_obj_set_style_text_font(label, d->font, 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    lv_obj_set_size(label, d->cell_w, d->label_h);
    lv_obj_set_pos(label, 0, d->cover_px + d->label_gap);
    lv_label_set_text(label, "");
    lv_obj_add_flag(tile, LV_OBJ_FLAG_HIDDEN);
    d->tiles[slot] = tile;
    d->tile_img[slot] = img;
    d->tile_label[slot] = label;
    d->tile_cell[slot] = -1;
    d->tile_ctx[slot].d = d;
    d->tile_ctx[slot].slot = slot;
    grid_tile_ctx_t * ctx = &d->tile_ctx[slot];
    lv_obj_add_event_cb(tile, grid_tile_click_cb, d->on_long_press ? LV_EVENT_SHORT_CLICKED : LV_EVENT_CLICKED, ctx);
    lv_obj_add_event_cb(tile, grid_tile_press_cb, LV_EVENT_PRESSED, ctx);
    lv_obj_add_event_cb(tile, grid_tile_press_cb, LV_EVENT_PRESS_LOST, ctx);
    lv_obj_add_event_cb(tile, grid_tile_press_cb, LV_EVENT_LONG_PRESSED, ctx);
    if (d->on_long_press) {
        lv_obj_add_event_cb(tile, grid_tile_long_press_cb, LV_EVENT_LONG_PRESSED, ctx);
        lv_obj_add_event_cb(tile, grid_tile_menu_release_cb, LV_EVENT_CLICKED, ctx);
    }
}

static void grid_create_spacer(grid_data_t * d) {
    lv_obj_t * spacer = lv_obj_create(d->self);
    lv_obj_set_size(spacer, 1, 1);
    lv_obj_set_style_bg_opa(spacer, 0, 0);
    lv_obj_set_style_border_width(spacer, 0, 0);
    lv_obj_remove_flag(spacer, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    d->spacer = spacer;
    grid_place_spacer(d);
}

lv_obj_t * gui_album_grid_create(lv_obj_t * parent, lv_obj_t * proxy_list,
                                 gui_album_grid_index_cb_t on_click,
                                 gui_album_grid_index_cb_t on_long_press,
                                 gui_album_grid_press_cb_t on_press) {
    if (!parent) return NULL;
    lv_obj_t * grid = lv_obj_create(parent);
    if (!grid) return NULL;
    grid_data_t * d = calloc(1, sizeof(*d));
    if (!d) {
        lv_obj_delete(grid);
        return NULL;
    }
    d->magic = GRID_MAGIC;
    d->self = grid;
    d->proxy_list = proxy_list;
    d->on_click = on_click;
    d->on_long_press = on_long_press;
    d->on_press = on_press;
    d->window_start = -1;
    d->cache_start = -1;
    d->press_slot = -1;
    d->press_cell = -1;
    grid_measure(d);
    int32_t grid_h = lv_display_get_vertical_resolution(lv_display_get_default()) - STATUS_BAR_CLEARANCE -
                     TITLE_ROW_HEIGHT - HOME_INDICATOR_CONTENT_INSET;
    lv_obj_set_size(grid, lv_pct(100), grid_h);
    lv_obj_align(grid, LV_ALIGN_BOTTOM_MID, 0, -HOME_INDICATOR_CONTENT_INSET);
    lv_obj_set_style_bg_opa(grid, 0, 0);
    lv_obj_set_style_border_width(grid, 0, 0);
    lv_obj_set_style_pad_all(grid, 0, 0);
    lv_obj_set_scroll_dir(grid, LV_DIR_VER);
    /* Родная полоса LVGL выключена: её роль играет своя полоса с бегунком и цифрами секций. */
    lv_obj_set_scrollbar_mode(grid, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_pad_bottom(grid, BOARD_SCALE_PX(8), 0);
    ui_scroll_blit_enable(grid);
    for (int slot = 0; slot < GRID_POOL_SIZE; slot++) grid_create_tile(d, slot);
    grid_create_headers(d);
    grid_create_spacer(d);
    lv_obj_set_user_data(grid, d);
    d->message = build_list_message(grid, TR("No items"), TR("There are no entries in this view."));
    lv_obj_set_x(d->message, (screen_builders_active_display_width() - LIST_ROW_WIDTH) / 2);
    lv_obj_add_event_cb(grid, grid_scroll_event_cb, LV_EVENT_SCROLL, NULL);
    lv_obj_add_event_cb(grid, grid_scroll_begin_cb, LV_EVENT_SCROLL_BEGIN, d);
    lv_obj_add_event_cb(grid, grid_delete_event_cb, LV_EVENT_DELETE, NULL);
    grid_create_rail(d, parent, grid_h);
    d->poll_timer = lv_timer_create(grid_poll_fetch_cb, GRID_FETCH_POLL_MS, grid);
    if (d->poll_timer) lv_timer_pause(d->poll_timer);
    grid_register(d);
    lv_obj_add_flag(grid, LV_OBJ_FLAG_HIDDEN);
    grid_update_message(grid, d);
    return grid;
}

/* ---- Глиф кнопки-переключателя вида ---- */

static const char grid_glyph_marker = 0;

static lv_color_t grid_glyph_color(void) {
    lv_style_value_t value;
    if (lv_style_get_prop(&style_theme_text_primary, LV_STYLE_TEXT_COLOR, &value) == LV_STYLE_RES_FOUND)
        return value.color;
    return lv_color_hex(0xE8ECF1);
}

static lv_obj_t * grid_glyph_box(lv_obj_t * button, lv_color_t color,
                                 int32_t w, int32_t h, int32_t radius) {
    lv_obj_t * box = lv_obj_create(button);
    lv_obj_remove_style_all(box);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(box, w, h);
    lv_obj_set_style_bg_color(box, color, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, radius, 0);
    lv_obj_set_user_data(box, (void *) &grid_glyph_marker);
    return box;
}

void gui_album_grid_build_glyph(lv_obj_t * button, bool show_grid_glyph) {
    if (!button) return;
    uint32_t i = 0;
    while (i < lv_obj_get_child_count(button)) {
        lv_obj_t * child = lv_obj_get_child(button, (int32_t) i);
        if (lv_obj_get_user_data(child) != (void *) &grid_glyph_marker) {
            i++;
            continue;
        }
        lv_obj_delete(child);
    }
    lv_color_t color = grid_glyph_color();
    if (show_grid_glyph) {
        int32_t s = BOARD_SCALE_PX(9), g = BOARD_SCALE_PX(4);
        int32_t off = (s + g) / 2;
        for (int idx = 0; idx < 4; idx++) {
            lv_obj_t * box = grid_glyph_box(button, color, s, s, BOARD_SCALE_PX(2));
            lv_obj_align(box, LV_ALIGN_CENTER, (idx % 2) ? off : -off, (idx / 2) ? off : -off);
        }
        return;
    }
    int32_t w = BOARD_SCALE_PX(22), h = BOARD_SCALE_PX(4), g = BOARD_SCALE_PX(4);
    for (int idx = -1; idx <= 1; idx++) {
        lv_obj_t * box = grid_glyph_box(button, color, w, h, h / 2);
        lv_obj_align(box, LV_ALIGN_CENTER, 0, idx * (h + g));
    }
}
