#ifndef ZVUK_API_H
#define ZVUK_API_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "zvuk_client.h"

/* Typed model and queries of the native zvuk.com client. All strings are
 * UTF-8, truncated at a safe boundary; lists own heap arrays freed by the
 * matching *_free() helpers. */

#define ZVUK_ID_MAX 24
#define ZVUK_TITLE_MAX 128
#define ZVUK_ARTISTS_MAX 160
#define ZVUK_URL_MAX 384
#define ZVUK_DATE_MAX 16
#define ZVUK_STREAM_URL_MAX 2048
#define ZVUK_LIST_MAX 400
#define ZVUK_IDS_CHUNK 50
#define ZVUK_PLAYLIST_PAGE 200

#define ZVUK_QUALITY_FLAC 0
#define ZVUK_QUALITY_HIGH 1
#define ZVUK_QUALITY_MID 2

typedef struct {
    char id[ZVUK_ID_MAX];
    char title[ZVUK_TITLE_MAX];
    char artists[ZVUK_ARTISTS_MAX];
    char album[ZVUK_TITLE_MAX];
    char artwork[ZVUK_URL_MAX];
    char release_id[ZVUK_ID_MAX];
    uint32_t duration_s;
    bool has_flac;
    bool spoken;          /* chapter or podcast episode: no `flac` stream field */
    bool spoken_episode;  /* spoken kind: true = Episode, false = Chapter */
} zvuk_track_t;

typedef struct {
    char id[ZVUK_ID_MAX];
    char title[ZVUK_TITLE_MAX];
    char subtitle[ZVUK_ARTISTS_MAX];
    char artwork[ZVUK_URL_MAX];
    char date[ZVUK_DATE_MAX];
    char kind[16]; /* release type ("single", ...) or entity tag */
    int track_count;
} zvuk_entity_t;

typedef struct {
    zvuk_track_t *items;
    int count, cap;
} zvuk_track_list_t;

typedef struct {
    zvuk_entity_t *items;
    int count, cap;
} zvuk_entity_list_t;

typedef struct {
    char (*ids)[ZVUK_ID_MAX];
    int count, cap;
} zvuk_id_list_t;

void zvuk_track_list_free(zvuk_track_list_t *list);
void zvuk_entity_list_free(zvuk_entity_list_t *list);
void zvuk_id_list_free(zvuk_id_list_t *list);
bool zvuk_track_list_push(zvuk_track_list_t *list, const zvuk_track_t *track);
bool zvuk_entity_list_push(zvuk_entity_list_t *list, const zvuk_entity_t *entity);
bool zvuk_id_list_push(zvuk_id_list_t *list, const char *id);

typedef struct {
    zvuk_track_list_t tracks;
    zvuk_entity_list_t artists;
    zvuk_entity_list_t releases;
    zvuk_entity_list_t playlists;
    zvuk_entity_list_t books;
    zvuk_entity_list_t podcasts;
} zvuk_search_t;
void zvuk_search_free(zvuk_search_t *search);

typedef struct {
    char url[ZVUK_STREAM_URL_MAX];
    char codec[8]; /* "flac" or "mp3" */
    unsigned int bitrate_kbps;
    uint32_t ttl_s;
} zvuk_stream_t;

/* One audiobook or podcast: metadata plus validated, ordered chapters/episodes. */
typedef struct {
    char title[ZVUK_TITLE_MAX];
    char authors[ZVUK_ARTISTS_MAX];
    char artwork[ZVUK_URL_MAX];
    zvuk_track_list_t tracks;
} zvuk_spoken_work_t;
void zvuk_spoken_work_free(zvuk_spoken_work_t *work);

bool zvuk_api_search(const char *query, int limit, zvuk_search_t *out, zvuk_error_t *err);

/* Full release with ordered tracks (artwork/album applied to every track). */
bool zvuk_api_release(const char *id, zvuk_entity_t *meta, zvuk_track_list_t *tracks, zvuk_error_t *err);
/* Artist metadata plus first page of releases. */
bool zvuk_api_artist(const char *id, zvuk_entity_t *meta, zvuk_entity_list_t *releases, zvuk_error_t *err);
bool zvuk_api_playlist_info(const char *id, zvuk_entity_t *meta, zvuk_error_t *err);
/* Appends one page of playlist tracks to `out`; `out` keeps existing items. */
bool zvuk_api_playlist_tracks(const char *id, int offset, int limit, zvuk_track_list_t *out, zvuk_error_t *err);

/* Ids of collection tracks/playlists/releases/artists (empty lists are fine).
 * Output id lists must be zero-initialized; freed here on failure. */
bool zvuk_api_collection(zvuk_id_list_t *tracks, zvuk_id_list_t *playlists,
                         zvuk_id_list_t *releases, zvuk_id_list_t *artists, zvuk_error_t *err);

/* Batch lookups via the *Info queries; returned in the requested id order.
 * `out` is reset; on failure it is left empty. */
bool zvuk_api_tracks_by_ids(const zvuk_id_list_t *ids, zvuk_track_list_t *out, zvuk_error_t *err);
bool zvuk_api_releases_by_ids(const zvuk_id_list_t *ids, zvuk_entity_list_t *out, zvuk_error_t *err);
bool zvuk_api_artists_by_ids(const zvuk_id_list_t *ids, zvuk_entity_list_t *out, zvuk_error_t *err);
bool zvuk_api_playlists_by_ids(const zvuk_id_list_t *ids, zvuk_entity_list_t *out, zvuk_error_t *err);

/* Editorial playlists: tiny grid first, search fallback when it is empty. */
bool zvuk_api_editorial_ids(zvuk_id_list_t *out, zvuk_error_t *err);
/* "Сила Звука" playlists found by search, filtered by title. */
bool zvuk_api_power(zvuk_entity_list_t *out, zvuk_error_t *err);

bool zvuk_api_book(const char *id, zvuk_spoken_work_t *work, zvuk_error_t *err);
bool zvuk_api_podcast(const char *id, zvuk_spoken_work_t *work, zvuk_error_t *err);

/* Resolves a playable URL for a track/chapter/episode id with quality fallback:
 * FLAC -> MP3 320 -> MP3 128 (quality settings narrow the candidate list). */
bool zvuk_api_resolve_stream(const char *media_id, bool spoken, int quality, zvuk_stream_t *out, zvuk_error_t *err);

/* Mutations. `type` is "track", "release", "artist" or "playlist". */
bool zvuk_api_set_like(const char *id, const char *type, bool add, zvuk_error_t *err);
bool zvuk_api_create_playlist(const char *name, zvuk_error_t *err);
/* Same as zvuk_api_create_playlist, also returning the new playlist id when
 * the server hands it back (needed to add a track to it right away). */
bool zvuk_api_create_playlist_id(const char *name, char *out_id, size_t out_size, zvuk_error_t *err);
bool zvuk_api_rename_playlist(const char *id, const char *name, zvuk_error_t *err);
bool zvuk_api_delete_playlist(const char *id, zvuk_error_t *err);
bool zvuk_api_add_to_playlist(const char *playlist_id, const char *track_id, zvuk_error_t *err);

#endif
