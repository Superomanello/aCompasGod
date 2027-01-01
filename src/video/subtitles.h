#ifndef SUBTITLES_H
#define SUBTITLES_H

#include <stdbool.h>
#include <stdint.h>

/* Внешние субтитры SubRip рядом с фильмом: "Film.srt" или первый по
 * алфавиту "Film.*.srt". Текст отдаётся в UTF-8, строки разделены '\n',
 * разметка (<i>, <font ...>, {\an8}) удалена. Не-UTF-8 файл считается
 * Windows-1252 и перекодируется. Всё работает в потоке интерфейса. */

/* Читает субтитры к `film_path`, забывая прочитанные ранее. false — их нет. */
bool subtitles_load(const char *film_path);

/* Забыть субтитры. */
void subtitles_unload(void);

/* Номер реплики на `position_ms` с нуля или -1, если её нет. */
int subtitles_cue_at(int64_t position_ms);

/* Текст реплики; действителен до subtitles_load()/subtitles_unload(). */
const char *subtitles_text(int cue);

#endif /* SUBTITLES_H */
