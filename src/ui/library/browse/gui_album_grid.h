#pragma once
/* Сетка альбомов 3×N: квадратная обложка и название под ней в две строки. */
#include <stdbool.h>
#include <stdint.h>
#include <lvgl/lvgl.h>

typedef void (*gui_album_grid_index_cb_t)(int index);
typedef void (*gui_album_grid_press_cb_t)(int index, bool pressed);

/* Строит виртуализированный виджет сетки как дочерний к parent. proxy_list (скрытый список
 * альбомов, привязанный к library_thumbnails) используется для запроса обложек. Колбэки
 * получают логический номер строки (с учётом заголовков секций рейтинга). */
lv_obj_t * gui_album_grid_create(lv_obj_t * parent, lv_obj_t * proxy_list,
                                 gui_album_grid_index_cb_t on_click,
                                 gui_album_grid_index_cb_t on_long_press,
                                 gui_album_grid_press_cb_t on_press);
void gui_album_grid_set_visible(lv_obj_t * grid, bool visible);
void gui_album_grid_rearm(lv_obj_t * grid);
void gui_album_grid_scroll_to_top(lv_obj_t * grid);
void gui_album_grid_poll(lv_obj_t * grid, bool visible);
void gui_album_grid_dispatch_ready(void);
/* Идёт фоновая загрузка страницы сетки (для учёта фоновых работ). */
bool gui_album_grid_busy(void);
/* Рисует глиф кнопки-переключателя вида: сетка (2×2) или список (3 полосы). */
void gui_album_grid_build_glyph(lv_obj_t * button, bool show_grid_glyph);
