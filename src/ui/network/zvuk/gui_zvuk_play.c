#include "../../application/gui.h"
#include "../../player/screen/gui_player.h"
#include "gui_zvuk_internal.h"

#include <string.h>

/* Запуск очереди Звука: ссылки на треки копирует воркер запроса, поэтому
 * вызывающий может передать временный массив слота. */
void zvuk_play_start(const zvuk_track_t *tracks, int count, int start_index) {
    if (!tracks || count <= 0) return;
    if (start_index < 0) start_index = 0;
    if (start_index >= count) start_index = count - 1;
    zvuk_job_request_t req = {0};
    req.kind = ZVUK_JOB_PLAY;
    req.play_tracks = tracks;
    req.play_count = count;
    req.play_start = start_index;
    zvuk_job_start(&req);
}

bool zvuk_play_commit(zvuk_job_result_t *res) {
    if (!res || !res->play_metas || res->play_count <= 0) return false;
    /* Внешний ЦАП (Bluetooth/USB) уже показал причину отказа тостом. */
    if (!gui_player_local_playback_allowed()) return true;
    gui_plugin_play_remote_tracks(res->play_metas, res->play_count, res->play_start);
    return true;
}
