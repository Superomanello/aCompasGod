#ifndef GUI_VIDEO_PLAY_H
#define GUI_VIDEO_PLAY_H

#include <stdbool.h>
#include "lvgl/lvgl.h"
#include "../../hardware/input/button_mapping.h"

/* Экран просмотра видео: картинка на весь дисплей, органы управления
 * поверх неё (появляются по нажатию и скрываются сами во время показа),
 * субтитры из файла рядом с фильмом. */

void gui_video_play_init(void);
/* Останавливает показ, удаляет экран и таймер; для мягкой перезагрузки. */
void gui_video_play_teardown(void);
lv_obj_t * gui_video_play_get_screen(void);
/* Открывает фильм `path` и переходит на экран просмотра. */
void gui_video_play_open(const char * path);
/* Кнопки плеера на корпусе: true — нажатие забрал видеоплеер, иначе оно
 * идёт обычному музыкальному плееру. */
bool gui_video_play_key(button_mapping_action_t action);

#endif /* GUI_VIDEO_PLAY_H */
