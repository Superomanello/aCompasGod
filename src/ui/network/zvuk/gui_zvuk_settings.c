#include "../../../core/persistence/settings.h"
#include "../../shell/gui_navigation.h"
#include "../../text/rendering/gui_text_input.h"
#include "gui_zvuk_internal.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static lv_obj_t * settings_screen;
static lv_obj_t * settings_list;
static lv_obj_t * quality_options[3];
static lv_obj_t * token_row;
static lv_obj_t * show_format_row;
static gui_popup_t zvuk_help_popup;
static gui_popup_t zvuk_info_popup;

static const char zvuk_help_text[] =
    "Токен — это строка из личного кабинета zvuk.com, которая открывает доступ к каталогу и потокам.\n\n"
    "1. Войдите на zvuk.com в браузере и откройте инструменты разработчика (F12).\n"
    "2. Найдите в запросах к /api/v1/graphql заголовок X-Auth-Token — это и есть токен.\n"
    "3. Вставьте его здесь или сохраните файл Zvuk/token.txt на карте памяти (путь SD/Zvuk/token.txt).\n\n"
    "Файл на карте памяти важнее токена, сохранённого в настройках. Токен хранится только на устройстве.";

static const char zvuk_info_text[] =
    "Звук в CompásOS\n\n"
    "Встроенный клиент zvuk.com: поиск, избранное, альбомы и исполнители, плейлисты, подборки, "
    "«Сила Звука», книги и подкасты.\n\n"
    "Потоки FLAC и MP3, скачивание треков в Zvuk/downloads на карте памяти.\n\n"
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

static void token_prompt_done(const char * text, void * user_data) {
    (void) user_data;
    if (!text) return;
    while (*text == ' ' || *text == '\t' || *text == '\n' || *text == '\r') text++;
    char token[sizeof(current_settings.zvuk_token)];
    snprintf(token, sizeof(token), "%s", text);
    size_t n = strlen(token);
    while (n > 0 && (token[n - 1] == ' ' || token[n - 1] == '\t' ||
                     token[n - 1] == '\n' || token[n - 1] == '\r'))
        token[--n] = '\0';
    if (n == 0) return;
    if (n < 8 || n >= sizeof(token)) {
        show_error_toast("Неверный формат токена");
        return;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char) token[i];
        if (c <= 0x20 || c >= 0x7F) {
            show_error_toast("Неверный формат токена");
            return;
        }
    }
    snprintf(current_settings.zvuk_token, sizeof(current_settings.zvuk_token), "%s", token);
    settings_save_async(&current_settings);
    token_row_update();
    show_info_toast("Токен сохранён");
}

static void token_row_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    show_text_entry("Токен Звука", "", true, false, token_prompt_done, NULL);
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
    add_wrapped_section_header(settings_list,
        "Токен можно не вводить, а положить файлом Zvuk/token.txt на карту памяти — он важнее сохранённого.");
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
