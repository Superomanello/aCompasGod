#include "../../../core/persistence/settings.h"
#include "../../../core/persistence/storage_paths.h"
#include "../../../library/browser/files/file_browser.h"
#include "../../../library/browser/paths/library_paths.h"
#include "../../shell/gui_navigation.h"
#include "../../text/rendering/gui_text_input.h"
#include "gui_zvuk_internal.h"

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static lv_obj_t * settings_screen;
static lv_obj_t * settings_list;
static lv_obj_t * quality_options[3];
static lv_obj_t * token_row;
static lv_obj_t * show_format_row;
static gui_popup_t zvuk_help_popup;
static gui_popup_t zvuk_info_popup;
static lv_obj_t * token_picker_screen;
static file_browser_t * token_picker_browser;

static const char zvuk_help_text[] =
    "Токен — это строка из личного кабинета zvuk.com, которая открывает доступ к каталогу и потокам.\n\n"
    "1. Войдите на zvuk.com в браузере и откройте инструменты разработчика (F12).\n"
    "2. Найдите в запросах к /api/v1/graphql заголовок X-Auth-Token — это и есть токен.\n"
    "3. Вставьте его здесь, выберите .txt-файл с токеном на карте памяти или сохраните файл Zvuk/token.txt.\n\n"
    "Файл на карте памяти важнее токена, сохранённого в настройках. Токен хранится только на устройстве.";

static const char zvuk_info_text[] =
    "Звук в aCompasGod\n\n"
    "Встроенный клиент zvuk.com: поиск, избранное, альбомы и исполнители, плейлисты, подборки, "
    "«Сила Звука», книги и подкасты.\n\n"
    "Потоки FLAC и MP3, скачивание треков в Zvuk/downloads по папкам исполнителя и альбома.\n\n"
    "Неофициальный клиент для личного использования.";

/* ---- вспомогательное ---- */

static void help_close_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) gui_popup_hide(&zvuk_help_popup);
}

static void info_close_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) gui_popup_hide(&zvuk_info_popup);
}

static void token_row_update(void) {
    if (!token_row) return;
    char label[96];
    if (zvuk_token_file_present()) snprintf(label, sizeof(label), "Токен: задан (Zvuk/token.txt)");
    else if (current_settings.zvuk_token[0]) snprintf(label, sizeof(label), "Токен: задан");
    else snprintf(label, sizeof(label), "Токен: не задан");
    lv_obj_t * text = lv_obj_get_child(token_row, 0);
    if (text) lv_label_set_text(text, label);
}

static void settings_refresh(void) {
    token_row_update();
    for (int i = 0; i < 3; i++) {
        if (quality_options[i])
            gui_pill_option_row_set_selected(quality_options[i], current_settings.zvuk_quality == i);
    }
    if (show_format_row)
        gui_pill_toggle_row_set_checked(show_format_row, current_settings.zvuk_show_format);
}

/* ---- обработчики строк ---- */

static void quality_option_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    int quality = (int) (intptr_t) lv_event_get_user_data(e);
    if (quality < 0 || quality > 2) return;
    current_settings.zvuk_quality = quality;
    settings_save_async(&current_settings);
    for (int i = 0; i < 3; i++) {
        if (quality_options[i])
            gui_pill_option_row_set_selected(quality_options[i], i == quality);
    }
}

static void show_format_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    current_settings.zvuk_show_format = !current_settings.zvuk_show_format;
    settings_save_async(&current_settings);
    gui_pill_toggle_row_set_checked(lv_event_get_current_target(e), current_settings.zvuk_show_format);
}

static char *trim_token_in_place(char *s) {
    while (*s && isspace((unsigned char) *s)) s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char) s[n - 1])) s[--n] = '\0';
    return s;
}

static bool token_valid(const char *token) {
    size_t n = strlen(token);
    if (n < 8 || n >= sizeof(current_settings.zvuk_token)) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char) token[i];
        if (c <= 0x20 || c >= 0x7F) return false;
    }
    return true;
}

/* Токен всегда сохраняем и в Zvuk/token.txt: файл важнее настроек, поэтому
 * иначе старый файл на карте перекрывал бы только что выбранный токен. */
static bool token_write_file(const char *token) {
    char dir[512];
    snprintf(dir, sizeof(dir), "%s", storage_sd_path("Zvuk"));
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) return false;
    char path[512];
    snprintf(path, sizeof(path), "%s", storage_sd_path("Zvuk/token.txt"));
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fputs(token, f) >= 0 && fputc('\n', f) != EOF;
    if (fclose(f) != 0) ok = false;
    return ok;
}

static bool token_save(const char *token) {
    if (!token_write_file(token) && zvuk_token_file_present()) {
        show_error_toast("Не удалось записать Zvuk/token.txt");
        return false;
    }
    snprintf(current_settings.zvuk_token, sizeof(current_settings.zvuk_token), "%s", token);
    settings_save_async(&current_settings);
    token_row_update();
    return true;
}

static bool token_read_from_file(const char *path, char *out, size_t out_size) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char buf[ZVUK_TOKEN_MAX * 2];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    char *tok = trim_token_in_place(buf);
    if (!token_valid(tok) || strlen(tok) >= out_size) return false;
    snprintf(out, out_size, "%s", tok);
    return true;
}

static void token_prompt_done(const char * text, void * user_data) {
    (void) user_data;
    if (!text) return;
    char token[sizeof(current_settings.zvuk_token)];
    snprintf(token, sizeof(token), "%s", text);
    char *clean = trim_token_in_place(token);
    if (!*clean) return;
    if (!token_valid(clean)) {
        show_error_toast("Неверный формат токена");
        return;
    }
    if (token_save(clean)) show_info_toast("Токен сохранён");
}

static void token_row_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    show_text_entry("Токен Звука", "", true, false, token_prompt_done, NULL);
}

/* ---- выбор файла с токеном на карте памяти ---- */

static void token_picker_back_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (!token_picker_browser || !file_browser_go_up_for_screen(token_picker_screen)) nav_pop();
}

static void token_picker_file_cb(const char *path) {
    if (!path || !*path) return;
    char token[sizeof(current_settings.zvuk_token)];
    if (!token_read_from_file(path, token, sizeof(token))) {
        show_error_toast("В файле нет корректного токена");
        return;
    }
    if (!token_save(token)) return;
    show_info_toast("Токен загружен из файла");
    nav_pop();
}

static bool token_picker_build(void) {
    if (token_picker_screen) return true;
    lv_obj_t *scr = lv_obj_create(NULL);
    if (!scr) return false;
    lv_obj_add_style(scr, &style_theme_screen_bg, 0);
    build_screen_header(scr, "Звук: файл токена", token_picker_back_cb, NULL, NULL);
    file_browser_options_t options = { .on_pick_file = token_picker_file_cb };
    token_picker_browser = file_browser_create(scr, MUSIC_ROOT_DIR, &options);
    if (!token_picker_browser) {
        lv_obj_delete(scr);
        return false;
    }
    finalize_screen_navigation(scr);
    token_picker_screen = scr;
    return true;
}

static void token_file_row_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (!token_picker_build() || !file_browser_open_dir(token_picker_browser, MUSIC_ROOT_DIR)) {
        show_error_toast("Не удалось открыть карту памяти");
        return;
    }
    nav_push(token_picker_screen);
}

static void test_token_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    zvuk_job_request_t req = {0};
    req.kind = ZVUK_JOB_TEST_TOKEN;
    zvuk_job_start(&req);
}

static void help_row_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED && zvuk_help_popup.popup)
        gui_popup_show(&zvuk_help_popup);
}

static void info_row_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED && zvuk_info_popup.popup)
        gui_popup_show(&zvuk_info_popup);
}

/* ---- сборка и удаление экранов ---- */

static void settings_build_popups(void) {
    lv_obj_t * body = build_text_popup(&zvuk_help_popup, "Как получить токен", zvuk_help_text,
                                       help_close_cb, NULL);
    if (body && zvuk_help_popup.popup) {
        lv_obj_set_style_text_align(body, LV_TEXT_ALIGN_LEFT, 0);
        add_popup_action_row(zvuk_help_popup.popup, "Понятно", accent_lv_color(), help_close_cb, NULL);
        popup_body_fit_content(zvuk_help_popup.popup, body);
    }
    body = build_text_popup(&zvuk_info_popup, "О программе", zvuk_info_text, info_close_cb, NULL);
    if (body && zvuk_info_popup.popup) {
        lv_obj_set_style_text_align(body, LV_TEXT_ALIGN_LEFT, 0);
        add_popup_action_row(zvuk_info_popup.popup, "Понятно", accent_lv_color(), info_close_cb, NULL);
        popup_body_fit_content(zvuk_info_popup.popup, body);
    }
}

static void settings_build_screen(void) {
    lv_obj_t * title = NULL;
    settings_screen = build_subsonic_list_screen("Звук: настройки", &title, &settings_list);
    (void) title;
    if (!settings_screen || !settings_list) return;
    add_section_header(settings_list, "Качество звука");
    for (int i = 0; i < 3; i++) {
        quality_options[i] = add_pill_option_row(settings_list, zvuk_quality_option_label(i),
                                                 current_settings.zvuk_quality == i,
                                                 quality_option_cb, (void *) (intptr_t) i);
    }
    add_wrapped_section_header(settings_list,
        "FLAC включается, когда сервис отдаёт его для трека; иначе плеер сам перейдёт на MP3.");
    show_format_row = add_pill_toggle_row(settings_list, "Показывать формат в списках",
                                          current_settings.zvuk_show_format, show_format_cb);
    add_section_header(settings_list, "Аккаунт");
    token_row = add_pill_chevron_row(settings_list, "Токен: не задан", token_row_cb);
    token_row_update();
    add_pill_chevron_row(settings_list, "Выбрать файл с токеном", token_file_row_cb);
    add_wrapped_section_header(settings_list,
        "Токен можно ввести вручную, выбрать .txt-файл на карте памяти или положить его в Zvuk/token.txt — файл важнее сохранённого.");
    add_pill_chevron_row(settings_list, "Проверить токен", test_token_cb);
    add_section_header(settings_list, "Справка");
    add_pill_chevron_row(settings_list, "Как получить токен", help_row_cb);
    add_pill_chevron_row(settings_list, "О программе", info_row_cb);
}

void gui_zvuk_settings_build(void) {
    memset(quality_options, 0, sizeof(quality_options));
    token_row = NULL;
    show_format_row = NULL;
    settings_build_screen();
    settings_build_popups();
}

void gui_zvuk_settings_delete(void) {
    if (token_picker_screen) gui_navigation_remove_screen_instances(&token_picker_screen, 1);
    ui_delete(&token_picker_screen);
    token_picker_browser = NULL;
    ui_delete(&settings_screen);
    settings_list = NULL;
    memset(quality_options, 0, sizeof(quality_options));
    token_row = NULL;
    show_format_row = NULL;
    gui_popup_teardown(&zvuk_help_popup);
    gui_popup_teardown(&zvuk_info_popup);
}

void gui_zvuk_settings_open_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (!settings_screen) return;
    settings_refresh();
    nav_push(settings_screen);
}

bool zvuk_settings_commit(zvuk_job_result_t * res) {
    if (!res || res->kind != ZVUK_JOB_TEST_TOKEN) return false;
    if (zvuk_token_file_present())
        show_info_toast_for("Токен работает. Файл найден: он важнее сохранённого токена", 3200);
    else
        show_info_toast_for("Токен работает. Файла нет: Zvuk/token.txt", 3200);
    return true;
}
