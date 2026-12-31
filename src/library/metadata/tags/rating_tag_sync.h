#ifndef RATING_TAG_SYNC_H
#define RATING_TAG_SYNC_H

#include <stdbool.h>

/* Фоновая запись оценок альбомов в метаданные файлов песен.
 * Связь односторонняя: плеер пишет оценки в файлы, но никогда не читает их оттуда. */

typedef struct {
    bool full_active;        /* полная синхронизация запрошена или выполняется */
    bool cancelled;          /* последняя полная синхронизация отменена */
    int albums_total;        /* сколько оценённых альбомов найдено */
    int albums_done;         /* сколько альбомов уже обработано */
    int songs_done;          /* сколько песен обработано */
    int songs_changed;       /* сколько файлов изменено */
    int songs_unchanged;     /* сколько файлов уже содержали нужную оценку */
    int songs_unsupported;   /* форматы без поддержки записи оценки */
    int songs_failed;        /* ошибки чтения/записи */
} rating_tag_sync_status_t;

/* Запускает фоновый поток (идемпотентно). */
void rating_tag_sync_start(void);

/* Ставит в очередь запись оценки альбома во все его песни.
 * Повторные запросы для того же альбома объединяются, побеждает последний.
 * Вызывающий поток не блокируется на диске. */
void rating_tag_sync_album(const char *album_artist, const char *album, int stars);

/* Запускает полную синхронизацию всех оценённых альбомов.
 * Возвращает false, если она уже идёт или фоновый поток не запустился. */
bool rating_tag_sync_all_start(void);

/* Просит остановить текущую полную синхронизацию. */
void rating_tag_sync_cancel(void);

/* Идёт ли сейчас запись оценок (полная синхронизация или очередь альбомов).
 * Используется, чтобы не усыплять/не выключать плеер посреди записи. */
bool rating_tag_sync_active(void);

/* Снимок состояния для интерфейса. */
void rating_tag_sync_status(rating_tag_sync_status_t *out);

#endif
