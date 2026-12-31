#include "gui_settings_rating_tags.h"
#include "../application/gui.h"
#include "../text/i18n/i18n.h"
#include "../widgets/builders/screen_builders.h"
#include "../appearance/gui_theme.h"
#include "../shell/gui_notifications.h"
#include "../../library/metadata/db/metadata_db.h"
#include "../../library/metadata/tags/rating_tag_sync.h"
#include "../../library/metadata/scan/library_scan_storage.h"
#include <stdio.h>
#include <string.h>

static gui_popup_t rating_sync_popup;
static gui_busy_handle_t rating_sync_token;
static bool rating_sync_ui_active;
static int rating_sync_last_percent = -1;
static char rating_sync_last_detail[192];

static bool rating_sync_storage_ready(void) {
#ifndef HOST_BUILD
    if (!sd_card_root_is_mounted()) return false;
#endif
    return metadata_db_storage_current();
}

static void rating_sync_cancel_cb(void * user) {
    (void) user;
    rating_tag_sync_cancel();
}

static void rating_sync_finish(const rating_tag_sync_status_t * st) {
    rating_sync_ui_active = false;
    gui_busy_hide(rating_sync_token);
    rating_sync_token = 0;
    if (st->cancelled) show_info_toast(TR("Rating sync cancelled"));
    else if (st->songs_failed > 0) show_error_toast(TR("Some ratings could not be written"));
    else if (st->albums_total == 0) show_info_toast(TR("No rated albums"));
    else if (st->songs_unsupported > 0) show_info_toast(TR("Ratings written, some formats are not supported"));
    else show_info_toast(TR("Ratings written"));
}

static void rating_sync_start(void) {
    if (!rating_sync_storage_ready()) {
        show_error_toast(TR("No SD card"));
        return;
    }
    rating_tag_sync_status_t before;
    rating_tag_sync_status(&before);
    if (rating_sync_ui_active || before.full_active) {
        show_info_toast(TR("Rating sync is already running"));
        return;
    }
    if (!rating_tag_sync_all_start()) {
        show_error_toast(TR("Thread launch failed"));
        return;
    }
    rating_sync_ui_active = true;
    rating_sync_last_percent = -1;
    snprintf(rating_sync_last_detail, sizeof(rating_sync_last_detail), "%s", TR("Preparing albums..."));
    rating_sync_token = gui_busy_show(TR("Writing\nratings..."), TR("Preparing albums..."));
    gui_busy_set_progress(rating_sync_token, 0);
    gui_busy_set_cancel(rating_sync_token, rating_sync_cancel_cb, NULL);
}

static void rating_sync_confirm_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    gui_popup_hide(&rating_sync_popup);
    rating_sync_start();
}

static void rating_sync_popup_cancel_cb(lv_event_t * e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) gui_popup_hide(&rating_sync_popup);
}

static void rating_sync_popup_backdrop_cb(lv_event_t * e) {
    rating_sync_popup_cancel_cb(e);
}

void gui_settings_rating_tags_show_prompt(void) {
    if (!rating_sync_popup.popup) {
        rating_sync_popup.popup = build_confirm_popup(
            TR("Write album ratings to tags?"), LV_LABEL_LONG_WRAP, NULL,
            TR("Writes each rated album's stars into the tags of its songs. Rating tags already in files are overwritten. This may take a while."),
            TR("Write"), accent_lv_color(), rating_sync_confirm_cb, NULL,
            TR("Cancel"), accent_lv_color(), rating_sync_popup_cancel_cb, NULL,
            rating_sync_popup_backdrop_cb, &rating_sync_popup.backdrop);
    }
    gui_popup_show(&rating_sync_popup);
}

static void rating_sync_update_progress(const rating_tag_sync_status_t * st) {
    int percent = st->albums_total > 0 ? (int) ((int64_t) st->albums_done * 100 / st->albums_total) : 0;
    if (percent > 100) percent = 100;
    if (percent != rating_sync_last_percent) {
        rating_sync_last_percent = percent;
        gui_busy_set_progress(rating_sync_token, percent);
    }
    char detail[192];
    if (st->albums_total > 0)
        snprintf(detail, sizeof(detail), TR("Albums: %d of %d\nFiles updated: %d"),
                 st->albums_done, st->albums_total, st->songs_changed);
    else snprintf(detail, sizeof(detail), "%s", TR("Preparing albums..."));
    if (strcmp(detail, rating_sync_last_detail) != 0) {
        snprintf(rating_sync_last_detail, sizeof(rating_sync_last_detail), "%s", detail);
        gui_busy_set_detail(rating_sync_token, detail);
    }
}

void gui_settings_rating_tags_poll(void) {
    if (!rating_sync_ui_active) return;
    rating_tag_sync_status_t st;
    rating_tag_sync_status(&st);
    if (!st.full_active) {
        rating_sync_finish(&st);
        return;
    }
    rating_sync_update_progress(&st);
}

void gui_settings_rating_tags_teardown(void) {
    if (rating_sync_ui_active) {
        rating_tag_sync_cancel();
        gui_busy_hide(rating_sync_token);
        rating_sync_ui_active = false;
    }
    rating_sync_token = 0;
    rating_sync_last_percent = -1;
    rating_sync_last_detail[0] = '\0';
    gui_popup_teardown(&rating_sync_popup);
}
