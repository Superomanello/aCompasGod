#include "gui_video_list.h"
#include "gui_video_play.h"
#include "../text/i18n/i18n.h"
#include "../shell/gui_navigation.h"
#include "../widgets/builders/screen_builders.h"
#include "../../core/device/app_registry.h"
#include "../../core/persistence/storage_paths.h"
#include "../../video/video.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

/* Где лежат фильмы: папка Video рядом с Music на карте памяти. */
#define VIDEO_DIR_NAME "Video"
#define VIDEO_NAME_MAX 256

typedef struct {
    char name[VIDEO_NAME_MAX]; /* имя файла с расширением */
} video_entry_t;

static lv_obj_t * video_list_screen;
static lv_obj_t * video_list_title;
static lv_obj_t * video_list_box;

/* Показанный список. Строки хранят индекс, а не указатель: массив
 * пересоздаётся, и указатель на его элемент стал бы висячим. */
static video_entry_t * video_entries;
static int video_entry_count;

static int video_by_name(const void * a, const void * b) {
    return strcasecmp(((const video_entry_t *) a)->name, ((const video_entry_t *) b)->name);
}

static const char * video_dir(void) {
    return APP_SD_ROOT "/" VIDEO_DIR_NAME;
}

/* Карта считается вставленной, только если она смонтирована: иначе пустой
 * слот показывался бы как пустая папка. */
static bool video_card_available(void) {
#ifdef HOST_BUILD
    return access(APP_SD_ROOT, F_OK) == 0;
#else
    FILE * f = fopen("/proc/mounts", "r");
    if (!f) return false;
    char line[512];
    bool found = false;
    while (!found && fgets(line, sizeof(line), f)) {
        char dev[256], dir[256];
        if (sscanf(line, "%255s %255s", dev, dir) == 2 &&
            (strcmp(dir, SD_DEVICE_MOUNT) == 0 || strcmp(dir, "/usr/data/mnt/sd_0") == 0))
            found = true;
    }
    fclose(f);
    return found;
#endif
}

static void video_entries_clear(void) {
    free(video_entries);
    video_entries = NULL;
    video_entry_count = 0;
}

/* Папка читается при каждом показе экрана: карту могли наполнить в другом
 * месте или вынуть. */
static void scan_videos(void) {
    video_entries_clear();
    DIR * dir = opendir(video_dir());
    if (!dir) return;

    int cap = 0;
    struct dirent * de;
    while ((de = readdir(dir)) != NULL) {
        if (de->d_name[0] == '.' || !video_is_video_file(de->d_name)) continue;
        if (video_entry_count == cap) {
            int grown = cap ? cap * 2 : 32;
            video_entry_t * bigger = realloc(video_entries, (size_t) grown * sizeof(*video_entries));
            if (!bigger) break;
            video_entries = bigger;
            cap = grown;
        }
        snprintf(video_entries[video_entry_count].name,
                 sizeof(video_entries[video_entry_count].name), "%s", de->d_name);
        video_entry_count++;
    }
    closedir(dir);

    if (video_entry_count > 1)
        qsort(video_entries, (size_t) video_entry_count, sizeof(*video_entries), video_by_name);
}

static void video_row_cb(lv_event_t * e);

/* Строка списка в общем виде экранов Compas: карточка с текстом в две
 * строки и нажатием по всей ширине. */
static void add_video_row(lv_obj_t * list, int index, const char * title) {
    lv_obj_t * row = lv_obj_create(list);
    lv_obj_set_size(row, LIST_ROW_WIDTH, ui_list_row_height());
    lv_obj_add_style(row, &native_row_min_style, 0);
    lv_obj_set_style_radius(row, LIST_ROW_RADIUS, 0);
    lv_obj_add_style(row, &pill_row_bg_style, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t * label = lv_label_create(row);
    lv_label_set_text(label, title);
    lv_obj_add_style(label, &style_theme_text_primary, 0);
    lv_obj_set_style_text_font(label, &LIST_ROW_FONT, 0);
    const int32_t label_w = ui_row_label_width(row, LIST_ROW_WIDTH, LIST_ROW_LABEL_INSET,
                                                LIST_ROW_LABEL_INSET);
    lv_obj_set_width(label, label_w);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_LEFT, 0);
    ui_row_fit_label_bounded(row, label, &LIST_ROW_FONT, LIST_ROW_WIDTH, LIST_ROW_LABEL_INSET,
                             label_w, 2);

    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row, video_row_cb, LV_EVENT_CLICKED, (void *) (intptr_t) index);
}

static void video_row_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    int index = (int) (intptr_t) lv_event_get_user_data(e);
    if (index < 0 || index >= video_entry_count || !video_entries) return;

    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", video_dir(), video_entries[index].name);
    gui_video_play_open(path);
}

static void populate_videos(void) {
    lv_obj_clean(video_list_box);
    for (int i = 0; i < video_entry_count; i++) {
        /* Имя без расширения: у всех строк был бы один и тот же хвост. */
        char shown[VIDEO_NAME_MAX];
        snprintf(shown, sizeof(shown), "%s", video_entries[i].name);
        char * dot = strrchr(shown, '.');
        if (dot && dot != shown) *dot = '\0';
        add_video_row(video_list_box, i, shown);
    }
    if (video_entry_count > 0) return;

    if (video_card_available()) {
        build_list_message(video_list_box, TR("No videos found"),
                           TR("Add video files to the Video folder on the SD card."));
    } else {
        build_list_message(video_list_box, TR("No SD card"),
                           TR("Insert an SD card with video files."));
    }
}

static void video_list_loaded_cb(lv_event_t * e) {
    (void) e;
    scan_videos();
    populate_videos();
}

void gui_video_list_init(void) {
    if (video_list_screen) return;
    video_list_screen = build_subsonic_list_screen(TR("Video"), &video_list_title,
                                                   &video_list_box);
    lv_obj_add_event_cb(video_list_screen, video_list_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
}

void gui_video_list_teardown(void) {
    video_entries_clear();
    video_list_title = NULL;
    video_list_box = NULL;
    ui_delete(&video_list_screen);
}

lv_obj_t * gui_video_list_get_screen(void) {
    return video_list_screen;
}

void gui_video_list_open(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED || !video_list_screen) return;
    nav_push(video_list_screen);
}
