#include "zvuk_client.h"
#include "../http/client/http_client.h"
#include "../../core/persistence/settings.h"
#include "../../core/persistence/storage_paths.h"
#include "../../core/time/monotonic.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* zvuk.com sits behind a filtering proxy that answers any non-browser
 * User-Agent (and a missing Referer/Origin) with 418, so the API client has to
 * present itself like the site's own web player. */
#define ZVUK_USER_AGENT \
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36"
#define ZVUK_MAX_RESPONSE_BYTES (512u * 1024u)
/* Evenly spaced API calls stay below the site's flood protection. */
#define ZVUK_MIN_INTERVAL_MS 250u
#define ZVUK_CONNECT_TIMEOUT_MS 4000u
#define ZVUK_READ_TIMEOUT_MS 6000u
#define ZVUK_TOTAL_TIMEOUT_MS 10000u
#define ZVUK_REDIRECT_LIMIT 3

static pthread_mutex_t zvuk_throttle_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t zvuk_next_slot_ms;

void zvuk_error_set(zvuk_error_t *err, zvuk_error_kind_t kind, int http_status, const char *detail) {
    if (!err) return;
    err->kind = kind;
    err->http_status = http_status;
    if (detail) snprintf(err->detail, sizeof(err->detail), "%s", detail);
    else err->detail[0] = '\0';
}

void zvuk_error_set_text(zvuk_error_t *err, const char *text) {
    zvuk_error_set(err, ZVUK_ERR_BAD_CONTENT, 0, text ? text : "");
}

const char *zvuk_error_reason(const zvuk_error_t *err) {
    if (!err) return "unavailable";
    if (err->kind == ZVUK_ERR_NO_TOKEN || err->kind == ZVUK_ERR_AUTH) return "auth";
    if (err->kind == ZVUK_ERR_NETWORK) return "network";
    return "unavailable";
}

void zvuk_error_text(const zvuk_error_t *err, char *out, size_t size) {
    if (!out || !size) return;
    if (!err || err->kind == ZVUK_ERR_NONE) { out[0] = '\0'; return; }
    switch (err->kind) {
        case ZVUK_ERR_NO_TOKEN: snprintf(out, size, "Нет токена: откройте настройки Звука"); return;
        case ZVUK_ERR_AUTH: snprintf(out, size, "Токен не принят, обновите его"); return;
        case ZVUK_ERR_NO_STREAM: snprintf(out, size, "Трек недоступен для прослушивания"); return;
        case ZVUK_ERR_NETWORK: snprintf(out, size, "Нет связи, проверьте Wi-Fi"); return;
        case ZVUK_ERR_JSON: snprintf(out, size, "Непонятный ответ сервера"); return;
        case ZVUK_ERR_BAD_CONTENT: snprintf(out, size, "%s", err->detail[0] ? err->detail : "Ошибка"); return;
        case ZVUK_ERR_HTTP:
            if (err->http_status == 418)
                snprintf(out, size, "Сервер отклонил запрос (418): похоже, сервис изменился");
            else
                snprintf(out, size, "Сервер ответил ошибкой %d", err->http_status);
            return;
        case ZVUK_ERR_API:
            if (strstr(err->detail, "should be registered"))
                snprintf(out, size, "Нужен аккаунт: анонимный токен не меняет избранное и плейлисты");
            else if (strstr(err->detail, "not owned"))
                snprintf(out, size, "Плейлист не принадлежит вашему аккаунту");
            else
                snprintf(out, size, "Сервис: %s", err->detail[0] ? err->detail : "ошибка");
            return;
        default: snprintf(out, size, "Ошибка"); return;
    }
}

static char *trim_in_place(char *s) {
    while (*s && isspace((unsigned char) *s)) s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char) s[n - 1])) s[--n] = '\0';
    return s;
}

bool zvuk_token_read(char *out, size_t size) {
    if (!out || !size) return false;
    out[0] = '\0';
    char path[512];
    snprintf(path, sizeof(path), "%s", storage_sd_path("Zvuk/token.txt"));
    FILE *f = fopen(path, "rb");
    if (f) {
        char buf[ZVUK_TOKEN_MAX * 2];
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n] = '\0';
        char *tok = trim_in_place(buf);
        if (*tok) {
            snprintf(out, size, "%s", tok);
            return true;
        }
    }
    char saved[sizeof(current_settings.zvuk_token) + 1];
    snprintf(saved, sizeof(saved), "%s", current_settings.zvuk_token);
    char *tok = trim_in_place(saved);
    if (!*tok) return false;
    snprintf(out, size, "%s", tok);
    return true;
}

bool zvuk_token_file_present(void) {
    char tok[ZVUK_TOKEN_MAX];
    char path[512];
    snprintf(path, sizeof(path), "%s", storage_sd_path("Zvuk/token.txt"));
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t n = fread(tok, 1, sizeof(tok) - 1, f);
    fclose(f);
    tok[n] = '\0';
    return *trim_in_place(tok) != '\0';
}

/* Reserves the next >= 250 ms spaced request slot, then sleeps until it. */
static void zvuk_throttle_wait(void) {
    uint64_t now = monotonic_ms();
    pthread_mutex_lock(&zvuk_throttle_mutex);
    uint64_t slot = zvuk_next_slot_ms > now ? zvuk_next_slot_ms : now;
    zvuk_next_slot_ms = slot + ZVUK_MIN_INTERVAL_MS;
    pthread_mutex_unlock(&zvuk_throttle_mutex);
    while (slot > now) {
        uint64_t left = slot - now;
        struct timespec ts = { (time_t) (left / 1000u), (long) (left % 1000u) * 1000000L };
        nanosleep(&ts, NULL);
        now = monotonic_ms();
    }
}

static bool add_header(http_request_t *req, const char *name, const char *value) {
    if (req->header_count >= HTTP_MAX_HEADERS) return false;
    http_header_t *h = &req->headers[req->header_count];
    snprintf(h->name, sizeof(h->name), "%s", name);
    if ((size_t) snprintf(h->value, sizeof(h->value), "%s", value) >= sizeof(h->value)) return false;
    req->header_count++;
    return true;
}

static void set_api_message(zvuk_error_t *err, const cJSON *json, int status) {
    const cJSON *message = json ? cJSON_GetObjectItemCaseSensitive(json, "message") : NULL;
    if (cJSON_IsString(message) && message->valuestring && message->valuestring[0])
        zvuk_error_set(err, ZVUK_ERR_API, status, message->valuestring);
    else
        zvuk_error_set(err, ZVUK_ERR_HTTP, status, NULL);
}

/* Applies the error precedence the web client documents: transport error,
 * JSON `errors` even on HTTP 400, auth statuses, non-200, missing JSON. */
static bool interpret_response(bool transport_ok, const http_response_t *resp, cJSON **json_out, zvuk_error_t *err) {
    if (!transport_ok || (resp->error && resp->error[0])) {
        zvuk_error_set(err, ZVUK_ERR_NETWORK, 0, resp->error ? resp->error : "request");
        return false;
    }
    cJSON *json = NULL;
    if (resp->body && resp->body_len) json = cJSON_ParseWithLength((const char *) resp->body, resp->body_len);
    if (json) {
        const cJSON *errors = cJSON_GetObjectItemCaseSensitive(json, "errors");
        if (cJSON_IsArray(errors) && cJSON_GetArraySize(errors) > 0) {
            const cJSON *first = cJSON_GetArrayItem(errors, 0);
            const cJSON *message = cJSON_GetObjectItemCaseSensitive(first, "message");
            zvuk_error_set(err, ZVUK_ERR_API, resp->status,
                           cJSON_IsString(message) && message->valuestring ? message->valuestring : "error");
            cJSON_Delete(json);
            return false;
        }
    }
    if (resp->status == 401 || resp->status == 403) {
        cJSON_Delete(json);
        zvuk_error_set(err, ZVUK_ERR_AUTH, resp->status, NULL);
        return false;
    }
    if (resp->status != 200) {
        set_api_message(err, json, resp->status);
        cJSON_Delete(json);
        return false;
    }
    if (!json) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    *json_out = json;
    return true;
}

static bool zvuk_http_json(http_method_t method, const char *url, const char *body, size_t body_len,
                           const char *content_type, cJSON **json_out, zvuk_error_t *err) {
    if (json_out) *json_out = NULL;
    char token[ZVUK_TOKEN_MAX];
    if (!zvuk_token_read(token, sizeof(token))) {
        zvuk_error_set(err, ZVUK_ERR_NO_TOKEN, 0, NULL);
        return false;
    }
    zvuk_throttle_wait();
    http_request_t req = { 0 };
    http_response_t resp = { 0 };
    snprintf(req.url, sizeof(req.url), "%s", url);
    req.method = method;
    req.verify_tls = true;
    req.connect_timeout_ms = ZVUK_CONNECT_TIMEOUT_MS;
    req.read_timeout_ms = ZVUK_READ_TIMEOUT_MS;
    req.total_timeout_ms = ZVUK_TOTAL_TIMEOUT_MS;
    req.max_response_bytes = ZVUK_MAX_RESPONSE_BYTES;
    req.redirect_limit = ZVUK_REDIRECT_LIMIT;
    req.body = (const uint8_t *) body;
    req.body_len = body_len;
    req.content_type = content_type;
    bool headers_ok = add_header(&req, "X-Auth-Token", token) &&
                      add_header(&req, "Accept", "application/json, text/plain, */*") &&
                      add_header(&req, "Accept-Language", "ru-RU,ru;q=0.9,en;q=0.8") &&
                      add_header(&req, "Referer", "https://zvuk.com/") &&
                      add_header(&req, "Origin", "https://zvuk.com") &&
                      add_header(&req, "User-Agent", ZVUK_USER_AGENT);
    if (!headers_ok) {
        zvuk_error_set(err, ZVUK_ERR_HTTP, 0, "headers");
        return false;
    }
    bool ok = http_request_ex(&req, NULL, &resp);
    bool result = interpret_response(ok, &resp, json_out, err);
    http_response_free(&resp);
    return result;
}

bool zvuk_gql(const char *operation, const char *query, cJSON *variables, cJSON **data_out, zvuk_error_t *err) {
    if (data_out) *data_out = NULL;
    if (!variables) variables = cJSON_CreateObject();
    cJSON *root = cJSON_CreateObject();
    if (!variables || !root) {
        cJSON_Delete(variables);
        cJSON_Delete(root);
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    cJSON_AddStringToObject(root, "operationName", operation);
    cJSON_AddItemToObject(root, "variables", variables);
    cJSON_AddStringToObject(root, "query", query);
    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!payload) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    cJSON *json = NULL;
    bool ok = zvuk_http_json(HTTP_METHOD_POST, ZVUK_API_URL, payload, strlen(payload), "application/json", &json, err);
    free(payload);
    if (!ok) return false;
    cJSON *data = cJSON_GetObjectItemCaseSensitive(json, "data");
    if (cJSON_IsObject(data)) data = cJSON_DetachItemFromObjectCaseSensitive(json, "data");
    else data = NULL;
    cJSON_Delete(json);
    if (!data) data = cJSON_CreateObject();
    if (!data) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    *data_out = data;
    return true;
}

bool zvuk_tiny_get(const char *url, cJSON **result_out, zvuk_error_t *err) {
    if (result_out) *result_out = NULL;
    cJSON *json = NULL;
    if (!zvuk_http_json(HTTP_METHOD_GET, url, NULL, 0, NULL, &json, err)) return false;
    cJSON *result = cJSON_GetObjectItemCaseSensitive(json, "result");
    if (cJSON_IsObject(result)) result = cJSON_DetachItemFromObjectCaseSensitive(json, "result");
    else result = NULL;
    cJSON_Delete(json);
    if (!result) result = cJSON_CreateObject();
    if (!result) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    *result_out = result;
    return true;
}
