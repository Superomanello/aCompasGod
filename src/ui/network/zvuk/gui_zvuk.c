#include "../../application/gui.h"
#include "../../assets/assets.h"
#include "../../home/launcher_layout.h"
#include "../../shell/gui_navigation.h"
#include "gui_zvuk_internal.h"
#include "../../../library/remote/zvuk/zvuk_resolve.h"
#include "../../../network/wifi/wifi_status.h"
#include <stdio.h>
#include <string.h>

static lv_obj_t * zvuk_menu_screen;

/* ---- обработчики главного меню Звука ---- */

static void zvuk_menu_search_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) zvuk_views_open_search_prompt();
}

static void zvuk_menu_favorites_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) zvuk_views_open_favorites_menu();
}

static void zvuk_menu_playlists_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) zvuk_views_start_my_playlists();
}

static void zvuk_menu_editorial_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) zvuk_views_start_editorial();
}

static void zvuk_menu_power_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) zvuk_views_start_power();
}

static lv_obj_t * build_zvuk_menu(void) {
    /* Иконки — из существующего набора темы; «Поиск» использует navigation/search.png. */
    const icon_grid_item_t items[] = {
        { "navigation/search.png", NULL, "Поиск", zvuk_menu_search_cb, NULL },
        { "submenu/favorites.png", NULL, "Избранное", zvuk_menu_favorites_cb, NULL },
        { "submenu/playlists.png", NULL, "Мои плейлисты", zvuk_menu_playlists_cb, NULL },
        { "submenu/albums.png", NULL, "Подборки", zvuk_menu_editorial_cb, NULL },
        { row_icon_or("submenu/genres.png", "submenu/all_songs.png"), NULL, "Сила Звука", zvuk_menu_power_cb, NULL },
        { row_icon_or("sub_back/set.png", "settings/music.png"), NULL, "Настройки", gui_zvuk_settings_open_cb, NULL },
    };
    lv_obj_t * scr = build_category_menu_screen("Звук", generic_back_cb, items,
                                                (int) (sizeof(items) / sizeof(items[0])),
                                                &launcher_layout_config.music);
    if (!scr) return NULL;
    build_top_right_icon_button(scr, asset_path("settings/playback.png"), gui_zvuk_settings_open_cb);
    finalize_screen_navigation(scr);
    return scr;
}

void zvuk_tile_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (zvuk_menu_screen) nav_push(zvuk_menu_screen);
}

void gui_zvuk_init(void) {
    zvuk_jobs_init();
    zvuk_views_init();
    gui_zvuk_settings_build();
    zvuk_menu_screen = build_zvuk_menu();
}

void gui_zvuk_teardown(void) {
    zvuk_jobs_teardown();
    zvuk_download_join();
    zvuk_actions_teardown();
    gui_zvuk_settings_delete();
    zvuk_views_teardown();
    ui_delete(&zvuk_menu_screen);
    zvuk_resolve_shutdown();
}

void gui_zvuk_menu_refresh(void) {
    if (!zvuk_menu_screen) return;
    lv_obj_t * old = zvuk_menu_screen;
    lv_obj_t * fresh = build_zvuk_menu();
    if (!fresh) return;
    zvuk_menu_screen = fresh;
    gui_navigation_replace_screen(old, fresh);
    lv_obj_delete(old);
}

/* ---- Wi-Fi, занятость и отмена ---- */

bool zvuk_wifi_guard(void) {
    int level;
    if (wifi_get_status(&level)) return true;
    show_error_toast("Нет подключения к Wi-Fi");
    return false;
}

void zvuk_dismiss_busy(int depth_before, gui_busy_handle_t token) {
    /* Результат мог открыть экран поверх busy — тогда убираем busy из стека. */
    if (gui_navigation_get_depth() > depth_before) nav_remove_stack_slot(depth_before - 1);
    else gui_busy_hide(token);
}

bool gui_zvuk_has_background_work(void) {
    return zvuk_jobs_busy() || zvuk_download_active();
}

void gui_zvuk_handle_wifi_disabled(void) {
    /* Отмена не блокирует GUI: воркеры доигрывают в фоне и будут убраны в poll. */
    zvuk_jobs_cancel();
    zvuk_download_cancel();
}

void gui_zvuk_cancel_background_work(void) {
    gui_zvuk_handle_wifi_disabled();
    zvuk_jobs_join();
    zvuk_download_join();
}

void gui_zvuk_refresh_now_playing(void) {
    zvuk_views_refresh_now_playing();
}
