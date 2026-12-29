#ifndef ZVUK_RESOLVE_H
#define ZVUK_RESOLVE_H

#include <stdbool.h>
#include <stddef.h>
#include "../remote_track.h"
#include "../../network/services/zvuk_api.h"

/* Provider name used in remote_track_meta_t and "remote://zvuk/<key>" paths. */
#define ZVUK_PROVIDER "zvuk"
/* Non-zero sentinel resolver owner for tracks published by the built-in Zvuk
 * resolver; never dereferenced (only compared like the Lua-state tokens). */
#define ZVUK_RESOLVER_OWNER ((uintptr_t) 0x5A56554Bu)

/* Track ids for books/podcasts need a separate stream query on the server, so
 * the media kind is encoded in the remote track key instead of extra table
 * fields: "chapter:<id>" and "episode:<id>", plain "<id>" for music. */
bool zvuk_track_key_make(const zvuk_track_t *track, char *out, size_t size);
/* Splits a key from remote_track_meta_t.track_id; media_id is always written
 * (the key itself for plain music). */
void zvuk_track_key_parse(const char *key, char *media_id, size_t size, bool *spoken);

/* Fills a remote_track_meta_t entry (minus pre-resolved stream fields) for
 * queue submission via gui_plugin_play_remote_tracks(). */
void zvuk_track_fill_meta(const zvuk_track_t *track, remote_track_meta_t *meta);

/* UI-thread pump: hands queued Zvuk stream requests to the background worker.
 * Called before the Lua remote_stream poller so it never sees Zvuk requests. */
void zvuk_resolve_poll(void);
/* Stops and joins the worker thread; safe to call more than once. */
void zvuk_resolve_shutdown(void);

/* Blocking resolve for callers that need the URL right now (e.g. the first
 * track of a queue for instant start). Returns false and fills `err` (which
 * may be NULL) on failure. */
bool zvuk_resolve_sync(const char *track_key, int quality, remote_track_meta_t *meta, zvuk_error_t *err);

#endif
