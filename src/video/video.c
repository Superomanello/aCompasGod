#include "video.h"

#include <string.h>
#include <strings.h>

/* Расширения, которые показывает страница Video. Вне VIDEO_CORE: список
 * одинаков и с декодером, и без него. */
bool video_is_video_file(const char *name) {
    const char *dot = name ? strrchr(name, '.') : NULL;
    if (!dot) return false;
    static const char *const exts[] = {".mp4", ".m4v", ".mkv", ".avi", ".mov", ".mpg", ".mpeg"};
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        if (strcasecmp(dot, exts[i]) == 0) return true;
    }
    return false;
}

#ifndef VIDEO_CORE
#define VIDEO_CORE 0
#endif

#if !VIDEO_CORE

#include <stddef.h>

void video_set_output(int width, int height) {
    (void) width;
    (void) height;
}
bool video_start(const char *path, int64_t start_ms) {
    (void) path;
    (void) start_ms;
    return false;
}
void video_stop(void) {}
bool video_running(void) { return false; }
bool video_failed(void) { return true; }
const char *video_error(void) { return "video_cannot_open"; }
bool video_ended(void) { return false; }
void video_set_paused(bool paused) { (void) paused; }
bool video_paused(void) { return false; }
void video_seek_relative(int seconds) { (void) seconds; }
void video_seek_to(int64_t ms) { (void) ms; }
int64_t video_position_ms(void) { return 0; }
int64_t video_duration_ms(void) { return 0; }
const uint16_t *video_screen(void) { return NULL; }
bool video_present(uint16_t *into) {
    (void) into;
    return false;
}
bool video_repaint(uint16_t *into) {
    (void) into;
    return false;
}
bool video_turned(void) { return false; }
bool video_picture_area(int *x, int *y, int *w, int *h) {
    (void) x;
    (void) y;
    (void) w;
    (void) h;
    return false;
}

#else

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include <sys/resource.h>
#include <sys/syscall.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/pixdesc.h>

#include "../audio/output/audio_output.h"
#include "../ui/plugins/external_session_audio.h"

/* Сколько звука держится в буфере: на столько декодер опережает картинку.
 * Глубина достаточна для медленного кадра (худший измеренный — 45 мс) и
 * мала, чтобы очередь кадров оставалась короткой. */
#define AUDIO_LEAD_MS 200
/* То же, когда задержка вывода складывается с буфером (Bluetooth): кадр
 * ждёт и запас, и задержку. */
#define AUDIO_LEAD_COUNTED_MS 200

/* Декодированные кадры, которым ещё не пора на экран. */
#define QUEUE_MAX 18

/* Ниже этого запаса звука декодер отстаёт, и картинка уступает звуку:
 * сначала B-кадры, затем всё кроме ключевых. Выше второго порога догоняет. */
#define SHED_BELOW_MS 70
#define SHED_ABOVE_MS 140
#define SHED_HOLD_MS 1000
#define SHED_WARMUP_MS 600

#define STATS_MS 10000

static pthread_t worker;
static bool thread_live;
static volatile bool stop_flag;
static volatile bool running_flag;
static volatile bool failed_flag;
static volatile bool ended_flag;
static volatile bool paused_flag;
static const char *volatile error_key = "video_cannot_open";

static char file_path[1024];

static int out_w = 480, out_h = 800;
static uint16_t *screen;

/* Запрошенное страницей перемещение, ещё не выполненное. Относительные
 * шаги суммируются: три нажатия +10 до пробуждения потока — один seek на 30 с. */
static pthread_mutex_t seek_lock = PTHREAD_MUTEX_INITIALIZER;
static int seek_pending_s;
static int64_t seek_to_ms = -1;
static volatile bool seek_wanted;

static volatile int64_t duration_ms;
static volatile bool turned_flag;

/* ---- очередь и часы (под q_lock) ---- */

typedef struct {
    AVFrame *frame;
    int64_t pts_ms;
} queued_t;

static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static queued_t queue[QUEUE_MAX];
static int q_head, q_count;

/* Часы: "в этот момент играла такая позиция". Между привязками идут по
 * монотонным часам. Со звуком привязка обновляется на каждой записи — от
 * записанного минус то, что ещё держит карта, — и часы не убегают вперёд
 * последнего записанного сэмпла. */
static bool have_audio;
static bool clock_valid;
static bool clock_uncapped;
static int64_t anchor_pts_ms;
static int64_t anchor_mono_ms;
static int64_t clock_limit_ms;
static int64_t clock_last_ms;

/* Счётчики кадров для строки статистики раз в десять секунд. */
static unsigned stat_shown, stat_late, stat_overflow;

/* Показать следующий кадр, что бы ни говорили часы: первый после seek,
 * чтобы перемотка на паузе двигала картинку. */
static bool show_next;

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int64_t clock_now_locked(void) {
    if (!clock_valid || paused_flag) return clock_last_ms;
    int64_t now = anchor_pts_ms + (mono_ms() - anchor_mono_ms);
    if (have_audio && !clock_uncapped && now > clock_limit_ms) now = clock_limit_ms;
    if (now > clock_last_ms) clock_last_ms = now; /* никогда назад между привязками */
    return clock_last_ms;
}

static void clock_anchor(int64_t pts_ms, int64_t limit_ms) {
    pthread_mutex_lock(&q_lock);
    anchor_pts_ms = pts_ms;
    anchor_mono_ms = mono_ms();
    clock_limit_ms = limit_ms;
    if (!clock_valid) {
        clock_last_ms = pts_ms; /* свежий старт может быть раньше прошлой позиции */
        clock_valid = true;
    }
    pthread_mutex_unlock(&q_lock);
}

/* Останавливает часы на месте до следующей привязки. */
static void clock_hold(void) {
    pthread_mutex_lock(&q_lock);
    clock_now_locked();
    clock_valid = false;
    pthread_mutex_unlock(&q_lock);
}

static void queue_clear(void) {
    pthread_mutex_lock(&q_lock);
    while (q_count > 0) {
        av_frame_free(&queue[q_head].frame);
        q_head = (q_head + 1) % QUEUE_MAX;
        q_count--;
    }
    q_head = 0;
    pthread_mutex_unlock(&q_lock);
}

/* Забирает владение кадром. Полная очередь теряет самый старый кадр:
 * она полна, потому что интерфейс не успевает, а старый он выбросил бы следующим. */
static void queue_push(AVFrame *frame, int64_t pts_ms) {
    pthread_mutex_lock(&q_lock);
    if (q_count == QUEUE_MAX) {
        av_frame_free(&queue[q_head].frame);
        q_head = (q_head + 1) % QUEUE_MAX;
        q_count--;
        stat_overflow++;
    }
    int tail = (q_head + q_count) % QUEUE_MAX;
    queue[tail].frame = frame;
    queue[tail].pts_ms = pts_ms;
    q_count++;
    pthread_mutex_unlock(&q_lock);
}

static int queue_count(void) {
    pthread_mutex_lock(&q_lock);
    int n = q_count;
    pthread_mutex_unlock(&q_lock);
    return n;
}

/* ---- YUV 4:2:0 -> RGB565 таблицами, BT.601 ---- */

static int32_t tab_y[256], tab_rv[256], tab_gu[256], tab_gv[256], tab_bu[256];
#define CLAMP_OFF 512
static uint16_t pack_r[CLAMP_OFF * 2 + 256], pack_g[CLAMP_OFF * 2 + 256], pack_b[CLAMP_OFF * 2 + 256];
static bool tables_ready;

static void tables_init(bool full_range) {
    for (int i = 0; i < 256; i++) {
        if (full_range) {
            tab_y[i] = i;
            tab_rv[i] = (int32_t) (1.402 * (i - 128));
            tab_gu[i] = (int32_t) (-0.344 * (i - 128));
            tab_gv[i] = (int32_t) (-0.714 * (i - 128));
            tab_bu[i] = (int32_t) (1.772 * (i - 128));
        } else {
            tab_y[i] = (int32_t) (1.164 * (i - 16));
            tab_rv[i] = (int32_t) (1.596 * (i - 128));
            tab_gu[i] = (int32_t) (-0.392 * (i - 128));
            tab_gv[i] = (int32_t) (-0.813 * (i - 128));
            tab_bu[i] = (int32_t) (2.017 * (i - 128));
        }
    }
    for (int i = 0; i < CLAMP_OFF * 2 + 256; i++) {
        int v = i - CLAMP_OFF;
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        pack_r[i] = (uint16_t) ((v >> 3) << 11);
        pack_g[i] = (uint16_t) ((v >> 2) << 5);
        pack_b[i] = (uint16_t) (v >> 3);
    }
}

#define PIXEL(yv, rr, gg, bb) \
    (uint16_t) (pack_r[CLAMP_OFF + (yv) + (rr)] | pack_g[CLAMP_OFF + (yv) + (gg)] | pack_b[CLAMP_OFF + (yv) + (bb)])

static bool fits_upright(int w, int h) { return w <= out_w && h <= out_h; }
static bool fits_turned(int w, int h) { return w <= out_h && h <= out_w; }

static bool shown_turned(int w, int h) {
    if (w > h) return fits_turned(w, h);
    return !fits_upright(w, h);
}

/* Где на панели оказался последний конвертированный кадр. Пишется и
 * читается в потоке интерфейса, как и само изображение. */
static int pic_x, pic_y, pic_w, pic_h;

static void convert_upright(const AVFrame *f, uint16_t *dst) {
    int w = f->width & ~1, h = f->height & ~1;
    int off_x = ((out_w - w) / 2) & ~1;
    int off_y = ((out_h - h) / 2) & ~1;
    pic_x = off_x, pic_y = off_y, pic_w = w, pic_h = h;

    for (int y = 0; y < h; y += 2) {
        const uint8_t *y0 = f->data[0] + (ptrdiff_t) y * f->linesize[0];
        const uint8_t *y1 = y0 + f->linesize[0];
        const uint8_t *u = f->data[1] + (ptrdiff_t) (y / 2) * f->linesize[1];
        const uint8_t *v = f->data[2] + (ptrdiff_t) (y / 2) * f->linesize[2];
        uint16_t *d0 = dst + (size_t) (off_y + y) * out_w + off_x;
        uint16_t *d1 = d0 + out_w;

        for (int x = 0; x < w; x += 2) {
            int rr = tab_rv[*v], gg = tab_gu[*u] + tab_gv[*v], bb = tab_bu[*u];
            int a = tab_y[y0[0]], b = tab_y[y0[1]], c = tab_y[y1[0]], e = tab_y[y1[1]];
            d0[0] = PIXEL(a, rr, gg, bb);
            d0[1] = PIXEL(b, rr, gg, bb);
            d1[0] = PIXEL(c, rr, gg, bb);
            d1[1] = PIXEL(e, rr, gg, bb);
            y0 += 2, y1 += 2, d0 += 2, d1 += 2, u++, v++;
        }
    }
}

/* Четверть оборота: столбец исходника становится строкой изображения,
 * читается снизу вверх, так что верх фильма оказывается у правого края.
 * Полосами по BAND строк исходника: чтение всей колонки сразу промахивается
 * мимо кеша на каждой строке плоскости. */
static void convert_turned(const AVFrame *f, uint16_t *dst) {
    int w = f->width & ~1, h = f->height & ~1;
    int off_x = ((out_w - h) / 2) & ~1;
    int off_y = ((out_h - w) / 2) & ~1;
    pic_x = off_x, pic_y = off_y, pic_w = h, pic_h = w;
    ptrdiff_t ls = f->linesize[0], lsu = f->linesize[1], lsv = f->linesize[2];

    enum { BAND = 32 };
    for (int i0 = 0; i0 < h; i0 += BAND) {
        int i1 = i0 + BAND < h ? i0 + BAND : h;
        for (int sx = 0; sx < w; sx += 2) {
            uint16_t *d0 = dst + (size_t) (off_y + sx) * out_w + off_x + i0;
            uint16_t *d1 = d0 + out_w;
            const uint8_t *yp = f->data[0] + (ptrdiff_t) (h - 1 - i0) * ls + sx;
            const uint8_t *up = f->data[1] + (ptrdiff_t) (h / 2 - 1 - i0 / 2) * lsu + sx / 2;
            const uint8_t *vp = f->data[2] + (ptrdiff_t) (h / 2 - 1 - i0 / 2) * lsv + sx / 2;

            for (int i = i0; i < i1; i += 2) {
                int rr = tab_rv[*vp], gg = tab_gu[*up] + tab_gv[*vp], bb = tab_bu[*up];
                const uint8_t *yq = yp - ls;
                int a = tab_y[yp[0]], b = tab_y[yp[1]], c = tab_y[yq[0]], e = tab_y[yq[1]];
                d0[0] = PIXEL(a, rr, gg, bb);
                d1[0] = PIXEL(b, rr, gg, bb);
                d0[1] = PIXEL(c, rr, gg, bb);
                d1[1] = PIXEL(e, rr, gg, bb);
                d0 += 2, d1 += 2;
                yp -= 2 * ls, up -= lsu, vp -= lsv;
            }
        }
    }
}

const uint16_t *video_screen(void) { return screen; }

/* Последний показанный кадр для повторной отрисовки (video_repaint). */
static AVFrame *held;

static void convert(const AVFrame *f, uint16_t *dst) {
    if (!tables_ready) {
        tables_init(f->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P);
        tables_ready = true;
    }
    if (shown_turned(f->width, f->height)) {
        convert_turned(f, dst);
    } else {
        convert_upright(f, dst);
    }
}

bool video_repaint(uint16_t *into) {
    if (!screen || !held) return false;
    convert(held, into ? into : screen);
    return true;
}

bool video_present(uint16_t *into) {
    if (!screen) return false;
    AVFrame *take = NULL;

    pthread_mutex_lock(&q_lock);
    int64_t now = clock_now_locked();
    if (show_next) {
        if (q_count > 0) {
            show_next = false;
            take = queue[q_head].frame;
        }
    } else if (clock_valid && !paused_flag) {
        /* Кадр, у которого уже готов следующий, опоздал: конвертировать его
         * — потратить 14 мс впустую. */
        while (q_count >= 2 && queue[(q_head + 1) % QUEUE_MAX].pts_ms <= now) {
            av_frame_free(&queue[q_head].frame);
            q_head = (q_head + 1) % QUEUE_MAX;
            q_count--;
            stat_late++;
        }
        if (q_count > 0 && queue[q_head].pts_ms <= now + 4) take = queue[q_head].frame;
    }
    if (take) {
        queue[q_head].frame = NULL;
        q_head = (q_head + 1) % QUEUE_MAX;
        q_count--;
        stat_shown++;
    }
    pthread_mutex_unlock(&q_lock);

    if (!take) return false;

    convert(take, into ? into : screen);
    av_frame_free(&held);
    held = take;
    return true;
}

/* ---- звук ---- */

static int16_t *pcm_buf;
static int pcm_cap; /* в кадрах */

/* Что бы ни выдал декодер — чередующийся 16-битный стереозвук: единственный
 * формат, в котором открывается вывод. Из более двух каналов берутся первые
 * два (front left/right). */
static int to_s16_stereo(const AVFrame *f) {
    int n = f->nb_samples;
    int ch = f->ch_layout.nb_channels;
    if (n <= 0 || ch <= 0) return 0;
    if (n > pcm_cap) {
        int16_t *grown = realloc(pcm_buf, (size_t) n * 2 * sizeof(int16_t));
        if (!grown) return 0;
        pcm_buf = grown;
        pcm_cap = n;
    }

    int right = ch > 1 ? 1 : 0;
    int16_t *out = pcm_buf;

    switch (f->format) {
        case AV_SAMPLE_FMT_S16P: {
            const int16_t *l = (const int16_t *) f->data[0], *r = (const int16_t *) f->data[right];
            for (int i = 0; i < n; i++) {
                *out++ = l[i];
                *out++ = r[i];
            }
            break;
        }
        case AV_SAMPLE_FMT_S16: {
            const int16_t *s = (const int16_t *) f->data[0];
            for (int i = 0; i < n; i++) {
                *out++ = s[i * ch];
                *out++ = s[i * ch + right];
            }
            break;
        }
        case AV_SAMPLE_FMT_S32P: {
            const int32_t *l = (const int32_t *) f->data[0], *r = (const int32_t *) f->data[right];
            for (int i = 0; i < n; i++) {
                *out++ = (int16_t) (l[i] >> 16);
                *out++ = (int16_t) (r[i] >> 16);
            }
            break;
        }
        case AV_SAMPLE_FMT_S32: {
            const int32_t *s = (const int32_t *) f->data[0];
            for (int i = 0; i < n; i++) {
                *out++ = (int16_t) (s[i * ch] >> 16);
                *out++ = (int16_t) (s[i * ch + right] >> 16);
            }
            break;
        }
        case AV_SAMPLE_FMT_FLTP: {
            const float *l = (const float *) f->data[0], *r = (const float *) f->data[right];
            for (int i = 0; i < n; i++) {
                float a = l[i] * 32767.0f, b = r[i] * 32767.0f;
                *out++ = (int16_t) (a > 32767.0f ? 32767.0f : a < -32768.0f ? -32768.0f : a);
                *out++ = (int16_t) (b > 32767.0f ? 32767.0f : b < -32768.0f ? -32768.0f : b);
            }
            break;
        }
        case AV_SAMPLE_FMT_FLT: {
            const float *s = (const float *) f->data[0];
            for (int i = 0; i < n; i++) {
                float a = s[i * ch] * 32767.0f, b = s[i * ch + right] * 32767.0f;
                *out++ = (int16_t) (a > 32767.0f ? 32767.0f : a < -32768.0f ? -32768.0f : a);
                *out++ = (int16_t) (b > 32767.0f ? 32767.0f : b < -32768.0f ? -32768.0f : b);
            }
            break;
        }
        default:
            return 0;
    }
    return n;
}

/* Фиксированный декодер для кодека, если FFmpeg его имеет: плавающие
 * декодеры по умолчанию на этом FPU в несколько раз дороже. */
static const AVCodec *audio_decoder_for(enum AVCodecID id) {
    const char *fixed = NULL;
    switch (id) {
        case AV_CODEC_ID_AAC: fixed = "aac_fixed"; break;
        case AV_CODEC_ID_MP3: fixed = "mp3"; break;
        case AV_CODEC_ID_MP2: fixed = "mp2"; break;
        case AV_CODEC_ID_AC3: fixed = "ac3_fixed"; break;
        default: break;
    }
    const AVCodec *codec = fixed ? avcodec_find_decoder_by_name(fixed) : NULL;
    return codec ? codec : avcodec_find_decoder(id);
}

/* ---- поток-работник ---- */

typedef struct {
    AVFormatContext *fmt;
    AVCodecContext *vdec, *adec;
    AVStream *vst, *ast;
    AVPacket *pkt;
    AVFrame *frame;
    int vs, as;
    int rate;
    int64_t start_ms;
    AVRational fr;
    bool audio_open;
    bool at_eof;
    bool was_paused;
    bool prime; /* декодировать один кадр, даже если стоит пауза */
    bool pace_by_count;
    int64_t audio_next_ms;
    int64_t video_next_ms;
    int64_t warm_since;
    int64_t shed_since;
    int shed;
    int in_hand;
    int silence_frames;
    int16_t *silence;
    int64_t stats_at;
    int64_t pace_since;
    int64_t pace_written;
    int64_t pace_credit_ms;
} worker_t;

static void fail(const char *key) {
    error_key = key;
    failed_flag = true;
}

static int64_t stream_ms(const AVStream *st, int64_t ts, int64_t start_ms) {
    if (ts == AV_NOPTS_VALUE) return -1;
    return av_rescale_q(ts, st->time_base, (AVRational) {1, 1000}) - start_ms;
}

/* Насколько выше интерфейса работает этот поток. Одно ядро, и на полном
 * экране фильм занимает его почти целиком. Уступать должна картинка:
 * пропущенный кадр — рывок, дыра в звуке — щелчок. */
#define WORKER_NICE (-4)

static void open_audio(worker_t *w) {
    if (!w->ast) return;
    const AVCodec *acodec = audio_decoder_for(w->ast->codecpar->codec_id);
    w->adec = acodec ? avcodec_alloc_context3(acodec) : NULL;
    bool opened = false;
    if (w->adec && avcodec_parameters_to_context(w->adec, w->ast->codecpar) >= 0 &&
        avcodec_open2(w->adec, acodec, NULL) >= 0 && w->adec->sample_rate > 0) {
        w->rate = w->adec->sample_rate;
        opened = audio_output_ensure(2, (unsigned) w->rate, false, false);
    }
    if (!opened) {
        fprintf(stderr, "Видео: без звука (%s)\n", avcodec_get_name(w->ast->codecpar->codec_id));
        avcodec_free_context(&w->adec);
        w->as = -1;
        w->ast = NULL;
        w->rate = 0;
    }
    w->audio_open = opened;
}

static bool worker_open(worker_t *w) {
    w->pkt = av_packet_alloc();
    w->frame = av_frame_alloc();
    if (!w->pkt || !w->frame) {
        fail("video_no_memory");
        return false;
    }

    if (avformat_open_input(&w->fmt, file_path, NULL, NULL) < 0 ||
        avformat_find_stream_info(w->fmt, NULL) < 0) {
        fprintf(stderr, "Видео: %s не открывается\n", file_path);
        fail("video_cannot_open");
        return false;
    }

    const AVCodec *vcodec = NULL;
    int vs = av_find_best_stream(w->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &vcodec, 0);
    if (vs < 0 || !vcodec) {
        fprintf(stderr, "Видео: в %s нет картинки, которую умеет этот декодер\n", file_path);
        fail("video_not_supported");
        return false;
    }
    w->vs = vs;
    w->vst = w->fmt->streams[vs];

    /* Отказ до открытия декодера: на 720p одни опорные кадры — десятая часть
     * памяти устройства, а скорость — десять кадров в секунду. */
    int vw = w->vst->codecpar->width, vh = w->vst->codecpar->height;
    if (!fits_upright(vw, vh) && !fits_turned(vw, vh)) {
        fprintf(stderr, "Видео: %dx%d больше панели %dx%d\n", vw, vh, out_w, out_h);
        fail("video_too_large");
        return false;
    }
    turned_flag = shown_turned(vw, vh);

    w->vdec = avcodec_alloc_context3(vcodec);
    if (!w->vdec || avcodec_parameters_to_context(w->vdec, w->vst->codecpar) < 0) {
        fail("video_no_memory");
        return false;
    }
    w->vdec->thread_count = 1;
    if (avcodec_open2(w->vdec, vcodec, NULL) < 0) {
        fail("video_not_supported");
        return false;
    }

    /* Звук необязателен: без дорожки или без кодека фильм идёт молча по
     * монотонным часам. */
    w->as = av_find_best_stream(w->fmt, AVMEDIA_TYPE_AUDIO, -1, vs, NULL, 0);
    w->ast = w->as >= 0 ? w->fmt->streams[w->as] : NULL;
    open_audio(w);

    pthread_mutex_lock(&q_lock);
    have_audio = w->audio_open;
    pthread_mutex_unlock(&q_lock);

    w->start_ms = w->fmt->start_time != AV_NOPTS_VALUE ? w->fmt->start_time / 1000 : 0;
    duration_ms = w->fmt->duration > 0 ? w->fmt->duration / 1000 : 0;
    w->fr = w->vst->avg_frame_rate.num ? w->vst->avg_frame_rate : w->vst->r_frame_rate;
    printf("Видео: %s — %s %dx%d %.2f к/с, %s, %s\n", file_path, vcodec->name, vw, vh,
           w->fr.den ? av_q2d(w->fr) : 0.0,
           w->audio_open ? avcodec_get_name(w->ast->codecpar->codec_id) : "без звука",
           shown_turned(vw, vh) ? "повёрнуто" : "прямо");

    /* Тишина для паузы: пятидесятая доля секунды снова и снова. Она держит
     * PCM открытым и работает (открытие занимает полсекунды) и задаёт темп паузы. */
    w->silence_frames = w->rate > 0 ? w->rate / 50 : 0;
    w->silence = w->silence_frames ? calloc((size_t) w->silence_frames * 2, sizeof(int16_t)) : NULL;
    w->warm_since = mono_ms();
    w->stats_at = mono_ms();
    w->in_hand = -1;
    return true;
}

static void worker_close(worker_t *w) {
    if (w->audio_open) audio_output_close();
    free(w->silence);
    queue_clear();
    av_frame_free(&w->frame);
    av_packet_free(&w->pkt);
    avcodec_free_context(&w->vdec);
    avcodec_free_context(&w->adec);
    avformat_close_input(&w->fmt);
    running_flag = false;
}

static void worker_stats(worker_t *w) {
    if (paused_flag || w->at_eof || mono_ms() - w->stats_at < STATS_MS) return;
    w->stats_at = mono_ms();
    pthread_mutex_lock(&q_lock);
    unsigned shown = stat_shown, late = stat_late, overflow = stat_overflow;
    stat_shown = stat_late = stat_overflow = 0;
    int64_t at = clock_last_ms;
    pthread_mutex_unlock(&q_lock);
    printf("Видео: %lld с: показано %u, опоздало %u, выброшено %u; запас звука %d мс%s\n",
           (long long) (at / 1000), shown, late, overflow, w->in_hand,
           w->shed == 2 ? ", только ключевые кадры" : w->shed == 1 ? ", пропуск B-кадров" : "");
}

static void handle_seek(worker_t *w) {
    if (!seek_wanted) return;
    pthread_mutex_lock(&seek_lock);
    int delta_s = seek_pending_s;
    int64_t to_ms = seek_to_ms;
    seek_pending_s = 0;
    seek_to_ms = -1;
    seek_wanted = false;
    pthread_mutex_unlock(&seek_lock);

    pthread_mutex_lock(&q_lock);
    int64_t target = (to_ms >= 0 ? to_ms : clock_now_locked()) + (int64_t) delta_s * 1000;
    pthread_mutex_unlock(&q_lock);
    if (duration_ms > 0 && target > duration_ms - 1000) target = duration_ms - 1000;
    if (target < 0) target = 0;

    if (av_seek_frame(w->fmt, -1, (target + w->start_ms) * 1000, AVSEEK_FLAG_BACKWARD) < 0) return;
    avcodec_flush_buffers(w->vdec);
    if (w->adec) avcodec_flush_buffers(w->adec);
    queue_clear();
    pthread_mutex_lock(&q_lock);
    clock_valid = false;
    clock_uncapped = false;
    clock_last_ms = target;
    show_next = true;
    pthread_mutex_unlock(&q_lock);
    w->at_eof = false;
    ended_flag = false;
    w->prime = true;
    w->audio_next_ms = target;
    w->video_next_ms = target;
    w->pace_since = 0;
    w->warm_since = mono_ms();
    w->shed = 0;
    w->vdec->skip_frame = AVDISCARD_DEFAULT;
}

static void handle_pause(worker_t *w, bool paused) {
    if (paused == w->was_paused) return;
    w->was_paused = paused;
    if (paused) {
        clock_hold();
        return;
    }
    w->pace_since = 0;
    w->warm_since = mono_ms();
    if (!w->audio_open) {
        /* Звука нет — часам не за что зацепиться, идут с места остановки. */
        pthread_mutex_lock(&q_lock);
        int64_t at = clock_last_ms;
        pthread_mutex_unlock(&q_lock);
        clock_anchor(at, at);
    }
}

static void handle_idle(worker_t *w, bool paused) {
    if (w->at_eof && !paused && queue_count() == 0 &&
        (!w->audio_open || audio_output_delay_ms() <= 0)) {
        ended_flag = true;
    }
    /* Тишина на паузе, не больше звука: всё, что ждёт в карте, должно
     * проиграться, прежде чем фильм снова зазвучит. */
    if (w->audio_open && paused && w->silence && w->pace_by_count) {
        audio_output_write(w->silence, (uint64_t) w->silence_frames, 2, NULL);
        usleep(15 * 1000);
    } else if (w->audio_open && paused && w->silence && audio_output_delay_ms() < AUDIO_LEAD_MS) {
        audio_output_write(w->silence, (uint64_t) w->silence_frames, 2, NULL);
        audio_output_start();
    } else {
        usleep(20 * 1000);
    }
}

static void update_shed(worker_t *w, int64_t now, int in_hand, int lead) {
    if (now - w->warm_since <= SHED_WARMUP_MS) return;
    if (in_hand < lead * SHED_BELOW_MS / AUDIO_LEAD_MS) {
        if (w->shed == 0) {
            w->shed = 1;
            w->shed_since = now;
        } else if (w->shed == 1 && now - w->shed_since > 2 * SHED_HOLD_MS) {
            w->shed = 2;
        }
    } else if (in_hand > lead * SHED_ABOVE_MS / AUDIO_LEAD_MS && w->shed &&
               now - w->shed_since > SHED_HOLD_MS) {
        w->shed = 0;
    }
    w->vdec->skip_frame = w->shed == 2 ? AVDISCARD_NONKEY
                                       : w->shed == 1 ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
}

/* Темп: не уходить дальше AUDIO_LEAD_MS впереди ЦАП. Одна запись добавляет
 * двадцать с лишним миллисекунд, так что сон короткий и остановку/seek видно сразу. */
static void pace_audio(worker_t *w, int n, int delay) {
    int64_t now = mono_ms();
    if (w->pace_since == 0) {
        w->pace_since = now;
        w->pace_written = 0;
        w->pace_credit_ms = !w->pace_by_count && delay > 0 ? delay : 0;
    }
    w->pace_written += n;
    int64_t ahead = w->pace_credit_ms + w->pace_written * 1000 / w->rate - (now - w->pace_since);
    if (ahead < 0) {
        w->pace_since = now;
        w->pace_written = 0;
        w->pace_credit_ms = 0;
        ahead = 0;
    }
    if (!w->pace_by_count && delay > AUDIO_LEAD_MS && ahead < AUDIO_LEAD_MS / 2) {
        w->pace_by_count = true;
        printf("Видео: вывод сообщает %d мс в буфере при %lld мс записанных вперёд; темп по счётчику\n",
               delay, (long long) ahead);
    }
    w->in_hand = w->pace_by_count || delay < 0 ? (int) ahead : delay;
    int lead = w->pace_by_count ? AUDIO_LEAD_COUNTED_MS : AUDIO_LEAD_MS;
    if (w->in_hand > lead) {
        audio_output_start();
        usleep((useconds_t) (w->in_hand - lead) * 1000);
    }
    update_shed(w, now, w->in_hand, lead);
}

static void audio_packet(worker_t *w) {
    avcodec_send_packet(w->adec, w->pkt);
    while (!stop_flag && avcodec_receive_frame(w->adec, w->frame) >= 0) {
        int n = to_s16_stereo(w->frame);
        int64_t pts = stream_ms(w->ast, w->frame->best_effort_timestamp, w->start_ms);
        if (pts < 0) pts = w->audio_next_ms;
        av_frame_unref(w->frame);
        if (n <= 0) continue;
        int64_t end = pts + (int64_t) n * 1000 / w->rate;
        w->audio_next_ms = end;

        audio_output_write(pcm_buf, (uint64_t) n, 2, NULL);
        int delay = audio_output_delay_ms();
        clock_anchor(end - (delay >= 0 ? delay : AUDIO_LEAD_MS), end);
        pace_audio(w, n, delay);
    }
}

/* Читает один пакет; true — нужно принять кадры видео. */
static bool read_packet(worker_t *w, bool paused) {
    int r = av_read_frame(w->fmt, w->pkt);
    bool video_pkt = false;
    if (r < 0) {
        /* Конец: всё, что держит декодер, выходит, часы перестают
         * оглядываться на звук, цикл ждёт выше. */
        avcodec_send_packet(w->vdec, NULL);
        video_pkt = true;
        w->at_eof = true;
        w->prime = false;
        pthread_mutex_lock(&q_lock);
        clock_uncapped = true;
        pthread_mutex_unlock(&q_lock);
    } else if (w->pkt->stream_index == w->vs) {
        avcodec_send_packet(w->vdec, w->pkt);
        video_pkt = true;
    } else if (w->pkt->stream_index == w->as && !(paused && w->prime)) {
        audio_packet(w);
    }
    if (r >= 0) av_packet_unref(w->pkt);
    return video_pkt;
}

static bool video_packet(worker_t *w) {
    while (!stop_flag && avcodec_receive_frame(w->vdec, w->frame) >= 0) {
        if (w->frame->format != AV_PIX_FMT_YUV420P && w->frame->format != AV_PIX_FMT_YUVJ420P) {
            const char *name = av_get_pix_fmt_name((enum AVPixelFormat) w->frame->format);
            fprintf(stderr, "Видео: пиксельный формат %s не 4:2:0\n", name ? name : "?");
            fail("video_not_supported");
            av_frame_unref(w->frame);
            return false;
        }
        int64_t pts = stream_ms(w->vst, w->frame->best_effort_timestamp, w->start_ms);
        if (pts < 0) pts = w->video_next_ms;
        w->video_next_ms = pts + (w->fr.num ? (int64_t) 1000 * w->fr.den / w->fr.num : 40);

        AVFrame *keep = av_frame_alloc();
        if (!keep) {
            av_frame_unref(w->frame);
            continue;
        }
        av_frame_move_ref(keep, w->frame);
        queue_push(keep, pts);
        w->prime = false;

        if (!w->audio_open) {
            /* Звука нет — ничего не блокирует: часы стартуют с первого
             * кадра, поток ждёт, пока в очереди достаточно кадров. */
            pthread_mutex_lock(&q_lock);
            bool need_anchor = !clock_valid && !paused_flag;
            pthread_mutex_unlock(&q_lock);
            if (need_anchor) clock_anchor(pts, pts);
            while (!stop_flag && !seek_wanted && !paused_flag && queue_count() >= QUEUE_MAX - 2) {
                usleep(4 * 1000);
            }
        }
    }
    return true;
}

static void worker_loop(worker_t *w) {
    while (!stop_flag) {
        worker_stats(w);
        handle_seek(w);
        bool paused = paused_flag;
        handle_pause(w, paused);
        if ((paused && !w->prime) || w->at_eof) {
            handle_idle(w, paused);
            continue;
        }
        bool video_pkt = read_packet(w, paused);
        if (video_pkt && !video_packet(w)) break;
    }
}

static void *video_worker(void *unused) {
    (void) unused;
    if (setpriority(PRIO_PROCESS, (id_t) syscall(SYS_gettid), WORKER_NICE) != 0) {
        perror("Видео: setpriority"); /* не смертельно: хост может не разрешать */
    }

    worker_t w;
    memset(&w, 0, sizeof(w));
    w.as = -1;
    w.in_hand = -1;
    if (worker_open(&w)) worker_loop(&w);
    worker_close(&w);
    return NULL;
}

/* ---- сторона страницы ---- */

void video_set_output(int width, int height) {
    if (width > 0 && height > 0 && !running_flag) {
        out_w = width;
        out_h = height;
    }
}

bool video_running(void) { return running_flag; }
bool video_failed(void) { return failed_flag; }
const char *video_error(void) { return error_key; }
bool video_ended(void) { return ended_flag; }
bool video_paused(void) { return paused_flag; }
bool video_turned(void) { return turned_flag; }

bool video_picture_area(int *x, int *y, int *w, int *h) {
    if (pic_w <= 0 || pic_h <= 0) return false;
    *x = pic_x, *y = pic_y, *w = pic_w, *h = pic_h;
    return true;
}

void video_set_paused(bool paused) { paused_flag = paused; }
int64_t video_duration_ms(void) { return duration_ms; }

int64_t video_position_ms(void) {
    pthread_mutex_lock(&q_lock);
    int64_t at = clock_now_locked();
    pthread_mutex_unlock(&q_lock);
    return at < 0 ? 0 : at;
}

void video_seek_relative(int seconds) {
    pthread_mutex_lock(&seek_lock);
    seek_pending_s += seconds;
    seek_wanted = true;
    pthread_mutex_unlock(&seek_lock);
}

void video_seek_to(int64_t ms) {
    pthread_mutex_lock(&seek_lock);
    seek_to_ms = ms < 0 ? 0 : ms;
    seek_pending_s = 0;
    seek_wanted = true;
    pthread_mutex_unlock(&seek_lock);
}

bool video_start(const char *path, int64_t start_ms) {
    if (!path || !path[0] || running_flag) return false;

    /* Прошлый поток мог сам завершиться без join: файл, который не открылся,
     * возвращается сразу. */
    if (thread_live) {
        pthread_join(worker, NULL);
        thread_live = false;
    }

    /* Один писатель у вывода, и музыка под фильмом не нужна. */
    external_session_release_audio();

    av_log_set_level(AV_LOG_ERROR);

    /* Чёрный фон, он остаётся чёрным всюду, куда не достаёт картинка. */
    free(screen);
    screen = calloc((size_t) out_w * out_h, sizeof(uint16_t));
    if (!screen) {
        fail("video_no_memory");
        return false;
    }
    snprintf(file_path, sizeof(file_path), "%s", path);

    pthread_mutex_lock(&q_lock);
    clock_valid = false;
    clock_uncapped = false;
    clock_last_ms = 0;
    have_audio = false;
    stat_shown = stat_late = stat_overflow = 0;
    show_next = true; /* первый кадр показывается, как только появится */
    pthread_mutex_unlock(&q_lock);

    /* Старт с середины — это seek от нуля, запрошенный до чтения файла:
     * первое, что сделает цикл. */
    pthread_mutex_lock(&seek_lock);
    seek_to_ms = -1;
    seek_pending_s = start_ms > 0 ? (int) (start_ms / 1000) : 0;
    seek_wanted = seek_pending_s > 0;
    pthread_mutex_unlock(&seek_lock);

    tables_ready = false;
    turned_flag = false;
    pic_w = pic_h = 0;
    duration_ms = 0;
    paused_flag = false;
    ended_flag = false;
    failed_flag = false;
    stop_flag = false;
    running_flag = true;

    if (pthread_create(&worker, NULL, video_worker, NULL) != 0) {
        fprintf(stderr, "Видео: поток не запускается\n");
        running_flag = false;
        fail("video_no_memory");
        return false;
    }
    thread_live = true;
    return true;
}

void video_stop(void) {
    if (thread_live) {
        stop_flag = true;
        paused_flag = false;
        pthread_join(worker, NULL);
        thread_live = false;
    }
    running_flag = false;

    /* Поток завершён, никто не пишет; что изображение больше не читают —
     * забота вызывающего (см. video.h). */
    av_frame_free(&held);
    free(screen);
    screen = NULL;
    free(pcm_buf);
    pcm_buf = NULL;
    pcm_cap = 0;
}

#endif /* VIDEO_CORE */
