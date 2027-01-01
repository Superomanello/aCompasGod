#ifndef VIDEORESUME_H
#define VIDEORESUME_H

#include <stdint.h>

/* Позиция каждого фильма для продолжения просмотра. Один текстовый файл
 * на карте: <root>/.local/video-resume.txt, строка на фильм — миллисекунды,
 * пробел и имя файла без пути. Новые сверху, хранится не больше
 * VIDEORESUME_MAX записей. */

#define VIDEORESUME_MAX 100

/* Корень карты. Если не задан, позиции не запоминаются. */
void videoresume_set_root(const char *sd_root);

/* Позиция `path` или 0, если её нет/фильм досмотрен. */
int64_t videoresume_get(const char *path);

/* Запомнить `position_ms` для `path`; 0 забывает запись. Пишет файл. */
void videoresume_set(const char *path, int64_t position_ms);

#endif /* VIDEORESUME_H */
