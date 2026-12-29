#pragma once

#include <stdbool.h>
#include "lvgl/lvgl.h"

/* Встроенный клиент Звука (zvuk.com). Точка входа — плитка в «Стриминге». */
void gui_zvuk_init(void);
/* Удаляет все экраны и данные Звука (перезагрузка интерфейса). */
void gui_zvuk_teardown(void);
void gui_zvuk_menu_refresh(void);

void zvuk_tile_cb(lv_event_t * e);

/* Опрос фоновых операций (каталог и скачивание). */
void poll_zvuk_busy(void);
void poll_zvuk_download(void);

bool gui_zvuk_has_background_work(void);
void gui_zvuk_handle_wifi_disabled(void);
void gui_zvuk_cancel_background_work(void);

/* Переносит метку играющего трека в списках Звука. */
void gui_zvuk_refresh_now_playing(void);
