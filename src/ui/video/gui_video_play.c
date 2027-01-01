#include "gui_video_play.h"

#include <stdio.h>
#include <string.h>

#include "src/misc/cache/instance/lv_image_cache.h"

#include "../application/gui.h"
#include "../assets/assets.h"
#include "../shell/gui_navigation.h"
#include "../text/i18n/i18n.h"
#include "../text/rendering/fallback_font.h"
#include "../widgets/builders/screen_builders.h"
#include "../../core/device/app_registry.h"
#include "../../hardware/indicators/backlight.h"
#include "../../video/subtitles.h"
#include "../../video/video.h"
#include "../../video/videoresume.h"

/* Частота опроса: кадр нужен каждые 33–42 мс, а таймер на 10 мс опаздывает
 * не больше чем на 10 мс; вхолостую это одна блокировка и сравнение. */
#define POLL_MS 10
/* Сколько держатся органы управления во время показа. На паузе — всегда. */
#define CONTROLS_SHOWN_MS 3000
/* Как часто обновляется полоса и время. */
#define PROGRESS_MS 500
/* Шаг перемотки кнопками «−10» и «+10». */
#define SEEK_STEP_S 10
/* Продолжение с прошлого места: старт чуть раньше, чтобы подхватить нить;
 * фильм, оставленный в первые полминуты или в последнюю двадцатую часть
 * (титры; не меньше десяти секунд), открывается с начала. */
#define RESUME_BACK_MS 5000
#define RESUME_MIN_MS 30000
#define RESUME_END_MIN_MS 10000

/* Круглые кнопки и расстояние между тремя средними. */
#define BTN_SIZE 84
#define BTN_BIG 108
#define BTN_SPREAD 150
#define EDGE_GAP 20

#define BAR_THICK 8
#define BAR_MARGIN 44
/* Ширина полосы вокруг полоски, которая ловит палец: сама полоска тонкая. */
#define BAR_TOUCH 64
/* Поля вокруг полоски. */
#define TIME_W 96
#define TIME_H 26
#define TIME_OFF 26

/* Субтитры: поля по бокам, отступ от нижнего края (над полосой и временем)
 * и под картинкой с широкой чёрной полосой снизу, предел высоты. */
#define SUBS_SIDE 32
#define SUBS_BOTTOM 84
#define SUBS_GAP 10
#define SUBS_MAX_H 150

static int panel_w = 480, panel_h = 800;

static lv_obj_t * screen;
static lv_obj_t * picture;
static lv_image_dsc_t picture_dsc;
static lv_obj_t * veil_label;
static lv_obj_t * subs_label;
static bool subs_have;
static int subs_cue = -1;
static unsigned subs_layout;

/* Органы управления показываются и прячутся одной группой. */
static lv_obj_t * controls;
static lv_obj_t * btn_close, * btn_play, * btn_back10, * btn_fwd10;
static lv_obj_t * img_close, * img_play, * img_back10, * img_fwd10;
static lv_obj_t * bar, * bar_fill;
static lv_obj_t * bar_touch;
static lv_obj_t * time_at, * time_total;
/* Палец на полоске: заполнение идёт за ним в тысячных долях фильма, а
 * фильм переходит туда, когда палец отпущен. */
static bool bar_dragging;
static int bar_drag_value;

static lv_timer_t * poll_timer;
static uint32_t controls_shown_ms;
static uint32_t progress_ms;
static bool laid_out_turned;
static bool laid_out;
static bool leaving;
static bool failure_shown;

static char pending_path[1024];
static char playing_path[1024];
static bool on_screen;

static void play_cb(lv_event_t * e);

/* ---- рисование и субтитры ---- */

static void place(lv_obj_t * obj, int cx, int cy) {
    lv_obj_set_pos(obj, cx - lv_obj_get_width(obj) / 2, cy - lv_obj_get_height(obj) / 2);
}

/* Чёрная полоса под картинкой, как её видит зритель: ничего, пока картинка
 * не появилась или доходит до края. */
static int band_below_picture(bool turned) {
    int x, y, w, h;
    if (!video_picture_area(&x, &y, &w, &h)) return 0;
    /* У повёрнутой картинки её низ — вдоль левого края панели. */
    return turned ? x : panel_h - (y + h);
}

/* Что ещё, кроме текста, определяет место реплики: как повёрнут фильм и
 * где на панели лежит картинка. */
static unsigned subs_layout_now(void) {
    int x = 0, y = 0, w = 0, h = 0;
    video_picture_area(&x, &y, &w, &h);
    return (unsigned) video_turned() | (unsigned) x << 1 | (unsigned) y << 11 |
           (unsigned) w << 21;
}

/* Ставит реплику в её месте с учётом поворота: у повёрнутой картинки низ —
 * это левый край панели, поэтому и подпись поворачивается вслед за ней. */
static void subs_place(void) {
    bool turned = video_turned();
    int across = turned ? panel_h : panel_w;
    int width = across - 2 * SUBS_SIDE;
    if (width < 1) width = 1;
    lv_obj_set_style_transform_rotation(subs_label, turned ? 900 : 0, 0);
    lv_obj_set_width(subs_label, width);
    lv_obj_set_height(subs_label, LV_SIZE_CONTENT);
    lv_obj_update_layout(subs_label);
    int32_t w = lv_obj_get_width(subs_label);
    int32_t h = lv_obj_get_height(subs_label);
    int band = band_below_picture(turned);
    int visual_w = turned ? (int) h : (int) w;
    int band_gap = band - visual_w - SUBS_GAP;
    int from_edge = band_gap > SUBS_BOTTOM ? band_gap : SUBS_BOTTOM;
    int cx = turned ? from_edge + visual_w / 2 : panel_w / 2;
    int cy = turned ? panel_h / 2 : panel_h - from_edge - (int) h / 2;
    lv_obj_set_pos(subs_label, cx - (int) w / 2, cy - (int) h / 2);
}

/* Держит реплику в соответствии с текущим местом фильма. Каждый тик. */
static void subs_update(void) {
    if (!subs_have) return;
    int cue = subtitles_cue_at(video_position_ms());
    unsigned layout = subs_layout_now();
    if (cue == subs_cue && layout == subs_layout) return;
    subs_cue = cue;
    subs_layout = layout;
    if (cue < 0) {
        lv_obj_add_flag(subs_label, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_label_set_text(subs_label, subtitles_text(cue));
    lv_obj_remove_flag(subs_label, LV_OBJ_FLAG_HIDDEN);
    subs_place();
}

static void subs_open(const char * path) {
    subs_have = subtitles_load(path);
    subs_cue = -1;
    subs_layout = 0;
    lv_label_set_text(subs_label, "");
    lv_obj_add_flag(subs_label, LV_OBJ_FLAG_HIDDEN);
}

static void subs_close(void) {
    subs_have = false;
    subs_cue = -1;
    subs_layout = 0;
    if (subs_label) {
        lv_label_set_text(subs_label, "");
        lv_obj_add_flag(subs_label, LV_OBJ_FLAG_HIDDEN);
    }
    subtitles_unload();
}

/* ---- органы управления ---- */

/* «4:07», а с первого часа — «1:04:07». */
static void format_time(int64_t ms, char * out, size_t size) {
    long s = ms > 0 ? (long) (ms / 1000) : 0;
    if (s >= 3600)
        snprintf(out, size, "%ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
    else
        snprintf(out, size, "%ld:%02ld", s / 60, s % 60);
}

static void refresh_play_icon(void) {
    if (!img_play) return;
    const char * asset = video_paused() ? "playing_plane/btn_play.png" : "playing_plane/btn_pause.png";
    lv_image_set_src(img_play, asset_path(asset));
}

static void rotate_icons(int32_t angle) {
    if (img_play) lv_image_set_rotation(img_play, angle);
    lv_obj_t * const labels[] = { img_back10, img_fwd10, img_close };
    for (size_t i = 0; i < sizeof(labels) / sizeof(labels[0]); i++)
        if (labels[i]) lv_obj_set_style_transform_rotation(labels[i], angle, 0);
}

static void layout_time_labels(bool turned) {
    int32_t angle = turned ? 900 : 0;
    lv_obj_set_style_transform_rotation(time_at, angle, 0);
    lv_obj_set_style_transform_rotation(time_total, angle, 0);
    lv_obj_set_style_text_align(time_at, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_align(time_total, LV_TEXT_ALIGN_RIGHT, 0);
}

static void layout_turned(int cx, int cy) {
    place(btn_back10, cx, cy - BTN_SPREAD);
    place(btn_play, cx, cy);
    place(btn_fwd10, cx, cy + BTN_SPREAD);
    place(btn_close, panel_w - EDGE_GAP - BTN_SIZE / 2, EDGE_GAP + BTN_SIZE / 2);
    /* Вдоль левого края, заполняется сверху вниз — слева направо для зрителя. */
    lv_obj_set_size(bar, BAR_THICK, panel_h - 2 * BAR_MARGIN);
    lv_obj_set_pos(bar, EDGE_GAP, BAR_MARGIN);
    lv_obj_set_size(bar_touch, BAR_TOUCH, panel_h);
    lv_obj_set_pos(bar_touch, 0, 0);
    layout_time_labels(true);
    place(time_at, EDGE_GAP + BAR_THICK + TIME_OFF, BAR_MARGIN + TIME_W / 2);
    place(time_total, EDGE_GAP + BAR_THICK + TIME_OFF, panel_h - BAR_MARGIN - TIME_W / 2);
}

static void layout_upright(int cx, int cy) {
    place(btn_back10, cx - BTN_SPREAD, cy);
    place(btn_play, cx, cy);
    place(btn_fwd10, cx + BTN_SPREAD, cy);
    place(btn_close, EDGE_GAP + BTN_SIZE / 2, EDGE_GAP + BTN_SIZE / 2);
    lv_obj_set_size(bar, panel_w - 2 * BAR_MARGIN, BAR_THICK);
    lv_obj_set_pos(bar, BAR_MARGIN, panel_h - EDGE_GAP - BAR_THICK);
    lv_obj_set_size(bar_touch, panel_w, BAR_TOUCH);
    lv_obj_set_pos(bar_touch, 0, panel_h - BAR_TOUCH);
    layout_time_labels(false);
    place(time_at, BAR_MARGIN + TIME_W / 2, panel_h - EDGE_GAP - BAR_THICK - TIME_OFF);
    place(time_total, panel_w - BAR_MARGIN - TIME_W / 2,
          panel_h - EDGE_GAP - BAR_THICK - TIME_OFF);
}

/* Раскладка для того, кто смотрит. У повёрнутой картинки её верх — вдоль
 * правого края панели, поэтому «поперёк» — это сверху вниз по панели. */
static void layout_controls(bool turned) {
    if (laid_out && turned == laid_out_turned) return;
    laid_out = true;
    laid_out_turned = turned;
    rotate_icons(turned ? 900 : 0);
    lv_obj_update_layout(controls);
    int cx = panel_w / 2, cy = panel_h / 2;
    if (turned) layout_turned(cx, cy);
    else layout_upright(cx, cy);
}

static void refresh_progress(void) {
    int64_t total = video_duration_ms();
    int64_t at = video_position_ms();
    int value = total > 0 ? (int) (at * 1000 / total) : 0;
    if (value > 1000) value = 1000;
    /* Под пальцем полоса показывает, где палец, а не где фильм. */
    if (bar_dragging) {
        value = bar_drag_value;
        at = total * value / 1000;
    }
    char text[40];
    format_time(at, text, sizeof(text));
    if (strcmp(lv_label_get_text(time_at), text) != 0) lv_label_set_text(time_at, text);
    format_time(total, text, sizeof(text));
    if (strcmp(lv_label_get_text(time_total), text) != 0) lv_label_set_text(time_total, text);
    if (laid_out_turned)
        lv_obj_set_size(bar_fill, BAR_THICK, (panel_h - 2 * BAR_MARGIN) * value / 1000);
    else
        lv_obj_set_size(bar_fill, (panel_w - 2 * BAR_MARGIN) * value / 1000, BAR_THICK);
    progress_ms = lv_tick_get();
}

static void controls_show(void) {
    layout_controls(video_turned());
    refresh_play_icon();
    refresh_progress();
    lv_obj_remove_flag(controls, LV_OBJ_FLAG_HIDDEN);
    controls_shown_ms = lv_tick_get();
}

static void controls_hide(void) {
    if (controls) lv_obj_add_flag(controls, LV_OBJ_FLAG_HIDDEN);
}

static bool controls_visible(void) {
    return controls && !lv_obj_has_flag(controls, LV_OBJ_FLAG_HIDDEN);
}

/* На паузе экран может погаснуть, как обычно; во время показа его не
 * трогают часами, и он должен оставаться включённым. */
static void hold_screen(void) {
    gui_video_keep_screen_on(video_running() && !video_paused() && !video_failed() &&
                             !video_ended());
}

static void picture_tap_cb(lv_event_t * e) {
    (void) e;
    if (controls_visible() && !video_paused() && !video_failed())
        controls_hide();
    else
        controls_show();
}

/* Палец на полоске: перемотка происходит один раз, когда палец отпущен.
 * Каждая перемотка выбрасывает уже декодированное и начинает с ключевого
 * кадра; если делать это всю дорогу, на экране не будет ничего. */
static void bar_touch_cb(lv_event_t * e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (video_failed() || video_duration_ms() <= 0) {
        bar_dragging = false;
        return;
    }
    if (code == LV_EVENT_PRESSED || code == LV_EVENT_PRESSING) {
        lv_indev_t * indev = lv_indev_active();
        if (!indev) return;
        lv_point_t point;
        lv_indev_get_point(indev, &point);
        /* Вдоль полоски: вниз по панели у повёрнутой, иначе поперёк. */
        int along = laid_out_turned ? point.y : point.x;
        int length = (laid_out_turned ? panel_h : panel_w) - 2 * BAR_MARGIN;
        int value = length > 0 ? (along - BAR_MARGIN) * 1000 / length : 0;
        bar_drag_value = value < 0 ? 0 : value > 1000 ? 1000 : value;
        bar_dragging = true;
        refresh_progress();
        controls_shown_ms = lv_tick_get(); /* не прятать из-под пальца */
    } else if (code == LV_EVENT_RELEASED) {
        if (bar_dragging) {
            video_seek_to(video_duration_ms() * bar_drag_value / 1000);
            bar_dragging = false;
            controls_shown_ms = lv_tick_get();
        }
    } else if (code == LV_EVENT_PRESS_LOST) {
        bar_dragging = false;
        refresh_progress();
    }
}

static void play_cb(lv_event_t * e) {
    (void) e;
    if (video_failed()) return;
    video_set_paused(!video_paused());
    hold_screen();
    controls_show();
}

static void seek_cb(lv_event_t * e) {
    int step = (int) (intptr_t) lv_event_get_user_data(e);
    if (video_failed()) return;
    video_seek_relative(step);
    controls_show();
}

static void close_cb(lv_event_t * e) {
    (void) e;
    if (leaving) return;
    leaving = true;
    nav_pop();
}

/* ---- виджеты ---- */

static void build_shade_layer(void) {
    lv_obj_t * zone = lv_obj_create(screen);
    lv_obj_remove_style_all(zone);
    lv_obj_set_pos(zone, 0, 0);
    lv_obj_set_size(zone, panel_w, panel_h);
    lv_obj_add_flag(zone, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(zone, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(zone, picture_tap_cb, LV_EVENT_CLICKED, NULL);
}

/* Круглая тёмная полупрозрачная кнопка со светлым значком: читается на
 * любом кадре и почти не заслоняет его. */
static lv_obj_t * round_glyph_button(lv_obj_t * parent, int size, const char * glyph,
                                     lv_event_cb_t cb, intptr_t user) {
    lv_obj_t * btn = lv_obj_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_size(btn, size, size);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_50, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_80, LV_STATE_PRESSED);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, (void *) user);

    lv_obj_t * label = lv_label_create(btn);
    lv_label_set_text(label, glyph);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_set_style_text_font(label, &app_font_22, 0);
    lv_obj_set_style_transform_pivot_x(label, lv_pct(50), 0);
    lv_obj_set_style_transform_pivot_y(label, lv_pct(50), 0);
    lv_obj_remove_flag(label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(label);
    return btn;
}

static lv_obj_t * build_time_label(lv_obj_t * parent) {
    lv_obj_t * label = lv_label_create(parent);
    lv_label_set_text(label, "");
    lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
    lv_obj_set_size(label, TIME_W, TIME_H);
    lv_obj_set_style_text_font(label, &app_font_20, 0);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_set_style_transform_pivot_x(label, TIME_W / 2, 0);
    lv_obj_set_style_transform_pivot_y(label, TIME_H / 2, 0);
    return label;
}

static void build_progress_bar(void) {
    /* Два простых прямоугольника, а не lv_bar: повёрнутый заполняется
     * сверху вниз, чего lv_bar не делает без обратного диапазона. */
    bar = lv_obj_create(controls);
    lv_obj_remove_style_all(bar);
    lv_obj_set_style_radius(bar, BAR_THICK / 2, 0);
    lv_obj_set_style_bg_color(bar, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_30, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);

    bar_fill = lv_obj_create(bar);
    lv_obj_remove_style_all(bar_fill);
    lv_obj_set_style_radius(bar_fill, BAR_THICK / 2, 0);
    lv_obj_set_style_bg_color(bar_fill, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(bar_fill, LV_OPA_COVER, 0);
    lv_obj_set_pos(bar_fill, 0, 0);
    lv_obj_set_size(bar_fill, 0, 0);

    time_at = build_time_label(controls);
    time_total = build_time_label(controls);

    /* Поверх полоски и шире неё; размеры и место — в layout_controls(). */
    bar_touch = lv_obj_create(controls);
    lv_obj_remove_style_all(bar_touch);
    lv_obj_remove_flag(bar_touch, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(bar_touch, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(bar_touch, bar_touch_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(bar_touch, bar_touch_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(bar_touch, bar_touch_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(bar_touch, bar_touch_cb, LV_EVENT_PRESS_LOST, NULL);
}

static void build_play_button(void) {
    btn_play = lv_obj_create(controls);
    lv_obj_remove_style_all(btn_play);
    lv_obj_set_size(btn_play, BTN_BIG, BTN_BIG);
    lv_obj_add_flag(btn_play, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(btn_play, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(btn_play, play_cb, LV_EVENT_CLICKED, NULL);

    /* У btn_play.png и btn_pause.png свой цветной круг 84×84 — тёмная
     * подложка им не нужна. */
    img_play = lv_image_create(btn_play);
    lv_image_set_src(img_play, asset_path("playing_plane/btn_pause.png"));
    lv_obj_remove_flag(img_play, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(img_play);
}

static void build_video_controls(void) {
    controls = lv_obj_create(screen);
    lv_obj_remove_style_all(controls);
    lv_obj_set_pos(controls, 0, 0);
    lv_obj_set_size(controls, panel_w, panel_h);
    lv_obj_remove_flag(controls, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(controls, LV_OBJ_FLAG_CLICKABLE);

    btn_back10 = round_glyph_button(controls, BTN_SIZE, "-10", seek_cb, -SEEK_STEP_S);
    img_back10 = lv_obj_get_child(btn_back10, 0);
    build_play_button();
    btn_fwd10 = round_glyph_button(controls, BTN_SIZE, "+10", seek_cb, SEEK_STEP_S);
    img_fwd10 = lv_obj_get_child(btn_fwd10, 0);
    btn_close = round_glyph_button(controls, BTN_SIZE, "X", close_cb, 0);
    img_close = lv_obj_get_child(btn_close, 0);

    build_progress_bar();
}

static void build_video_layer(void) {
    picture = lv_image_create(screen);
    lv_obj_set_pos(picture, 0, 0);
    lv_obj_set_size(picture, panel_w, panel_h);
    lv_obj_add_flag(picture, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(picture, LV_OBJ_FLAG_CLICKABLE);

    /* Строка субтитров над картинкой и под всем остальным. */
    subs_label = lv_label_create(screen);
    lv_obj_set_pos(subs_label, 0, 0);
    lv_label_set_long_mode(subs_label, LV_LABEL_LONG_WRAP);
    lv_label_set_text(subs_label, "");
    lv_obj_set_style_text_align(subs_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(subs_label, &app_font_22, 0);
    lv_obj_set_style_text_color(subs_label, lv_color_white(), 0);
    /* Тёмная подложка: белые буквы на белой рубашке иначе не прочесть. */
    lv_obj_set_style_bg_color(subs_label, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(subs_label, LV_OPA_60, 0);
    lv_obj_set_style_radius(subs_label, 8, 0);
    lv_obj_set_style_pad_hor(subs_label, 12, 0);
    lv_obj_set_style_pad_ver(subs_label, 6, 0);
    lv_obj_set_style_max_height(subs_label, SUBS_MAX_H, 0);
    lv_obj_set_style_transform_pivot_x(subs_label, lv_pct(50), 0);
    lv_obj_set_style_transform_pivot_y(subs_label, lv_pct(50), 0);
    lv_obj_add_flag(subs_label, LV_OBJ_FLAG_HIDDEN);

    /* Что говорится, пока файл открывается, и если он не открылся. */
    veil_label = lv_label_create(screen);
    lv_label_set_text(veil_label, "");
    lv_label_set_long_mode(veil_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(veil_label, panel_w - 64);
    lv_obj_set_style_text_align(veil_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(veil_label, &app_font_20, 0);
    lv_obj_set_style_text_color(veil_label, lv_color_make(170, 170, 175), 0);
    lv_obj_align(veil_label, LV_ALIGN_CENTER, 0, -BTN_BIG);

    /* Вся панель ловит нажатие, которое показывает и прячет управление. */
    build_shade_layer();
}

/* ---- тик ---- */

static void show_message(const char * key) {
    lv_label_set_text(veil_label, TR(key));
    lv_obj_remove_flag(veil_label, LV_OBJ_FLAG_HIDDEN);
}

/* Ключ ошибки ядра — в понятную фразу, которую можно перевести. */
static const char * error_message_key(const char * key) {
    if (key && strcmp(key, "video_no_memory") == 0) return "Not enough memory to play this video.";
    if (key && strcmp(key, "video_not_supported") == 0) return "This video format is not supported.";
    if (key && strcmp(key, "video_too_large") == 0) return "This video is too large to play.";
    return "Could not open this video.";
}

/* Картинка появляется, как только видео выделило буфер: держим дескриптор
 * до конца показа, он указывает прямо в буфер видео. */
static void ensure_picture_dsc(void) {
    const uint16_t * pixels = video_screen();
    if (!pixels || picture_dsc.data) return;
    memset(&picture_dsc, 0, sizeof(picture_dsc));
    picture_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    picture_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    picture_dsc.header.w = (uint32_t) panel_w;
    picture_dsc.header.h = (uint32_t) panel_h;
    picture_dsc.header.stride = (uint32_t) panel_w * 2;
    picture_dsc.data_size = (uint32_t) panel_w * (uint32_t) panel_h * 2;
    picture_dsc.data = (const uint8_t *) pixels;
    lv_image_set_src(picture, &picture_dsc);
    lv_obj_remove_flag(picture, LV_OBJ_FLAG_HIDDEN);
}

/* Файл не открылся: сказать почему и ждать — выход по кнопке закрытия. */
static void poll_failed(void) {
    if (failure_shown) return;
    failure_shown = true;
    show_message(error_message_key(video_error()));
    hold_screen();
    controls_show();
}

/* Экран выключили во время показа: никто не смотрит, а декодирование в
 * темноте только тратит батарею. */
static void poll_screen_off(void) {
    if (!video_running() || video_paused()) return;
    video_set_paused(true);
    hold_screen();
    controls_show();
}

static void poll_controls(void) {
    if (!controls_visible()) return;
    uint32_t now = lv_tick_get();
    if (!video_paused() && now - controls_shown_ms > CONTROLS_SHOWN_MS)
        controls_hide();
    else if (now - progress_ms > PROGRESS_MS)
        refresh_progress();
}

static void poll_cb(lv_timer_t * timer) {
    (void) timer;
    if (leaving) return;
    if (video_failed()) {
        poll_failed();
        return;
    }
    if (!backlight_screen_is_on()) {
        poll_screen_off();
        return;
    }
    ensure_picture_dsc();
    subs_update();
    if (video_present(NULL)) {
        lv_obj_add_flag(veil_label, LV_OBJ_FLAG_HIDDEN);
        lv_obj_invalidate(picture);
    }
    if (laid_out && video_turned() != laid_out_turned) layout_controls(video_turned());
    if (video_ended()) {
        close_cb(NULL);
        return;
    }
    poll_controls();
}

/* ---- вход и выход ---- */

static void screen_loaded_cb(lv_event_t * e) {
    (void) e;
    leaving = false;
    failure_shown = false;
    laid_out = false;
    bar_dragging = false;
    controls_hide();
    show_message("Opening video...");
    if (pending_path[0]) {
        int64_t at = videoresume_get(pending_path);
        snprintf(playing_path, sizeof(playing_path), "%s", pending_path);
        subs_open(pending_path);
        video_start(pending_path, at > RESUME_BACK_MS ? at - RESUME_BACK_MS : 0);
        pending_path[0] = '\0';
    }
    on_screen = true;
    hold_screen();
    lv_timer_resume(poll_timer);
    lv_timer_ready(poll_timer);
}

/* Запоминает, где оставлен фильм. Досмотренный или оставленный почти у
 * начала либо у конца — забывается. */
static void save_resume_position(void) {
    if (!playing_path[0] || video_failed()) return;
    int64_t at = video_position_ms();
    int64_t total = video_duration_ms();
    int64_t tail = total / 20 > RESUME_END_MIN_MS ? total / 20 : RESUME_END_MIN_MS;
    bool part_way = !video_ended() && at >= RESUME_MIN_MS && (total <= 0 || at < total - tail);
    videoresume_set(playing_path, part_way ? at : 0);
}

static void screen_unloaded_cb(lv_event_t * e) {
    (void) e;
    if (poll_timer) lv_timer_pause(poll_timer);
    /* Картинка отпускает пиксели ДО того, как video_stop() их освободит:
     * LVGL перерисовывает когда захочет, а дескриптор на freed-память —
     * это падение в другом месте через полсекунды. */
    if (picture) {
        lv_image_set_src(picture, NULL);
        lv_obj_add_flag(picture, LV_OBJ_FLAG_HIDDEN);
    }
    if (picture_dsc.data) lv_image_cache_drop(&picture_dsc);
    picture_dsc.data = NULL;
    subs_close();

    on_screen = false;
    save_resume_position();
    playing_path[0] = '\0';

    video_stop();
    gui_video_keep_screen_on(false);
    controls_hide();
    bar_dragging = false;
}

void gui_video_play_open(const char * path) {
    if (!path || !path[0] || !screen) return;
    snprintf(pending_path, sizeof(pending_path), "%s", path);
    nav_push(screen);
}

bool gui_video_play_key(button_mapping_action_t action) {
    if (!on_screen || leaving) return false;
    /* Забираем кнопку даже когда делать нечего: иначе она провалится в
     * музыкальный плеер и запустит песню под фильмом. */
    if (video_failed() || !video_running()) return true;
    switch (action) {
        case BUTTON_MAPPING_ACTION_PLAY_PAUSE:
            play_cb(NULL);
            break;
        case BUTTON_MAPPING_ACTION_NEXT:
        case BUTTON_MAPPING_ACTION_SEEK_FORWARD:
            video_seek_relative(SEEK_STEP_S);
            controls_show();
            break;
        case BUTTON_MAPPING_ACTION_PREVIOUS:
        case BUTTON_MAPPING_ACTION_SEEK_BACKWARD:
            video_seek_relative(-SEEK_STEP_S);
            controls_show();
            break;
        default:
            return false;
    }
    return true;
}

void gui_video_play_init(void) {
    if (screen) return;
    videoresume_set_root(APP_SD_ROOT);
    lv_display_t * display = lv_display_get_default();
    int32_t w = display ? lv_display_get_horizontal_resolution(display) : 0;
    int32_t h = display ? lv_display_get_vertical_resolution(display) : 0;
    panel_w = w > 0 ? (int) w : 480;
    panel_h = h > 0 ? (int) h : 800;
    video_set_output(panel_w, panel_h);

    screen = lv_obj_create(NULL);
    lv_obj_add_style(screen, &style_theme_screen_bg, 0);
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(screen, 0, 0);
    lv_obj_set_style_pad_all(screen, 0, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    build_video_layer();
    build_video_controls();
    lv_obj_add_flag(controls, LV_OBJ_FLAG_HIDDEN);

    poll_timer = lv_timer_create(poll_cb, POLL_MS, NULL);
    lv_timer_pause(poll_timer);

    lv_obj_add_event_cb(screen, screen_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
    lv_obj_add_event_cb(screen, screen_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
}

void gui_video_play_teardown(void) {
    if (poll_timer) {
        lv_timer_delete(poll_timer);
        poll_timer = NULL;
    }
    if (picture) lv_image_set_src(picture, NULL);
    if (picture_dsc.data) lv_image_cache_drop(&picture_dsc);
    picture_dsc.data = NULL;
    subtitles_unload();
    subs_have = false;
    subs_cue = -1;
    subs_layout = 0;
    on_screen = false;
    leaving = false;
    failure_shown = false;
    laid_out = false;
    bar_dragging = false;
    playing_path[0] = '\0';
    pending_path[0] = '\0';
    video_stop();
    gui_video_keep_screen_on(false);

    picture = NULL;
    veil_label = NULL;
    subs_label = NULL;
    controls = NULL;
    btn_close = btn_play = btn_back10 = btn_fwd10 = NULL;
    img_close = img_play = img_back10 = img_fwd10 = NULL;
    bar = bar_fill = NULL;
    bar_touch = NULL;
    time_at = time_total = NULL;
    ui_delete(&screen);
}

lv_obj_t * gui_video_play_get_screen(void) {
    return screen;
}
