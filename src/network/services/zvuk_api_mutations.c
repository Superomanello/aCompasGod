#include "zvuk_api_internal.h"

#include <stdio.h>
#include <string.h>

static const char LIKE_Q[] =
    "mutation zvukLike($id: ID, $type: CollectionItemType) {\n"
    "  collection { addItem(id: $id, type: $type) }\n"
    "}";

static const char UNLIKE_Q[] =
    "mutation zvukUnlike($id: ID, $type: CollectionItemType) {\n"
    "  collection { removeItem(id: $id, type: $type) }\n"
    "}";

static const char CREATE_PLAYLIST_Q[] =
    "mutation zvukCreatePlaylist($name: String!) {\n"
    "  playlist { create(name: $name) }\n"
    "}";

static const char RENAME_PLAYLIST_Q[] =
    "mutation zvukRenamePlaylist($id: ID!, $name: String!) {\n"
    "  playlist { rename(id: $id, name: $name) }\n"
    "}";

static const char DELETE_PLAYLIST_Q[] =
    "mutation zvukDeletePlaylist($id: ID!) {\n"
    "  playlist { delete(id: $id) }\n"
    "}";

static const char ADD_TO_PLAYLIST_Q[] =
    "mutation zvukAddToPlaylist($id: ID!, $items: [PlaylistItem!]!) {\n"
    "  playlist { addItems(id: $id, items: $items) }\n"
    "}";

static bool item_type_valid(const char *type) {
    return type && (strcmp(type, "track") == 0 || strcmp(type, "release") == 0 ||
                    strcmp(type, "artist") == 0 || strcmp(type, "playlist") == 0);
}

static bool run_mutation(const char *operation, const char *query, cJSON *vars, zvuk_error_t *err) {
    if (!vars) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    cJSON *data = NULL;
    if (!zvuk_gql(operation, query, vars, &data, err)) return false;
    cJSON_Delete(data);
    return true;
}

static cJSON *id_vars(const char *key, const char *id) {
    cJSON *vars = cJSON_CreateObject();
    if (!vars) return NULL;
    if (!cJSON_AddStringToObject(vars, key, id)) {
        cJSON_Delete(vars);
        return NULL;
    }
    return vars;
}

bool zvuk_api_set_like(const char *id, const char *type, bool add, zvuk_error_t *err) {
    if (!id || !id[0] || !item_type_valid(type)) {
        zvuk_error_set(err, ZVUK_ERR_BAD_CONTENT, 0, "Некорректный элемент");
        return false;
    }
    cJSON *vars = id_vars("id", id);
    if (!vars) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    if (!cJSON_AddStringToObject(vars, "type", type)) {
        cJSON_Delete(vars);
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    return run_mutation(add ? "zvukLike" : "zvukUnlike", add ? LIKE_Q : UNLIKE_Q, vars, err);
}

bool zvuk_api_create_playlist_id(const char *name, char *out_id, size_t out_size, zvuk_error_t *err) {
    if (out_id && out_size) out_id[0] = '\0';
    if (!name || !name[0]) {
        zvuk_error_set(err, ZVUK_ERR_BAD_CONTENT, 0, "Пустое имя плейлиста");
        return false;
    }
    cJSON *vars = cJSON_CreateObject();
    if (!vars) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    if (!cJSON_AddStringToObject(vars, "name", name)) {
        cJSON_Delete(vars);
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    cJSON *data = NULL;
    if (!zvuk_gql("zvukCreatePlaylist", CREATE_PLAYLIST_Q, vars, &data, err)) return false;
    const cJSON *playlist = cJSON_GetObjectItemCaseSensitive(data, "playlist");
    const cJSON *created = playlist ? cJSON_GetObjectItemCaseSensitive(playlist, "create") : NULL;
    char id[64] = "";
    if (cJSON_IsString(created) && created->valuestring) snprintf(id, sizeof(id), "%s", created->valuestring);
    else if (cJSON_IsNumber(created)) snprintf(id, sizeof(id), "%.0f", created->valuedouble);
    cJSON_Delete(data);
    if (out_id && out_size) snprintf(out_id, out_size, "%s", id);
    return true;
}

bool zvuk_api_create_playlist(const char *name, zvuk_error_t *err) {
    return zvuk_api_create_playlist_id(name, NULL, 0, err);
}

bool zvuk_api_rename_playlist(const char *id, const char *name, zvuk_error_t *err) {
    if (!id || !id[0] || !name || !name[0]) return false;
    cJSON *vars = id_vars("id", id);
    if (!vars) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    if (!cJSON_AddStringToObject(vars, "name", name)) {
        cJSON_Delete(vars);
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    return run_mutation("zvukRenamePlaylist", RENAME_PLAYLIST_Q, vars, err);
}

bool zvuk_api_delete_playlist(const char *id, zvuk_error_t *err) {
    if (!id || !id[0]) return false;
    cJSON *vars = id_vars("id", id);
    if (!vars) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    return run_mutation("zvukDeletePlaylist", DELETE_PLAYLIST_Q, vars, err);
}

bool zvuk_api_add_to_playlist(const char *playlist_id, const char *track_id, zvuk_error_t *err) {
    if (!playlist_id || !playlist_id[0] || !track_id || !track_id[0]) return false;
    cJSON *vars = id_vars("id", playlist_id);
    if (!vars) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    cJSON *items = cJSON_AddArrayToObject(vars, "items");
    cJSON *item = items ? cJSON_CreateObject() : NULL;
    if (!item) {
        cJSON_Delete(vars);
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    cJSON_AddStringToObject(item, "type", "track");
    cJSON_AddStringToObject(item, "item_id", track_id);
    cJSON_AddItemToArray(items, item);
    return run_mutation("zvukAddToPlaylist", ADD_TO_PLAYLIST_Q, vars, err);
}
