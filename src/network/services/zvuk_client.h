#ifndef ZVUK_CLIENT_H
#define ZVUK_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"

/* Transport for the unofficial zvuk.com client: token lookup, browser-like
 * headers required by the site's filtering proxy, request throttling and the
 * GraphQL/tiny JSON envelope handling. Higher-level queries live in zvuk_api. */

#define ZVUK_TOKEN_MAX 256
#define ZVUK_API_URL "https://zvuk.com/api/v1/graphql"
#define ZVUK_GRID_URL "https://zvuk.com/api/tiny/grid/content?name=editorial_playlist&ranker_enabled=true"

typedef enum {
    ZVUK_ERR_NONE = 0,
    ZVUK_ERR_NO_TOKEN,
    ZVUK_ERR_AUTH,
    ZVUK_ERR_NETWORK,
    ZVUK_ERR_HTTP,
    ZVUK_ERR_JSON,
    ZVUK_ERR_API,
    ZVUK_ERR_NO_STREAM,
    ZVUK_ERR_BAD_CONTENT
} zvuk_error_kind_t;

typedef struct {
    zvuk_error_kind_t kind;
    int http_status;
    char detail[192];
} zvuk_error_t;

void zvuk_error_set(zvuk_error_t *err, zvuk_error_kind_t kind, int http_status, const char *detail);
/* An error whose detail is already the user-facing Russian message. */
void zvuk_error_set_text(zvuk_error_t *err, const char *text);
/* User-facing Russian text for `err` (never empty). */
void zvuk_error_text(const zvuk_error_t *err, char *out, size_t size);
/* Short machine reason ("auth", "network", "unavailable") for UI hints. */
const char *zvuk_error_reason(const zvuk_error_t *err);

/* Reads the token: <SD>/Zvuk/token.txt (trimmed) wins over the saved setting.
 * Never logs the value. Returns false when neither holds a non-empty token. */
bool zvuk_token_read(char *out, size_t size);
/* True when <SD>/Zvuk/token.txt exists and is non-empty (overrides settings). */
bool zvuk_token_file_present(void);

/* Runs one GraphQL request. Takes ownership of `variables` (may be NULL; a
 * fresh object is sent then). On success *data_out is the detached `data`
 * object (never NULL); caller frees it with cJSON_Delete. */
bool zvuk_gql(const char *operation, const char *query, cJSON *variables, cJSON **data_out, zvuk_error_t *err);

/* GETs a tiny-API endpoint; *result_out is the detached `result` object. */
bool zvuk_tiny_get(const char *url, cJSON **result_out, zvuk_error_t *err);

#endif
