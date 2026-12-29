#include "zvuk_api_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Enough for the numeric chapter prefix or the "YYYY-MM-DD · " date prefix. */
#define ZVUK_TITLE_LABEL_MAX (ZVUK_TITLE_MAX + 32)

static const char BOOK_Q[] =
    "query zvukBook($ids: [ID!]!) {\n"
    "  getBooks(ids: $ids) {\n"
    "    title fullDuration description image { src }\n"
    "    bookAuthors { rname } performers { rname }\n"
    "    chapters { __typename id title duration availability position }\n"
    "  }\n"
    "}";

static const char PODCAST_Q[] =
    "query zvukPodcast($ids: [ID!]!) {\n"
    "  getPodcasts(ids: $ids) {\n"
    "    title description image { src }\n"
    "    authors { name } episodes { id publicationDate }\n"
    "  }\n"
    "}";

static const char EPISODES_Q[] =
    "query zvukEpisodes($ids: [ID!]!) {\n"
    "  getEpisodes(ids: $ids) {\n"
    "    __typename id title duration availability publicationDate image { src }\n"
    "    podcast { id title image { src } authors { name } }\n"
    "  }\n"
    "}";

void zvuk_spoken_work_free(zvuk_spoken_work_t *work) {
    if (!work) return;
    zvuk_track_list_free(&work->tracks);
    memset(work, 0, sizeof(*work));
}

static cJSON *single_id_vars(const char *id) {
    cJSON *vars = cJSON_CreateObject();
    cJSON *arr = vars ? cJSON_AddArrayToObject(vars, "ids") : NULL;
    if (!arr) {
        cJSON_Delete(vars);
        return NULL;
    }
    cJSON_AddItemToArray(arr, cJSON_CreateString(id));
    return vars;
}

/* ---- Audiobook --------------------------------------------------------- */

typedef struct {
    const cJSON *node;
    int pos;
    char id[ZVUK_ID_MAX];
} chapter_ref_t;

static int chapter_cmp(const void *a, const void *b) {
    int pa = ((const chapter_ref_t *) a)->pos;
    int pb = ((const chapter_ref_t *) b)->pos;
    return (pa > pb) - (pa < pb);
}

/* Applies "Имя · Читает: Имя" style author string. */
static void format_book_authors(const cJSON *book, char *out, size_t size) {
    char authors[ZVUK_ARTISTS_MAX];
    char performers[ZVUK_ARTISTS_MAX];
    zvuk_join_names(zvuk_jarr(book, "bookAuthors"), "rname", ", ", authors, sizeof(authors));
    zvuk_join_names(zvuk_jarr(book, "performers"), "rname", ", ", performers, sizeof(performers));
    char tmp[2 * ZVUK_ARTISTS_MAX + 32];
    if (performers[0]) snprintf(tmp, sizeof(tmp), "%s%sЧитает: %s", authors, authors[0] ? " · " : "", performers);
    else snprintf(tmp, sizeof(tmp), "%s", authors);
    zvuk_copy_utf8(out, size, tmp);
}

static bool collect_chapters(const cJSON *chapters, chapter_ref_t **out_refs, int *out_count) {
    int count = 0;
    const cJSON *ch;
    cJSON_ArrayForEach(ch, chapters) {
        if (!cJSON_IsObject(ch)) continue;
        const char *tn = zvuk_jstr(ch, "__typename");
        if (!tn || strcmp(tn, "Chapter") != 0) continue;
        char id[ZVUK_ID_MAX];
        zvuk_copy_id(ch, id, sizeof(id));
        if (!id[0] || !zvuk_jstr(ch, "title")) continue;
        count++;
    }
    if (count == 0) {
        *out_refs = NULL;
        *out_count = 0;
        return true;
    }
    if (count > ZVUK_LIST_MAX) count = ZVUK_LIST_MAX;
    chapter_ref_t *refs = calloc((size_t) count, sizeof(*refs));
    if (!refs) return false;
    int n = 0;
    int seen = 0;
    cJSON_ArrayForEach(ch, chapters) {
        if (n >= count || seen >= ZVUK_LIST_MAX) break;
        if (!cJSON_IsObject(ch)) continue;
        const char *tn = zvuk_jstr(ch, "__typename");
        if (!tn || strcmp(tn, "Chapter") != 0) continue;
        char id[ZVUK_ID_MAX];
        zvuk_copy_id(ch, id, sizeof(id));
        if (!id[0] || !zvuk_jstr(ch, "title")) continue;
        double pos_value = zvuk_jnum(ch, "position", -1);
        int pos = pos_value < 0 ? -1 : (int) pos_value;
        /* Duplicate positions or ids mean the table of contents is corrupt. */
        if (pos < 0) { free(refs); return false; }
        for (int i = 0; i < n; ++i) {
            if (refs[i].pos == pos || strcmp(refs[i].id, id) == 0) { free(refs); return false; }
        }
        refs[n].node = ch;
        refs[n].pos = pos;
        snprintf(refs[n].id, sizeof(refs[n].id), "%s", id);
        n++;
        seen++;
    }
    qsort(refs, (size_t) n, sizeof(*refs), chapter_cmp);
    *out_refs = refs;
    *out_count = n;
    return true;
}

bool zvuk_api_book(const char *id, zvuk_spoken_work_t *work, zvuk_error_t *err) {
    if (!work || !id || !id[0]) return false;
    memset(work, 0, sizeof(*work));
    cJSON *vars = single_id_vars(id);
    if (!vars) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    cJSON *data = NULL;
    if (!zvuk_gql("zvukBook", BOOK_Q, vars, &data, err)) return false;
    const cJSON *list = zvuk_jarr(data, "getBooks");
    const cJSON *book = list ? cJSON_GetArrayItem(list, 0) : NULL;
    if (!cJSON_IsObject(book)) {
        cJSON_Delete(data);
        zvuk_error_set_text(err, "Книга не найдена");
        return false;
    }
    const char *title = zvuk_jstr(book, "title");
    zvuk_copy_utf8(work->title, sizeof(work->title), title && title[0] ? title : "Аудиокнига");
    format_book_authors(book, work->authors, sizeof(work->authors));
    zvuk_image_url(work->artwork, sizeof(work->artwork), zvuk_jobj(book, "image"));

    chapter_ref_t *refs = NULL;
    int count = 0;
    if (!collect_chapters(zvuk_jarr(book, "chapters"), &refs, &count)) {
        cJSON_Delete(data);
        zvuk_error_set_text(err, "Не удалось прочитать оглавление книги");
        return false;
    }
    if (count == 0) {
        cJSON_Delete(data);
        zvuk_error_set_text(err, "В книге нет глав");
        return false;
    }
    for (int i = 1; i < count; ++i) {
        if (refs[i].pos != refs[i - 1].pos + 1) {
            free(refs);
            cJSON_Delete(data);
            zvuk_error_set_text(err, "В оглавлении пропущены главы");
            return false;
        }
    }
    for (int i = 0; i < count; ++i) {
        const cJSON *ch = refs[i].node;
        zvuk_track_t t;
        memset(&t, 0, sizeof(t));
        snprintf(t.id, sizeof(t.id), "%s", refs[i].id);
        char label[ZVUK_TITLE_LABEL_MAX];
        snprintf(label, sizeof(label), "%02d. %s", i + 1, zvuk_jstr(ch, "title"));
        zvuk_copy_utf8(t.title, sizeof(t.title), label);
        zvuk_copy_utf8(t.artists, sizeof(t.artists), work->authors);
        zvuk_copy_utf8(t.album, sizeof(t.album), work->title);
        zvuk_copy_utf8(t.artwork, sizeof(t.artwork), work->artwork);
        double dur = zvuk_jnum(ch, "duration", 0);
        t.duration_s = dur > 0 ? (uint32_t) dur : 0;
        t.spoken = true;
        t.spoken_episode = false;
        t.has_flac = false;
        zvuk_track_list_push(&work->tracks, &t);
    }
    free(refs);
    cJSON_Delete(data);
    return true;
}

/* ---- Podcast ----------------------------------------------------------- */

typedef struct {
    char id[ZVUK_ID_MAX];
    char date[ZVUK_DATE_MAX];
    int order;
} episode_ref_t;

static int episode_cmp(const void *a, const void *b) {
    const episode_ref_t *ea = a;
    const episode_ref_t *eb = b;
    int c = strcmp(eb->date, ea->date); /* newest first */
    if (c != 0) return c;
    return (ea->order > eb->order) - (ea->order < eb->order);
}

typedef struct {
    zvuk_spoken_work_t *work;
    const char *show_authors;
} episode_ctx_t;

static void episode_cb(const cJSON *it, void *ctx) {
    episode_ctx_t *ec = ctx;
    const char *tn = zvuk_jstr(it, "__typename");
    if (!tn || strcmp(tn, "Episode") != 0) return;
    char id[ZVUK_ID_MAX];
    zvuk_copy_id(it, id, sizeof(id));
    if (!id[0]) return;
    const cJSON *pod = zvuk_jobj(it, "podcast");
    char author[ZVUK_ARTISTS_MAX];
    zvuk_join_names(zvuk_jarr(pod, "authors"), "name", ", ", author, sizeof(author));
    if (!author[0]) zvuk_copy_utf8(author, sizeof(author), ec->show_authors);
    const char *title = zvuk_jstr(it, "title");
    if (!title || !title[0]) title = "Выпуск";
    const char *date = zvuk_jstr(it, "publicationDate");
    char label[ZVUK_TITLE_LABEL_MAX];
    if (date && strlen(date) >= 10) snprintf(label, sizeof(label), "%.10s · %s", date, title);
    else snprintf(label, sizeof(label), "%s", title);
    zvuk_track_t t;
    memset(&t, 0, sizeof(t));
    snprintf(t.id, sizeof(t.id), "%s", id);
    zvuk_copy_utf8(t.title, sizeof(t.title), label);
    zvuk_copy_utf8(t.artists, sizeof(t.artists), author);
    const char *pod_title = zvuk_jstr(pod, "title");
    zvuk_copy_utf8(t.album, sizeof(t.album), pod_title && pod_title[0] ? pod_title : ec->work->title);
    zvuk_image_url(t.artwork, sizeof(t.artwork), zvuk_jobj(it, "image"));
    if (!t.artwork[0]) zvuk_copy_utf8(t.artwork, sizeof(t.artwork), ec->work->artwork);
    double dur = zvuk_jnum(it, "duration", 0);
    t.duration_s = dur > 0 ? (uint32_t) dur : 0;
    t.spoken = true;
    t.spoken_episode = true;
    t.has_flac = false;
    zvuk_track_list_push(&ec->work->tracks, &t);
}

bool zvuk_api_podcast(const char *id, zvuk_spoken_work_t *work, zvuk_error_t *err) {
    if (!work || !id || !id[0]) return false;
    memset(work, 0, sizeof(*work));
    cJSON *vars = single_id_vars(id);
    if (!vars) {
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    cJSON *data = NULL;
    if (!zvuk_gql("zvukPodcast", PODCAST_Q, vars, &data, err)) return false;
    const cJSON *list = zvuk_jarr(data, "getPodcasts");
    const cJSON *show = list ? cJSON_GetArrayItem(list, 0) : NULL;
    if (!cJSON_IsObject(show)) {
        cJSON_Delete(data);
        zvuk_error_set_text(err, "Подкаст не найден");
        return false;
    }
    const char *title = zvuk_jstr(show, "title");
    zvuk_copy_utf8(work->title, sizeof(work->title), title && title[0] ? title : "Подкаст");
    zvuk_join_names(zvuk_jarr(show, "authors"), "name", ", ", work->authors, sizeof(work->authors));
    zvuk_image_url(work->artwork, sizeof(work->artwork), zvuk_jobj(show, "image"));

    episode_ref_t *refs = NULL;
    int count = 0, cap = 0, order = 0;
    const cJSON *ep;
    cJSON_ArrayForEach(ep, zvuk_jarr(show, "episodes")) {
        order++;
        if (!cJSON_IsObject(ep)) continue;
        char eid[ZVUK_ID_MAX];
        zvuk_copy_id(ep, eid, sizeof(eid));
        if (!eid[0] || count >= ZVUK_LIST_MAX) continue;
        if (count == cap) {
            int ncap = cap ? cap * 2 : 32;
            if (ncap > ZVUK_LIST_MAX) ncap = ZVUK_LIST_MAX;
            episode_ref_t *grown = realloc(refs, sizeof(*refs) * (size_t) ncap);
            if (!grown) break;
            refs = grown;
            cap = ncap;
        }
        snprintf(refs[count].id, sizeof(refs[count].id), "%s", eid);
        const char *date = zvuk_jstr(ep, "publicationDate");
        zvuk_copy_utf8(refs[count].date, sizeof(refs[count].date), date ? date : "");
        refs[count].order = order;
        count++;
    }
    if (count == 0) {
        free(refs);
        cJSON_Delete(data);
        zvuk_error_set_text(err, "У подкаста нет выпусков");
        return false;
    }
    qsort(refs, (size_t) count, sizeof(*refs), episode_cmp);
    const char **ptrs = calloc((size_t) count, sizeof(*ptrs));
    if (!ptrs) {
        free(refs);
        cJSON_Delete(data);
        zvuk_error_set(err, ZVUK_ERR_JSON, 0, NULL);
        return false;
    }
    for (int i = 0; i < count; ++i) ptrs[i] = refs[i].id;
    episode_ctx_t ctx = { .work = work, .show_authors = work->authors };
    bool ok = zvuk_fetch_ids(ptrs, count, EPISODES_Q, "zvukEpisodes", "getEpisodes", episode_cb, &ctx, err);
    if (ok) zvuk_track_list_reorder(&work->tracks, ptrs, count);
    free(ptrs);
    free(refs);
    cJSON_Delete(data);
    if (!ok) {
        zvuk_spoken_work_free(work);
        return false;
    }
    if (work->tracks.count == 0) {
        zvuk_spoken_work_free(work);
        zvuk_error_set_text(err, "Выпуски недоступны");
        return false;
    }
    return true;
}
