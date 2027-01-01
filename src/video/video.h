#ifndef VIDEO_H
#define VIDEO_H

#include <stdbool.h>
#include <stdint.h>

/* Воспроизведение видео: поток-декодер читает файл, декодирует звук и
 * кадры в YUV 4:2:0, а интерфейс показывает готовую картинку RGB565.
 * Поддерживаются H.264/MPEG-4/MPEG-2/MPEG-1 и AAC/MP3/MP2/AC3/PCM в
 * контейнерах MP4/M4V/MKV/AVI/MOV/MPG; картинка не масштабируется, а
 * широкий кадр поворачивается на четверть оборота. */

/* Размер выходного изображения (панель). Вызывается до первого video_start(). */
void video_set_output(int width, int height);

/* Запускает `path` с позиции `start_ms` (попадание на ближайший ключевой
 * кадр). false — если поток не стартовал; ошибка открытия файла приходит
 * позже через video_failed(). Останавливает музыку: у вывода один писатель. */
bool video_start(const char *path, int64_t start_ms);

/* Останавливает поток и освобождает всё. Возвращается после завершения
 * потока; вызывающий должен сначала отпустить video_screen(). */
void video_stop(void);

bool video_running(void);

/* Файл не воспроизвёлся; video_error() возвращает ключ причины. */
bool video_failed(void);
const char *video_error(void);

/* Последний кадр показан и звук закончился. */
bool video_ended(void);

void video_set_paused(bool paused);
bool video_paused(void);

/* Перемещение на `seconds` в любую сторону с попаданием на ключевой кадр. */
void video_seek_relative(int seconds);

/* Перемещение на `ms` от начала файла. */
void video_seek_to(int64_t ms);

/* Текущая позиция и длительность в миллисекундах; 0, если неизвестно. */
int64_t video_position_ms(void);
int64_t video_duration_ms(void);

/* Изображение размером video_set_output() в RGB565; NULL, пока файл не открыт.
 * Меняется только внутри video_present()/video_repaint(). */
const uint16_t *video_screen(void);

/* Конвертирует кадр, которому пора на экран. true — кадр был и его надо
 * показать. Только из потока интерфейса. `into` — NULL для video_screen()
 * или свой буфер того же размера; пишется только картинка, фон чёрный у
 * вызывающего. */
bool video_present(uint16_t *into);

/* Повторно рисует последний показанный кадр в `into` или в буфер видео. */
bool video_repaint(uint16_t *into);

/* Картинка показана повёрнутой на четверть оборота (шире, чем выше). */
bool video_turned(void);

/* Где на панели находится картинка (x, y, w, h). false — кадра ещё нет. */
bool video_picture_area(int *x, int *y, int *w, int *h);

/* Имя оканчивается расширением, которое плеер открывает как видео. */
bool video_is_video_file(const char *name);

#endif /* VIDEO_H */
