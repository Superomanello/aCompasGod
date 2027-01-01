#ifndef GUI_VIDEO_LIST_H
#define GUI_VIDEO_LIST_H

#include "lvgl/lvgl.h"

/* Список фильмов в папке Video на карте памяти. Экран строится один раз
 * при запуске интерфейса, а содержимое папки перечитывается при каждом
 * показе. */

void gui_video_list_init(void);
/* Удаляет экран списка; вызывается при мягкой перезагрузке интерфейса. */
void gui_video_list_teardown(void);
lv_obj_t * gui_video_list_get_screen(void);
/* Пункт «Видео» в меню «Ещё». */
void gui_video_list_open(lv_event_t * e);

#endif /* GUI_VIDEO_LIST_H */
