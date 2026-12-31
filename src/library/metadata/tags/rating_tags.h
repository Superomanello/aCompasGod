#ifndef RATING_TAGS_H
#define RATING_TAGS_H

#include <stdbool.h>

/* Результат записи оценки в метаданные файла. */
typedef enum {
    RATING_TAGS_UNCHANGED = 0,
    RATING_TAGS_CHANGED,
    RATING_TAGS_UNSUPPORTED,
    RATING_TAGS_ERROR
} rating_tags_result_t;

/* Односторонняя запись оценки альбома (0..5 звёзд) в теги файла:
 * FMPS_RATING для Vorbis/FLAC/APE/MP4, TXXX FMPS_RATING и POPM для ID3.
 * 0 звёзд удаляет тег оценки. Обратного чтения в библиотеку нет. */
rating_tags_result_t rating_tags_write_file(const char * path, int stars);

#endif
