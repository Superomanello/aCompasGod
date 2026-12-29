#include "zvuk_api_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char SEARCH_Q[] =
    "query zvukSearch($query: String, $limit: Int) {\n"
    "  search(query: $query) {\n"
    "    tracks(limit: $limit) {\n"
    "      items { id title duration artistNames hasFlac release { id title image { src } } }\n"
    "    }\n"
    "    artists(limit: 10) { items { id title image { src } } }\n"
    "    releases(limit: 10) { items { id title date type artistNames image { src } } }\n"
    "    playlists(limit: 10) { items { id title image { src } } }\n"
    "    books(limit: 10) { items { id title authorNames } }\n"
    "    podcasts(limit: 10) { items { id title image { src } authors { name } } }\n"
    "  }\n"
    "}";

static const char RELEASE_Q[] =
    "query zvukRelease($ids: [ID!]!) {\n"
    "  getReleases(ids: $ids) {\n"
    "    id title date type artistTemplate image { src }\n"
    "    tracks { id title duration position artistNames hasFlac }\n"
    "  }\n"
    "}";

static const char ARTIST_Q[] =
    "query zvukArtist($ids: [ID!]!, $limit: Int, $offset: Int) {\n"
    "  getArtists(ids: $ids) {\n"
    "    id title image { src }\n"
    "    releases(limit: $limit, offset: $offset) { id title date type image { src } }\n"
    "  }\n"
    "}";

static const char PLAYLISTS_INFO_Q[] =
    "query zvukPlaylistsInfo($ids: [ID!]!) {\n"
    "  getPlaylists(ids: $ids) {\n"
    "    id title description duration image { src } tracks { id }\n"
    "  }\n"
    "}";

static const char PLAYLIST_TRACKS_Q[] =
    "query zvukPlaylistTracks($id: ID!, $limit: Int, $offset: Int) {\n"
    "  playlistTracks(id: $id, limit: $limit, offset: $offset) {\n"
    "    id title duration position artistNames hasFlac\n"
    "    release { id title image { src } }\n"
    "  }\n"
    "}";

/* Only ids: a large account's full collection answer exceeds the 512 KiB
 * JSON budget, so objects are fetched in small pages by id. */
static const char COLLECTION_Q[] =
    "query zvukCollection($o: TrackOrderByType, $d: OrderDirectionType) {\n"
    "  collection {\n"
    "    tracks(orderBy: $o, orderDirection: $d) { id }\n"
    "    playlists { id }\n"
    "    releases { id }\n"
    "    artists { id }\n"
    "  }\n"
    "}";

static const char TRACKS_Q[] =
    "query zvukTracks($ids: [ID!]!) {\n"
    "  getTracks(ids: $ids) {\n"
    "    id title duration artistNames hasFlac release { id title image { src } }\n"
    "  }\n"
    "}";

static const char RELEASES_INFO_Q[] =
    "query zvukReleasesInfo($ids: [ID!]!) {\n"
    "  getReleases(ids: $ids) {\n"
    "    id title date type artistTemplate image { src }\n"
    "    tracks { id title duration position artistNames hasFlac }\n"
    "  }\n"
    "}";

static const char ARTISTS_INFO_Q[] =
    "query zvukArtistsInfo($ids: [ID!]!) {\n"
    "  getArtists(ids: $ids) { id title image { src } }\n"
    "}";

/* "Сила Звука" has no dedicated API field: it is a series of editorial
 * playlists found through ordinary search and matched by title. */
static const char POWER_Q[] =
    "query zvukPower {\n"
    "  search(query: \"сила звука\") {\n"
    "    playlists(limit: 30) { items { id title } }\n"
    "  }\n"
    "}";

static const char EDITORIAL_SEARCH_Q[] =
    "query zvukEditorial {\n"
    "  search(query: \"лучшее\") {\n"
    "    playlists(limit: 30) { items { id title } }\n"
    "  }\n"
    "}";

/* ---- Shared helpers ---------------------------------------------------- */

static cJSON *ids_vars(const char *id) {
    cJSON *vars = cJSON_CreateObject();
    cJSON *arr = vars ? cJSON_AddArrayToObject(vars, "ids") : NULL;
    if (!arr) {
        cJSON_Delete(vars);
        return NULL;
    }
    cJSON_AddItemToArray(arr, cJSON_CreateString(id));
    return vars;
}

typedef void (*item_cb_t)(const cJSON *item, void *ctx);

static void each_item(const cJSON *container, item_cb_t cb, void *ctx) {
    const cJSON *items = zvuk_jarr(container, "items");
    if (!items) return;
    const cJSON *it;
    cJSON_ArrayForEach(it, items) if (cJSON_IsObject(it)) cb(it, ctx);
}

static void each_object(const cJSON *array, item_cb_t cb, void *ctx) {
    if (!cJSON_IsArray(array)) return;
    const cJSON *it;
    cJSON_ArrayForEach(it, array) if (cJSON_IsObject(it)) cb(it, ctx);
}

/* ---- Search ------------------------------------------------------------ */

static void search_track_cb(const cJSON *it, void *ctx) {
    zvuk_search_t *s = ctx;
    zvuk_track_t t;
    zvuk_parse_track(it, &t, NULL, NULL);
    zvuk_track_list_push(&s->tracks, &t);
}

static void search_artist_cb(const cJSON *it, void *ctx) {
    zvuk_search_t *s = ctx;
    zvuk_entity_t e;
    zvuk_parse_artist(it, &e);
    zvuk_entity_list_push(&s->artists, &e);
}

static void search_release_cb(const cJSON *it, void *ctx) {
    zvuk_search_t *s = ctx;
    zvuk_entity_t e;
    zvuk_parse_release(it, &e);
    zvuk_entity_list_push(&s->releases, &e);
}

static void search_playlist_cb(const cJSON *it, void *ctx) {
    zvuk_search_t *s = ctx;
    zvuk_entity_t e;
    zvuk_parse_playlist(it, &e);
    zvuk_entity_list_push(&s->playlists, &e);
}

static void search_book_cb(const cJSON *it, void *ctx) {
    zvuk_search_t *s = ctx;
    zvuk_entity_t e;
    memset(&e, 0, sizeof(e));
    zvuk_copy_id(it, e.id, sizeof(e.id));
    zvuk_copy_utf8(e.title, sizeof(e.title), zvuk_jstr(it, "title"));
    zvuk_join_names(zvuk_jarr(it, "authorNames"), NULL, ", ", e.subtitle, sizeof(e.subtitle));
    snprintf(e.kind, sizeof(e.kind), "book");
    zvuk_entity_list_push(&s->books, &e);
}

static void search_podcast_cb(const cJSON *it, void *ctx) {
    zvuk_search_t *s = ctx;
    zvuk_entity_t e;
    memset(&e, 0, sizeof(e));
    zvuk_copy_id(it, e.id, sizeof(e.id));
    zvuk_copy_utf8(e.title, sizeof(e.title), zvuk_jstr(it, "title"));
    zvuk_join_names(zvuk_jarr(it, "authors"), "name", ", ", e.subtitle, sizeof(e.subtitle));
    zvuk_image_url(e.artwork, sizeof(e.artwork), zvuk_jobj(it, "image"));
    snprintf(e.kind, sizeof(e.kind), "podcast");
    zvuk_entity_list_push(&s->podcasts, &e);
}

void zvuk_search_free(zvuk_search_t *search) {
    if (!search) return;
    zvuk_track_list_free(&search->tracks);
    zvuk_entity_list_free(&search->artists);
    zvuk_entity_list_free(&search->releases);
    zvuk_entity_list_free(&search->playlists);
    zvuk_entity_list_free(&search->books);
    zvuk_entity_list_free(&search->podcasts);
}

bool zvuk_api_search(const char *query, int limit, zvuk_search_t *out, zvuk_error_t *err) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!query || !query[0]) return true;
    cJSON *vars = cJSON_CreateObject();
    if (!vars) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    cJSON_AddStringToObject(vars, "query", query);
    cJSON_AddNumberToObject(vars, "limit", limit > 0 ? limit : 30);
    cJSON *data = NULL;
    if (!zvuk_gql("zvukSearch", SEARCH_Q, vars, &data, err)) return false;
    const cJSON *search = zvuk_jobj(data, "search");
    each_item(zvuk_jobj(search, "tracks"), search_track_cb, out);
    each_item(zvuk_jobj(search, "artists"), search_artist_cb, out);
    each_item(zvuk_jobj(search, "releases"), search_release_cb, out);
    each_item(zvuk_jobj(search, "playlists"), search_playlist_cb, out);
    each_item(zvuk_jobj(search, "books"), search_book_cb, out);
    each_item(zvuk_jobj(search, "podcasts"), search_podcast_cb, out);
    cJSON_Delete(data);
    return true;
}

/* ---- Release, artist, playlist ----------------------------------------- */

bool zvuk_api_release(const char *id, zvuk_entity_t *meta, zvuk_track_list_t *tracks, zvuk_error_t *err) {
    if (!meta || !tracks || !id || !id[0]) return false;
    memset(meta, 0, sizeof(*meta));
    memset(tracks, 0, sizeof(*tracks));
    cJSON *vars = ids_vars(id);
    if (!vars) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    cJSON *data = NULL;
    if (!zvuk_gql("zvukRelease", RELEASE_Q, vars, &data, err)) return false;
    const cJSON *list = zvuk_jarr(data, "getReleases");
    const cJSON *rel = list ? cJSON_GetArrayItem(list, 0) : NULL;
    if (!cJSON_IsObject(rel)) {
        cJSON_Delete(data);
        zvuk_error_set_text(err, "Альбом не найден");
        return false;
    }
    zvuk_parse_release(rel, meta);
    const cJSON *arr = zvuk_jarr(rel, "tracks");
    const cJSON *it;
    cJSON_ArrayForEach(it, arr) {
        if (!cJSON_IsObject(it)) continue;
        zvuk_track_t t;
        zvuk_parse_track(it, &t, meta->title, meta->artwork);
        snprintf(t.release_id, sizeof(t.release_id), "%s", meta->id);
        zvuk_track_list_push(tracks, &t);
    }
    cJSON_Delete(data);
    return true;
}

bool zvuk_api_artist(const char *id, zvuk_entity_t *meta, zvuk_entity_list_t *releases, zvuk_error_t *err) {
    if (!meta || !releases || !id || !id[0]) return false;
    memset(meta, 0, sizeof(*meta));
    memset(releases, 0, sizeof(*releases));
    cJSON *vars = ids_vars(id);
    if (!vars) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    cJSON_AddNumberToObject(vars, "limit", 50);
    cJSON_AddNumberToObject(vars, "offset", 0);
    cJSON *data = NULL;
    if (!zvuk_gql("zvukArtist", ARTIST_Q, vars, &data, err)) return false;
    const cJSON *list = zvuk_jarr(data, "getArtists");
    const cJSON *artist = list ? cJSON_GetArrayItem(list, 0) : NULL;
    if (!cJSON_IsObject(artist)) {
        cJSON_Delete(data);
        zvuk_error_set_text(err, "Артист не найден");
        return false;
    }
    zvuk_parse_artist(artist, meta);
    const cJSON *arr = zvuk_jarr(artist, "releases");
    const cJSON *it;
    cJSON_ArrayForEach(it, arr) {
        if (!cJSON_IsObject(it)) continue;
        zvuk_entity_t e;
        zvuk_parse_release(it, &e);
        zvuk_entity_list_push(releases, &e);
    }
    cJSON_Delete(data);
    return true;
}

bool zvuk_api_playlist_info(const char *id, zvuk_entity_t *meta, zvuk_error_t *err) {
    if (!meta || !id || !id[0]) return false;
    memset(meta, 0, sizeof(*meta));
    cJSON *vars = ids_vars(id);
    if (!vars) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    cJSON *data = NULL;
    if (!zvuk_gql("zvukPlaylistsInfo", PLAYLISTS_INFO_Q, vars, &data, err)) return false;
    const cJSON *list = zvuk_jarr(data, "getPlaylists");
    const cJSON *pl = list ? cJSON_GetArrayItem(list, 0) : NULL;
    if (!cJSON_IsObject(pl)) {
        cJSON_Delete(data);
        zvuk_error_set_text(err, "Плейлист не найден");
        return false;
    }
    zvuk_parse_playlist(pl, meta);
    cJSON_Delete(data);
    return true;
}

bool zvuk_api_playlist_tracks(const char *id, int offset, int limit, zvuk_track_list_t *out, zvuk_error_t *err) {
    if (!out || !id || !id[0]) return false;
    if (limit <= 0 || limit > ZVUK_PLAYLIST_PAGE) limit = ZVUK_PLAYLIST_PAGE;
    cJSON *vars = cJSON_CreateObject();
    if (!vars) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    cJSON_AddStringToObject(vars, "id", id);
    cJSON_AddNumberToObject(vars, "limit", limit);
    cJSON_AddNumberToObject(vars, "offset", offset < 0 ? 0 : offset);
    cJSON *data = NULL;
    if (!zvuk_gql("zvukPlaylistTracks", PLAYLIST_TRACKS_Q, vars, &data, err)) return false;
    const cJSON *arr = zvuk_jarr(data, "playlistTracks");
    const cJSON *it;
    cJSON_ArrayForEach(it, arr) {
        if (!cJSON_IsObject(it)) continue;
        zvuk_track_t t;
        zvuk_parse_track(it, &t, NULL, NULL);
        zvuk_track_list_push(out, &t);
    }
    cJSON_Delete(data);
    return true;
}

/* ---- Collection -------------------------------------------------------- */

static void collection_ids(const cJSON *array, zvuk_id_list_t *out) {
    if (!cJSON_IsArray(array)) return;
    const cJSON *it;
    cJSON_ArrayForEach(it, array) {
        if (!cJSON_IsObject(it)) continue;
        char id[ZVUK_ID_MAX];
        zvuk_copy_id(it, id, sizeof(id));
        if (id[0]) zvuk_id_list_push(out, id);
    }
}

bool zvuk_api_collection(zvuk_id_list_t *tracks, zvuk_id_list_t *playlists,
                         zvuk_id_list_t *releases, zvuk_id_list_t *artists, zvuk_error_t *err) {
    if (!tracks || !playlists || !releases || !artists) return false;
    memset(tracks, 0, sizeof(*tracks));
    memset(playlists, 0, sizeof(*playlists));
    memset(releases, 0, sizeof(*releases));
    memset(artists, 0, sizeof(*artists));
    cJSON *vars = cJSON_CreateObject();
    if (!vars) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    cJSON_AddStringToObject(vars, "o", "dateAdded");
    cJSON_AddStringToObject(vars, "d", "desc");
    cJSON *data = NULL;
    if (!zvuk_gql("zvukCollection", COLLECTION_Q, vars, &data, err)) return false;
    const cJSON *c = zvuk_jobj(data, "collection");
    collection_ids(zvuk_jarr(c, "tracks"), tracks);
    collection_ids(zvuk_jarr(c, "playlists"), playlists);
    collection_ids(zvuk_jarr(c, "releases"), releases);
    collection_ids(zvuk_jarr(c, "artists"), artists);
    cJSON_Delete(data);
    return true;
}

/* ---- Batch lookups ----------------------------------------------------- */

static const char **ids_to_ptrs(const zvuk_id_list_t *ids) {
    if (!ids || ids->count <= 0) return NULL;
    const char **ptrs = calloc((size_t) ids->count, sizeof(*ptrs));
    if (!ptrs) return NULL;
    for (int i = 0; i < ids->count; ++i) ptrs[i] = ids->ids[i];
    return ptrs;
}

typedef struct {
    zvuk_track_list_t *tracks;
    zvuk_entity_list_t *entities;
    bool releases;
} fetch_ctx_t;

static void fetch_track_cb(const cJSON *it, void *ctx) {
    fetch_ctx_t *f = ctx;
    zvuk_track_t t;
    zvuk_parse_track(it, &t, NULL, NULL);
    zvuk_track_list_push(f->tracks, &t);
}

static void fetch_playlist_cb(const cJSON *it, void *ctx) {
    fetch_ctx_t *f = ctx;
    zvuk_entity_t e;
    zvuk_parse_playlist(it, &e);
    zvuk_entity_list_push(f->entities, &e);
}

static void fetch_release_cb(const cJSON *it, void *ctx) {
    fetch_ctx_t *f = ctx;
    zvuk_entity_t e;
    zvuk_parse_release(it, &e);
    zvuk_entity_list_push(f->entities, &e);
}

static void fetch_artist_cb(const cJSON *it, void *ctx) {
    fetch_ctx_t *f = ctx;
    zvuk_entity_t e;
    zvuk_parse_artist(it, &e);
    zvuk_entity_list_push(f->entities, &e);
}

bool zvuk_api_tracks_by_ids(const zvuk_id_list_t *ids, zvuk_track_list_t *out, zvuk_error_t *err) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!ids || ids->count <= 0) return true;
    const char **ptrs = ids_to_ptrs(ids);
    if (!ptrs) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    fetch_ctx_t ctx = { .tracks = out };
    bool ok = zvuk_fetch_ids(ptrs, ids->count, TRACKS_Q, "zvukTracks", "getTracks", fetch_track_cb, &ctx, err);
    if (ok) zvuk_track_list_reorder(out, ptrs, ids->count);
    else zvuk_track_list_free(out);
    free(ptrs);
    return ok;
}

static bool entities_by_ids(const zvuk_id_list_t *ids, zvuk_entity_list_t *out, const char *query,
                            const char *operation, const char *field, zvuk_item_cb_t cb, zvuk_error_t *err) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!ids || ids->count <= 0) return true;
    const char **ptrs = ids_to_ptrs(ids);
    if (!ptrs) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    fetch_ctx_t ctx = { .entities = out };
    bool ok = zvuk_fetch_ids(ptrs, ids->count, query, operation, field, cb, &ctx, err);
    if (ok) zvuk_entity_list_reorder(out, ptrs, ids->count);
    else zvuk_entity_list_free(out);
    free(ptrs);
    return ok;
}

bool zvuk_api_releases_by_ids(const zvuk_id_list_t *ids, zvuk_entity_list_t *out, zvuk_error_t *err) {
    return entities_by_ids(ids, out, RELEASES_INFO_Q, "zvukReleasesInfo", "getReleases", fetch_release_cb, err);
}

bool zvuk_api_artists_by_ids(const zvuk_id_list_t *ids, zvuk_entity_list_t *out, zvuk_error_t *err) {
    return entities_by_ids(ids, out, ARTISTS_INFO_Q, "zvukArtistsInfo", "getArtists", fetch_artist_cb, err);
}

bool zvuk_api_playlists_by_ids(const zvuk_id_list_t *ids, zvuk_entity_list_t *out, zvuk_error_t *err) {
    return entities_by_ids(ids, out, PLAYLISTS_INFO_Q, "zvukPlaylistsInfo", "getPlaylists", fetch_playlist_cb, err);
}

/* ---- Editorial grid and "Сила Звука" ----------------------------------- */

static void collect_playlist_ids(const cJSON *items, zvuk_id_list_t *out) {
    if (!cJSON_IsArray(items)) return;
    const cJSON *it;
    cJSON_ArrayForEach(it, items) {
        if (!cJSON_IsObject(it)) continue;
        const char *id = zvuk_jstr(it, "id");
        if (id && id[0]) zvuk_id_list_push(out, id);
    }
}

bool zvuk_api_editorial_ids(zvuk_id_list_t *out, zvuk_error_t *err) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    cJSON *result = NULL;
    if (zvuk_tiny_get(ZVUK_GRID_URL, &result, err)) {
        const cJSON *page = zvuk_jobj(result, "page");
        collect_playlist_ids(zvuk_jarr(page, "data"), out);
        cJSON_Delete(result);
    }
    if (out->count > 0) {
        zvuk_error_set(err, ZVUK_ERR_NONE, 0, NULL);
        return true;
    }
    cJSON *data = NULL;
    if (!zvuk_gql("zvukEditorial", EDITORIAL_SEARCH_Q, cJSON_CreateObject(), &data, err)) return false;
    const cJSON *search = zvuk_jobj(data, "search");
    collect_playlist_ids(zvuk_jarr(zvuk_jobj(search, "playlists"), "items"), out);
    cJSON_Delete(data);
    return true;
}

static bool power_title_match(const char *title) {
    if (!title) return false;
    return strstr(title, "Сила Звука") || strstr(title, "сила звука") || strstr(title, "СИЛА ЗВУКА");
}

bool zvuk_api_power(zvuk_entity_list_t *out, zvuk_error_t *err) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    cJSON *data = NULL;
    if (!zvuk_gql("zvukPower", POWER_Q, cJSON_CreateObject(), &data, err)) return false;
    const cJSON *search = zvuk_jobj(data, "search");
    const cJSON *items = zvuk_jarr(zvuk_jobj(search, "playlists"), "items");
    zvuk_entity_t e;
    const cJSON *it;
    cJSON_ArrayForEach(it, items) {
        if (!cJSON_IsObject(it)) continue;
        if (!power_title_match(zvuk_jstr(it, "title"))) continue;
        memset(&e, 0, sizeof(e));
        zvuk_copy_id(it, e.id, sizeof(e.id));
        zvuk_copy_utf8(e.title, sizeof(e.title), zvuk_jstr(it, "title"));
        snprintf(e.kind, sizeof(e.kind), "playlist");
        zvuk_entity_list_push(out, &e);
    }
    if (out->count == 0) {
        cJSON_ArrayForEach(it, items) {
            if (!cJSON_IsObject(it)) continue;
            memset(&e, 0, sizeof(e));
            zvuk_copy_id(it, e.id, sizeof(e.id));
            zvuk_copy_utf8(e.title, sizeof(e.title), zvuk_jstr(it, "title"));
            snprintf(e.kind, sizeof(e.kind), "playlist");
            zvuk_entity_list_push(out, &e);
        }
    }
    cJSON_Delete(data);
    return true;
}
