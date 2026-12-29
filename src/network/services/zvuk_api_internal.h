#ifndef ZVUK_API_INTERNAL_H
#define ZVUK_API_INTERNAL_H

#include "zvuk_api.h"

/* Helpers shared by zvuk_api*.c; not part of the module's public surface. */

const cJSON *zvuk_jobj(const cJSON *obj, const char *key);
const cJSON *zvuk_jarr(const cJSON *obj, const char *key);
const char *zvuk_jstr(const cJSON *obj, const char *key);
double zvuk_jnum(const cJSON *obj, const char *key, double fallback);
void zvuk_copy_id(const cJSON *obj, char *out, size_t size);
void zvuk_copy_utf8(char *dst, size_t size, const char *src);
/* Resolves image.src: prefixes https://zvuk.com for paths and replaces {size}. */
void zvuk_image_url(char *out, size_t size, const cJSON *image_obj);

/* Parses the standard track shape: {id title duration artistNames hasFlac release{...}}. */
void zvuk_parse_track(const cJSON *obj, zvuk_track_t *t, const char *album, const char *artwork);
/* Parses release/playlist/artist entity shapes used by list screens. */
void zvuk_parse_release(const cJSON *obj, zvuk_entity_t *e);
void zvuk_parse_playlist(const cJSON *obj, zvuk_entity_t *e);
void zvuk_parse_artist(const cJSON *obj, zvuk_entity_t *e);

/* Generic chunked `ids` query: invokes `on_item` for every element returned
 * in `field`; stops quietly once ZVUK_LIST_MAX items were produced. */
typedef void (*zvuk_item_cb_t)(const cJSON *item, void *ctx);
bool zvuk_fetch_ids(const char * const *ids, int count, const char *query, const char *operation,
                    const char *field, zvuk_item_cb_t on_item, void *ctx, zvuk_error_t *err);

/* Reorders `list` in place to follow `ids` (unknown ids are dropped). */
void zvuk_track_list_reorder(zvuk_track_list_t *list, const char * const *ids, int count);
void zvuk_entity_list_reorder(zvuk_entity_list_t *list, const char * const *ids, int count);
void zvuk_join_names(const cJSON *array, const char *field, const char *sep, char *out, size_t size);

#endif
