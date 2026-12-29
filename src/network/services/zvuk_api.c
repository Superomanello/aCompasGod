#include "zvuk_api_internal.h"
#include "../../core/text/utf8_util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char STREAM_Q[] =
    "query zvukStream($ids: [ID!]!) {\n"
    "  mediaContents(ids: $ids) {\n"
    "    __typename\n"
    "    ... on Track { stream { expire expireDelta flac flacdrm high mid } }\n"
    "  }\n"
    "}";

/* Spoken content has no `flac` field, and GraphQL rejects fields a type does
 * not define, so chapters and episodes use a verbatim separate query. */
static const char STREAM_SPOKEN_Q[] =
    "query zvukStreamSpoken($ids: [ID!]!) {\n"
    "  mediaContents(ids: $ids) {\n"
    "    __typename\n"
    "    ... on Chapter { stream { expire expireDelta high mid } }\n"
    "    ... on Episode { stream { expire expireDelta high mid } }\n"
    "  }\n"
    "}";

/* ---- JSON helpers ------------------------------------------------------ */

const cJSON *zvuk_jobj(const cJSON *obj, const char *key) {
    if (!obj) return NULL;
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsObject(it) ? it : NULL;
}

const cJSON *zvuk_jarr(const cJSON *obj, const char *key) {
    if (!obj) return NULL;
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsArray(it) ? it : NULL;
}

const char *zvuk_jstr(const cJSON *obj, const char *key) {
    if (!obj) return NULL;
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsString(it) && it->valuestring ? it->valuestring : NULL;
}

double zvuk_jnum(const cJSON *obj, const char *key, double fallback) {
    if (!obj) return fallback;
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNumber(it)) return it->valuedouble;
    if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
        char *end = NULL;
        double v = strtod(it->valuestring, &end);
        if (end && end != it->valuestring && *end == '\0') return v;
    }
    return fallback;
}

void zvuk_copy_utf8(char *dst, size_t size, const char *src) {
    if (!dst || !size) return;
    if (!src) { dst[0] = '\0'; return; }
    utf8_truncate_safe(dst, src, size);
}

void zvuk_copy_id(const cJSON *obj, char *out, size_t size) {
    if (!out || !size) return;
    out[0] = '\0';
    if (!obj) return;
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(obj, "id");
    if (cJSON_IsString(id) && id->valuestring) zvuk_copy_utf8(out, size, id->valuestring);
    else if (cJSON_IsNumber(id)) snprintf(out, size, "%.0f", id->valuedouble);
}

void zvuk_image_url(char *out, size_t size, const cJSON *image_obj) {
    if (!out || !size) return;
    out[0] = '\0';
    const char *src = zvuk_jstr(image_obj, "src");
    if (!src || !src[0]) return;
    char tmp[ZVUK_URL_MAX * 2];
    if (src[0] == '/') snprintf(tmp, sizeof(tmp), "https://zvuk.com%s", src);
    else snprintf(tmp, sizeof(tmp), "%s", src);
    size_t o = 0;
    for (const char *p = tmp; *p && o + 1 < size;) {
        if (strncmp(p, "{size}", 6) == 0) {
            if (o + 3 >= size) break;
            memcpy(out + o, "600", 3);
            o += 3;
            p += 6;
        } else {
            out[o++] = *p++;
        }
    }
    out[o] = '\0';
}

void zvuk_join_names(const cJSON *array, const char *field, const char *sep, char *out, size_t size) {
    if (!out || !size) return;
    out[0] = '\0';
    if (!cJSON_IsArray(array)) return;
    char tmp[1024];
    size_t used = 0;
    tmp[0] = '\0';
    const cJSON *it;
    cJSON_ArrayForEach(it, array) {
        const char *name = NULL;
        if (field) {
            if (cJSON_IsObject(it)) name = zvuk_jstr(it, field);
        } else if (cJSON_IsString(it)) {
            name = it->valuestring;
        }
        if (!name || !name[0]) continue;
        int n = snprintf(tmp + used, sizeof(tmp) - used, "%s%s", used ? sep : "", name);
        if (n < 0 || (size_t) n >= sizeof(tmp) - used) break;
        used += (size_t) n;
    }
    zvuk_copy_utf8(out, size, tmp);
}

/* ---- List containers --------------------------------------------------- */

void zvuk_track_list_free(zvuk_track_list_t *list) {
    if (!list) return;
    free(list->items);
    memset(list, 0, sizeof(*list));
}

void zvuk_entity_list_free(zvuk_entity_list_t *list) {
    if (!list) return;
    free(list->items);
    memset(list, 0, sizeof(*list));
}

void zvuk_id_list_free(zvuk_id_list_t *list) {
    if (!list) return;
    free(list->ids);
    memset(list, 0, sizeof(*list));
}

bool zvuk_track_list_push(zvuk_track_list_t *list, const zvuk_track_t *track) {
    if (!list || !track || list->count >= ZVUK_LIST_MAX) return false;
    if (list->count == list->cap) {
        int cap = list->cap ? list->cap * 2 : 16;
        if (cap > ZVUK_LIST_MAX) cap = ZVUK_LIST_MAX;
        zvuk_track_t *items = realloc(list->items, sizeof(*items) * (size_t) cap);
        if (!items) return false;
        list->items = items;
        list->cap = cap;
    }
    list->items[list->count++] = *track;
    return true;
}

bool zvuk_entity_list_push(zvuk_entity_list_t *list, const zvuk_entity_t *entity) {
    if (!list || !entity || list->count >= ZVUK_LIST_MAX) return false;
    if (list->count == list->cap) {
        int cap = list->cap ? list->cap * 2 : 16;
        if (cap > ZVUK_LIST_MAX) cap = ZVUK_LIST_MAX;
        zvuk_entity_t *items = realloc(list->items, sizeof(*items) * (size_t) cap);
        if (!items) return false;
        list->items = items;
        list->cap = cap;
    }
    list->items[list->count++] = *entity;
    return true;
}

bool zvuk_id_list_push(zvuk_id_list_t *list, const char *id) {
    if (!list || !id || !id[0] || list->count >= ZVUK_LIST_MAX) return false;
    if (list->count == list->cap) {
        int cap = list->cap ? list->cap * 2 : 32;
        if (cap > ZVUK_LIST_MAX) cap = ZVUK_LIST_MAX;
        char (*ids)[ZVUK_ID_MAX] = realloc(list->ids, sizeof(*ids) * (size_t) cap);
        if (!ids) return false;
        list->ids = ids;
        list->cap = cap;
    }
    zvuk_copy_utf8(list->ids[list->count], ZVUK_ID_MAX, id);
    list->count++;
    return true;
}

/* ---- Entity parsing ---------------------------------------------------- */

void zvuk_parse_track(const cJSON *obj, zvuk_track_t *t, const char *album, const char *artwork) {
    memset(t, 0, sizeof(*t));
    if (!cJSON_IsObject(obj)) return;
    zvuk_copy_id(obj, t->id, sizeof(t->id));
    const char *title = zvuk_jstr(obj, "title");
    zvuk_copy_utf8(t->title, sizeof(t->title), title && title[0] ? title : "Без названия");
    zvuk_join_names(zvuk_jarr(obj, "artistNames"), NULL, ", ", t->artists, sizeof(t->artists));
    double dur = zvuk_jnum(obj, "duration", 0);
    t->duration_s = dur > 0 ? (uint32_t) dur : 0;
    /* Only an explicit false means the track has no FLAC rendition. */
    const cJSON *flac = cJSON_GetObjectItemCaseSensitive(obj, "hasFlac");
    t->has_flac = !cJSON_IsFalse(flac);
    const cJSON *rel = zvuk_jobj(obj, "release");
    if (rel) {
        zvuk_copy_id(rel, t->release_id, sizeof(t->release_id));
        const char *rt = zvuk_jstr(rel, "title");
        if (rt && rt[0]) zvuk_copy_utf8(t->album, sizeof(t->album), rt);
        zvuk_image_url(t->artwork, sizeof(t->artwork), zvuk_jobj(rel, "image"));
    }
    if (album && album[0] && !t->album[0]) zvuk_copy_utf8(t->album, sizeof(t->album), album);
    if (artwork && artwork[0] && !t->artwork[0]) zvuk_copy_utf8(t->artwork, sizeof(t->artwork), artwork);
}

void zvuk_parse_release(const cJSON *obj, zvuk_entity_t *e) {
    memset(e, 0, sizeof(*e));
    if (!cJSON_IsObject(obj)) return;
    zvuk_copy_id(obj, e->id, sizeof(e->id));
    const char *title = zvuk_jstr(obj, "title");
    zvuk_copy_utf8(e->title, sizeof(e->title), title && title[0] ? title : "Без названия");
    const char *at = zvuk_jstr(obj, "artistTemplate");
    if (at && at[0]) zvuk_copy_utf8(e->subtitle, sizeof(e->subtitle), at);
    else zvuk_join_names(zvuk_jarr(obj, "artistNames"), NULL, ", ", e->subtitle, sizeof(e->subtitle));
    zvuk_image_url(e->artwork, sizeof(e->artwork), zvuk_jobj(obj, "image"));
    const char *date = zvuk_jstr(obj, "date");
    if (date) zvuk_copy_utf8(e->date, sizeof(e->date), date);
    const char *type = zvuk_jstr(obj, "type");
    if (type) zvuk_copy_utf8(e->kind, sizeof(e->kind), type);
    const cJSON *tracks = zvuk_jarr(obj, "tracks");
    e->track_count = tracks ? cJSON_GetArraySize(tracks) : 0;
}

void zvuk_parse_playlist(const cJSON *obj, zvuk_entity_t *e) {
    memset(e, 0, sizeof(*e));
    if (!cJSON_IsObject(obj)) return;
    zvuk_copy_id(obj, e->id, sizeof(e->id));
    const char *title = zvuk_jstr(obj, "title");
    zvuk_copy_utf8(e->title, sizeof(e->title), title && title[0] ? title : "Без названия");
    zvuk_image_url(e->artwork, sizeof(e->artwork), zvuk_jobj(obj, "image"));
    const cJSON *tracks = zvuk_jarr(obj, "tracks");
    e->track_count = tracks ? cJSON_GetArraySize(tracks) : 0;
    zvuk_copy_utf8(e->kind, sizeof(e->kind), "playlist");
}

void zvuk_parse_artist(const cJSON *obj, zvuk_entity_t *e) {
    memset(e, 0, sizeof(*e));
    if (!cJSON_IsObject(obj)) return;
    zvuk_copy_id(obj, e->id, sizeof(e->id));
    const char *title = zvuk_jstr(obj, "title");
    zvuk_copy_utf8(e->title, sizeof(e->title), title && title[0] ? title : "Без названия");
    zvuk_image_url(e->artwork, sizeof(e->artwork), zvuk_jobj(obj, "image"));
    zvuk_copy_utf8(e->kind, sizeof(e->kind), "artist");
}

/* ---- Chunked id fetch and reordering ----------------------------------- */

bool zvuk_fetch_ids(const char * const *ids, int count, const char *query, const char *operation,
                    const char *field, zvuk_item_cb_t on_item, void *ctx, zvuk_error_t *err) {
    for (int base = 0; base < count; base += ZVUK_IDS_CHUNK) {
        int n = count - base;
        if (n > ZVUK_IDS_CHUNK) n = ZVUK_IDS_CHUNK;
        cJSON *vars = cJSON_CreateObject();
        cJSON *arr = vars ? cJSON_AddArrayToObject(vars, "ids") : NULL;
        if (!arr) {
            cJSON_Delete(vars);
            zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
            return false;
        }
        for (int i = 0; i < n; ++i) cJSON_AddItemToArray(arr, cJSON_CreateString(ids[base + i]));
        cJSON *data = NULL;
        if (!zvuk_gql(operation, query, vars, &data, err)) return false;
        const cJSON *items = zvuk_jarr(data, field);
        if (items) {
            const cJSON *it;
            cJSON_ArrayForEach(it, items) if (cJSON_IsObject(it)) on_item(it, ctx);
        }
        cJSON_Delete(data);
    }
    return true;
}

void zvuk_track_list_reorder(zvuk_track_list_t *list, const char * const *ids, int count) {
    if (!list) return;
    if (list->count <= 0 || count <= 0) {
        zvuk_track_list_free(list);
        return;
    }
    int limit = count > ZVUK_LIST_MAX ? ZVUK_LIST_MAX : count;
    zvuk_track_t *out = calloc((size_t) limit, sizeof(*out));
    if (!out) {
        zvuk_track_list_free(list);
        return;
    }
    int n = 0;
    for (int i = 0; i < count && n < ZVUK_LIST_MAX; ++i) {
        for (int j = 0; j < list->count; ++j) {
            if (strcmp(list->items[j].id, ids[i]) == 0) {
                out[n++] = list->items[j];
                break;
            }
        }
    }
    free(list->items);
    list->items = out;
    list->count = n;
    list->cap = limit;
    if (n == 0) zvuk_track_list_free(list);
}

void zvuk_entity_list_reorder(zvuk_entity_list_t *list, const char * const *ids, int count) {
    if (!list) return;
    if (list->count <= 0 || count <= 0) {
        zvuk_entity_list_free(list);
        return;
    }
    int limit = count > ZVUK_LIST_MAX ? ZVUK_LIST_MAX : count;
    zvuk_entity_t *out = calloc((size_t) limit, sizeof(*out));
    if (!out) {
        zvuk_entity_list_free(list);
        return;
    }
    int n = 0;
    for (int i = 0; i < count && n < ZVUK_LIST_MAX; ++i) {
        for (int j = 0; j < list->count; ++j) {
            if (strcmp(list->items[j].id, ids[i]) == 0) {
                out[n++] = list->items[j];
                break;
            }
        }
    }
    free(list->items);
    list->items = out;
    list->count = n;
    list->cap = limit;
    if (n == 0) zvuk_entity_list_free(list);
}

/* ---- Stream resolution ------------------------------------------------- */

static bool url_is_http(const char *url) {
    return url && strncmp(url, "http", 4) == 0;
}

/* HLS is not supported by the player; the plain path is checked before any
 * query/fragment so a signed URL suffix cannot hide or fake it. */
static bool url_is_hls(const char *url) {
    char plain[ZVUK_STREAM_URL_MAX];
    size_t n = 0;
    for (const char *p = url; *p && *p != '#' && *p != '?' && n + 1 < sizeof(plain); ++p)
        plain[n++] = (char) tolower((unsigned char) *p);
    plain[n] = '\0';
    return strstr(plain, "streamhls") != NULL || strstr(plain, ".m3u8") != NULL;
}

typedef struct {
    const char *field;
    const char *codec;
    unsigned int bitrate_kbps;
} stream_choice_t;

static bool pick_stream_url(const cJSON *stream, bool spoken, int quality, zvuk_stream_t *out) {
    stream_choice_t choices[3];
    int n = 0;
    if (quality != ZVUK_QUALITY_MID) {
        if (!spoken && quality == ZVUK_QUALITY_FLAC) choices[n++] = (stream_choice_t){ "flac", "flac", 0 };
        choices[n++] = (stream_choice_t){ "high", "mp3", 320 };
    }
    choices[n++] = (stream_choice_t){ "mid", "mp3", 128 };
    for (int i = 0; i < n; ++i) {
        const char *url = zvuk_jstr(stream, choices[i].field);
        if (!url_is_http(url) || url_is_hls(url) || strlen(url) >= sizeof(out->url)) continue;
        snprintf(out->url, sizeof(out->url), "%s", url);
        snprintf(out->codec, sizeof(out->codec), "%s", choices[i].codec);
        out->bitrate_kbps = choices[i].bitrate_kbps;
        return true;
    }
    return false;
}

bool zvuk_api_resolve_stream(const char *media_id, bool spoken, int quality, zvuk_stream_t *out, zvuk_error_t *err) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!media_id || !media_id[0]) {
        zvuk_error_set(err, ZVUK_ERR_NO_STREAM, 0, NULL);
        return false;
    }
    cJSON *vars = cJSON_CreateObject();
    cJSON *ids = vars ? cJSON_AddArrayToObject(vars, "ids") : NULL;
    if (!ids) {
        cJSON_Delete(vars);
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    cJSON_AddItemToArray(ids, cJSON_CreateString(media_id));
    cJSON *data = NULL;
    if (!zvuk_gql(spoken ? "zvukStreamSpoken" : "zvukStream", spoken ? STREAM_SPOKEN_Q : STREAM_Q,
                  vars, &data, err)) return false;
    const cJSON *contents = zvuk_jarr(data, "mediaContents");
    const cJSON *first = contents ? cJSON_GetArrayItem(contents, 0) : NULL;
    const cJSON *stream = cJSON_IsObject(first) ? zvuk_jobj(first, "stream") : NULL;
    bool ok = stream && pick_stream_url(stream, spoken, quality, out);
    if (ok) {
        double ttl = zvuk_jnum(stream, "expireDelta", 3600);
        if (ttl > 300) ttl = 300;
        if (ttl < 30) ttl = 30;
        out->ttl_s = (uint32_t) ttl;
    }
    cJSON_Delete(data);
    if (!ok) {
        memset(out, 0, sizeof(*out));
        zvuk_error_set(err, ZVUK_ERR_NO_STREAM, 0, NULL);
        return false;
    }
    return true;
}
