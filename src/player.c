/*
 * FFmpeg demuxing/decoding with SDL2 audio output.  Blocking I/O and codec
 * setup run on worker threads; GTK calls stay on the main thread.
 */

#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <errno.h>
#include <curl/curl.h>

#include "player.h"
#include "config.h"

#include <libavutil/opt.h>
#include <libavutil/time.h>
#include <libavutil/imgutils.h>
#include <libavutil/mathematics.h>
#include <libavutil/hwcontext.h>
#ifndef FT_ANDROID
#include <gdk/gdk.h>
#endif

#define AUDIO_OUT_RATE  48000
#define AUDIO_OUT_CH    2

/* Compressed packet read-ahead kept by the reader threads.  32 MiB is roughly
 * half a minute of 1080p video (or well over a minute at typical lecture
 * bitrates) and enough to ride out CDN and Wi-Fi stalls.  Audio is separate
 * because it is only a few hundred KiB per minute. */
#define VIDEO_QUEUE_CAP_BYTES (32u * 1024u * 1024u)
#define AUDIO_QUEUE_CAP_BYTES (4u * 1024u * 1024u)
#define AUDIO_TARGET_CUSHION  0.5
/* Keep decoded audio only slightly ahead of the picture.  A multi-second
 * cushion lets a video stall turn into a long audio-only lead that the
 * decoder then has to work through after the network recovers. */
#define AUDIO_MAX_CUSHION     1.0
/* A recovered input can leave seconds of queued video behind the audible
 * position.  Decoding that backlog would keep the picture frozen, so the
 * decoder re-seeks to the audio clock instead. */
#define VIDEO_RESYNC_LAG      1.5
#define VIDEO_RESYNC_MIN_US   (2 * G_USEC_PER_SEC)

typedef struct {
    AVPacket *pkt;
    gboolean is_audio;
} FtQueuedPacket;

struct _FtReader {
    FtPlayer *player;
    AVFormatContext *ctx;
    gboolean audio_input;         /* separate audio URL rather than video/muxed */
    gboolean eof;
    gint failures;
};

static gboolean push_frame_idle(gpointer user_data);
static gpointer reader_thread_fn(gpointer data);
static void player_join_readers(FtPlayer *p);
static void player_recover_from_error(FtPlayer *p, gdouble target);

/* Seek state is shared with the decode thread, the reader threads and
 * FFmpeg's I/O interrupt callback.  The destination is read under seek_lock
 * so a request that arrives mid-seek cannot expose a half-written double;
 * seek_pending itself is atomic because the interrupt callback cannot take
 * the lock while av_seek_frame() is running. */
static gdouble
player_seek_target(FtPlayer *p)
{
    g_mutex_lock(&p->seek_lock);
    gdouble target = p->seek_target;
    g_mutex_unlock(&p->seek_lock);
    return target;
}

static gdouble
player_seek_skip_until(FtPlayer *p)
{
    g_mutex_lock(&p->seek_lock);
    gdouble until = p->seek_skip_until;
    g_mutex_unlock(&p->seek_lock);
    return until;
}

static void
player_set_seek_skip_until(FtPlayer *p, gdouble seconds)
{
    g_mutex_lock(&p->seek_lock);
    p->seek_skip_until = seconds;
    g_mutex_unlock(&p->seek_lock);
}

static void
player_request_seek(FtPlayer *p, gdouble target)
{
    g_mutex_lock(&p->seek_lock);
    p->seek_target = target;
    p->seek_skip_until = target;
    g_mutex_unlock(&p->seek_lock);
    g_atomic_int_set(&p->seek_pending, TRUE);
}

static gboolean
player_seek_is_pending(FtPlayer *p)
{
    return g_atomic_int_get(&p->seek_pending) != 0;
}

static gdouble
audio_cushion_seconds(FtPlayer *p)
{
    if (!p->audio_opened || !p->audio_dev)
        return 0;
    guint queued = SDL_GetQueuedAudioSize(p->audio_dev);
    return (gdouble)queued /
           (gdouble)(AUDIO_OUT_RATE * AUDIO_OUT_CH * 2);
}

/* The first picture after a seek has reached the screen.  Audio was held
 * back so the decoder could not race through the soundtrack while video was
 * still skipping to the target; releasing it here keeps both clocks on the
 * same position.  Returns TRUE the first time the flag was cleared. */
static gboolean
player_release_audio_after_first_frame(FtPlayer *p)
{
    if (!g_atomic_int_compare_and_exchange(&p->await_first_frame, 1, 0))
        return FALSE;
    if (p->audio_opened && p->state == FT_PLAYER_PLAYING)
        SDL_PauseAudioDevice(p->audio_dev, 0);
    return TRUE;
}

static void
ensure_network_init(void)
{
    static gsize done = 0;
    if (g_once_init_enter(&done)) {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        avformat_network_init();
        g_once_init_leave(&done, 1);
    }
}

/* FFmpeg calls this while blocked in av_read_frame().  Returning non-zero
 * aborts the read so a seek does not wait behind a stalled HTTPS request; the
 * seeking_now guard keeps it from aborting av_seek_frame() itself. */
static int
player_interrupt_cb(void *opaque)
{
    FtPlayer *p = opaque;
    if (!p)
        return 0;
    return p->quit || p->reader_abort ||
           (player_seek_is_pending(p) && !p->seeking_now);
}

/* Must run after every input is opened. */
static void
player_install_interrupt(FtPlayer *p)
{
    AVIOInterruptCB cb = { player_interrupt_cb, p };
    if (p->fmt_ctx)
        p->fmt_ctx->interrupt_callback = cb;
    if (p->audio_fmt_ctx)
        p->audio_fmt_ctx->interrupt_callback = cb;
}

static void
queued_packet_free(gpointer data)
{
    FtQueuedPacket *qp = data;
    if (!qp)
        return;
    av_packet_free(&qp->pkt);
    g_free(qp);
}

/* Drop every buffered packet.  Callers must hold no read lock; the reader
 * threads are paused or joined while this runs. */
static void
player_flush_packets(FtPlayer *p)
{
    g_mutex_lock(&p->read_lock);
    while (!g_queue_is_empty(p->video_packets))
        queued_packet_free(g_queue_pop_head(p->video_packets));
    while (!g_queue_is_empty(p->audio_packets))
        queued_packet_free(g_queue_pop_head(p->audio_packets));
    p->video_packet_bytes = 0;
    p->audio_packet_bytes = 0;
    if (p->reader_video)
        p->reader_video->eof = FALSE;
    if (p->reader_audio)
        p->reader_audio->eof = FALSE;
    p->reader_eof_video = FALSE;
    p->reader_eof_audio = FALSE;
    p->read_error = FALSE;
    g_cond_broadcast(&p->read_cond);
    g_mutex_unlock(&p->read_lock);
}

/* Move a demuxed packet into the read-ahead queue.  Muxed inputs keep both
 * kinds in one queue so a single reader can fill it in order; split inputs
 * use separate queues so a video stall cannot block the audio reader.
 * read_lock must be held. */
static void
player_queue_packet_locked(FtPlayer *p, AVPacket *pkt, gboolean audio_input,
                           gboolean is_audio)
{
    FtQueuedPacket *qp = g_new0(FtQueuedPacket, 1);
    qp->pkt = av_packet_alloc();
    qp->is_audio = is_audio;
    if (!qp->pkt) {
        g_free(qp);
        av_packet_unref(pkt);
        return;
    }
    av_packet_move_ref(qp->pkt, pkt);

    if (audio_input) {
        g_queue_push_tail(p->audio_packets, qp);
        p->audio_packet_bytes += qp->pkt->size;
    } else {
        g_queue_push_tail(p->video_packets, qp);
        p->video_packet_bytes += qp->pkt->size;
    }
}

/* read_lock must be held.  Wakes readers that were waiting on a full queue. */
static FtQueuedPacket *
player_take_packet_locked(FtPlayer *p, gboolean audio_queue)
{
    GQueue *q = audio_queue ? p->audio_packets : p->video_packets;
    FtQueuedPacket *qp = g_queue_pop_head(q);
    if (!qp)
        return NULL;

    gsize *bytes = audio_queue ? &p->audio_packet_bytes
                               : &p->video_packet_bytes;
    gsize size = (gsize)qp->pkt->size;
    *bytes = *bytes >= size ? *bytes - size : 0;
    g_cond_broadcast(&p->read_cond);
    return qp;
}

/* read_lock must be held.  Muxed inputs keep audio and video in one queue, so
 * this walks past audio packets when the caller only wants a picture. */
static FtQueuedPacket *
player_take_video_locked(FtPlayer *p)
{
    for (GList *l = p->video_packets->head; l; l = l->next) {
        FtQueuedPacket *qp = l->data;
        if (qp->is_audio)
            continue;

        g_queue_delete_link(p->video_packets, l);
        gsize size = (gsize)qp->pkt->size;
        p->video_packet_bytes =
            p->video_packet_bytes >= size ? p->video_packet_bytes - size : 0;
        g_cond_broadcast(&p->read_cond);
        return qp;
    }
    return NULL;
}

static const gchar *range_io_error_text(AVFormatContext *ctx);

static void
player_reader_error(FtPlayer *p, int err, AVFormatContext *ctx)
{
    char message[192];
    const gchar *custom = range_io_error_text(ctx);
    if (custom)
        g_strlcpy(message, custom, sizeof(message));
    else
        av_strerror(err, message, sizeof(message));

    g_mutex_lock(&p->read_lock);
    g_free(p->last_error);
    p->last_error = g_strdup_printf("Playback interrupted: %s", message);
    p->read_error = TRUE;
    p->reader_abort = TRUE;
    g_cond_broadcast(&p->read_cond);
    g_mutex_unlock(&p->read_lock);
}

/* One thread per input.  Each input has exactly one thread calling
 * av_read_frame(), which is what makes the FFmpeg contexts safe to read while
 * the decode thread presents frames or seeks.  A stalled video socket only
 * fills its own queue; audio keeps flowing from its separate reader. */
static gpointer
reader_thread_fn(gpointer data)
{
    FtReader *r = data;
    FtPlayer *p = r->player;
    AVPacket *pkt = av_packet_alloc();

    if (!pkt) {
        player_reader_error(p, AVERROR(ENOMEM), NULL);
        return NULL;
    }

    for (;;) {
        g_mutex_lock(&p->read_lock);
        for (;;) {
            if (p->quit || p->reader_abort) {
                g_mutex_unlock(&p->read_lock);
                goto done;
            }
            gsize bytes = r->audio_input
                ? p->audio_packet_bytes : p->video_packet_bytes;
            gsize cap = r->audio_input
                ? AUDIO_QUEUE_CAP_BYTES : VIDEO_QUEUE_CAP_BYTES;
            if (!p->reader_paused && !player_seek_is_pending(p) &&
                !r->eof &&
                bytes < cap)
                break;
            g_cond_wait(&p->read_cond, &p->read_lock);
        }
        g_atomic_int_inc(&p->readers_busy);
        g_mutex_unlock(&p->read_lock);

        int ret = av_read_frame(r->ctx, pkt);

        g_mutex_lock(&p->read_lock);
        g_atomic_int_add(&p->readers_busy, -1);
        if (ret == 0) {
            if (p->quit || p->reader_abort || p->reader_paused ||
                player_seek_is_pending(p)) {
                av_packet_unref(pkt);
            } else {
                /* With split inputs the video context only contributes
                 * pictures; its audio_stream_index belongs to the other
                 * context and must not be used here. */
                gboolean is_audio = r->audio_input ||
                    (!p->audio_fmt_ctx &&
                     pkt->stream_index == p->audio_stream_index);
                player_queue_packet_locked(p, pkt, r->audio_input, is_audio);
            }
        } else if (ret == AVERROR_EOF && !p->reader_paused &&
                   !player_seek_is_pending(p)) {
            r->eof = TRUE;
            if (r->audio_input)
                p->reader_eof_audio = TRUE;
            else
                p->reader_eof_video = TRUE;
        }
        g_cond_broadcast(&p->read_cond);
        gboolean quitting = p->quit || p->reader_abort;
        gboolean paused = p->reader_paused || player_seek_is_pending(p);
        g_mutex_unlock(&p->read_lock);

        if (ret == 0) {
            r->failures = 0;
        } else if (ret == AVERROR_EXIT || ret == AVERROR(EAGAIN) ||
                   ret == AVERROR_EOF) {
            if (ret == AVERROR(EAGAIN))
                SDL_Delay(2);
        } else if (!quitting && !paused) {
            /* Retry transient CDN/TLS failures before giving up.  The delay
             * stays interruptible so seeks and stop remain responsive. */
            r->failures++;
            if (r->failures > 4) {
                player_reader_error(p, ret, r->ctx);
                break;
            }
            gint delay_ms = 200 << (r->failures - 1);
            for (gint waited = 0;
                 waited < delay_ms && !p->quit && !p->reader_abort;
                 waited += 20)
                SDL_Delay(20);
        }
    }

done:
    av_packet_free(&pkt);
    return NULL;
}

static void range_format_close(AVFormatContext **fmtp);

/* Main thread only, after the decode and reader threads have been joined. */
static void
player_close_media(FtPlayer *p)
{
    range_format_close(&p->fmt_ctx);
    range_format_close(&p->audio_fmt_ctx);
    if (p->video_dec_ctx)
        avcodec_free_context(&p->video_dec_ctx);
    if (p->audio_dec_ctx)
        avcodec_free_context(&p->audio_dec_ctx);
    if (p->sws_ctx) {
        sws_freeContext(p->sws_ctx);
        p->sws_ctx = NULL;
    }
    if (p->swr_ctx) {
        swr_free(&p->swr_ctx);
    }
    if (p->frame)
        av_frame_free(&p->frame);
    if (p->rgb_frame)
        av_frame_free(&p->rgb_frame);
    if (p->packet)
        av_packet_free(&p->packet);
    if (p->audio_packet)
        av_packet_free(&p->audio_packet);
    if (p->hw_device_ref)
        av_buffer_unref(&p->hw_device_ref);
    p->hw_decoding = FALSE;

    p->video_stream_index = -1;
    p->audio_stream_index = -1;
    p->video_width = p->video_height = 0;
    p->duration = 0;
    g_atomic_int_set(&p->seek_pending, FALSE);
    p->seeking_now = FALSE;
    player_flush_packets(p);

    g_mutex_lock(&p->audio_lock);
    if (p->speed_stream) {
        SDL_FreeAudioStream(p->speed_stream);
        p->speed_stream = NULL;
    }
    g_clear_pointer(&p->speed_buf, g_free);
    p->speed_buf_size = 0;
    g_mutex_unlock(&p->audio_lock);

    if (p->audio_opened) {
        SDL_ClearQueuedAudio(p->audio_dev);
        SDL_CloseAudioDevice(p->audio_dev);
        p->audio_dev = 0;
        p->audio_opened = FALSE;
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }
    g_clear_pointer(&p->audio_buf, g_free);
    p->audio_buf_samples = 0;

    g_mutex_lock(&p->frame_lock);
    g_clear_pointer(&p->front_buf, g_free);
    g_clear_pointer(&p->back_buf, g_free);
    p->frame_size = 0;
    p->frame_stride = 0;
    p->frame_posted = FALSE;
    g_mutex_unlock(&p->frame_lock);
}

FtPlayer *
ft_player_new(void)
{
    FtPlayer *p = g_new0(FtPlayer, 1);
    p->state = FT_PLAYER_IDLE;
    p->video_stream_index = -1;
    p->audio_stream_index = -1;
    p->audio_out_rate = AUDIO_OUT_RATE;
    p->volume_pct = 100;
    p->speed_pct = 100;
    p->perf_enabled = g_getenv("OPENLECTURE_PLAYER_STATS") != NULL;
    p->perf_last_us = g_get_monotonic_time();
    p->video_packets = g_queue_new();
    p->audio_packets = g_queue_new();
    g_mutex_init(&p->frame_lock);
    g_mutex_init(&p->audio_lock);
    g_mutex_init(&p->read_lock);
    g_mutex_init(&p->seek_lock);
    g_cond_init(&p->read_cond);
    return p;
}

#ifdef FT_ANDROID
void
ft_player_set_frame_callback(FtPlayer *p, FtPlayerFrameFunc callback,
                             gpointer user_data)
{
    if (!p)
        return;
    p->frame_cb = callback;
    p->frame_cb_data = user_data;
}
#endif

void
ft_player_free(FtPlayer *p)
{
    if (!p) return;
    ft_player_stop(p);
    g_clear_pointer(&p->stream_url, g_free);
    g_clear_pointer(&p->audio_url, g_free);
#ifndef FT_ANDROID
    g_clear_object(&p->gtk_picture);
    g_clear_object(&p->gtk_texture);
#endif
    g_clear_pointer(&p->video_packets, g_queue_free);
    g_clear_pointer(&p->audio_packets, g_queue_free);
    g_mutex_clear(&p->frame_lock);
    g_mutex_clear(&p->audio_lock);
    g_mutex_clear(&p->read_lock);
    g_mutex_clear(&p->seek_lock);
    g_cond_clear(&p->read_cond);
    g_free(p);
}

/* At rates other than 1x the decoded 48 kHz samples are treated as a lower or
 * higher input rate inside SDL's resampler, which changes duration and pitch
 * together while the device keeps consuming at 48 kHz. */
static gboolean
player_rebuild_speed_stream(FtPlayer *p)
{
    g_mutex_lock(&p->audio_lock);
    if (p->speed_stream) {
        SDL_FreeAudioStream(p->speed_stream);
        p->speed_stream = NULL;
    }
    g_clear_pointer(&p->speed_buf, g_free);
    p->speed_buf_size = 0;

    gint pct = p->speed_pct > 0 ? p->speed_pct : 100;
    if (p->audio_opened && pct != 100) {
        gint in_rate = (gint)((gint64)AUDIO_OUT_RATE * pct / 100);
        p->speed_stream = SDL_NewAudioStream(
            AUDIO_S16SYS, AUDIO_OUT_CH, in_rate,
            AUDIO_S16SYS, AUDIO_OUT_CH, AUDIO_OUT_RATE);
        if (!p->speed_stream)
            g_warning("SDL audio speed stream failed: %s", SDL_GetError());
    }
    g_mutex_unlock(&p->audio_lock);
    return p->speed_stream != NULL || pct == 100;
}

static gboolean
player_open_audio(FtPlayer *p)
{
    if (p->audio_opened)
        return TRUE;

    if (SDL_InitSubSystem(SDL_INIT_AUDIO) < 0) {
        g_warning("SDL audio init failed: %s", SDL_GetError());
        return FALSE;
    }

    SDL_AudioSpec want, have;
    SDL_zero(want);
    want.freq = AUDIO_OUT_RATE;
    want.format = AUDIO_S16SYS;
    want.channels = AUDIO_OUT_CH;
    want.samples = 1024;
    want.callback = NULL;          /* queue-based via SDL_QueueAudio */

    p->audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (!p->audio_dev) {
        g_warning("SDL_OpenAudioDevice failed: %s", SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        return FALSE;
    }

    p->audio_opened = TRUE;
    /* Unpaused only once the first video frame is on screen, so the soundtrack
     * cannot run for seconds behind a black or frozen picture. */
    SDL_PauseAudioDevice(p->audio_dev, 1);
    player_rebuild_speed_stream(p);
    return TRUE;
}

typedef struct {
    FtPlayer *player;
    gchar *url;
    gchar *audio_url;          /* separate audio-only input, or NULL */
    guint generation;

    AVFormatContext *fmt;
    AVFormatContext *audio_fmt;
    AVCodecContext *vdec;
    AVCodecContext *adec;
    int video_index;
    int audio_index;
    struct SwsContext *sws;
    struct SwrContext *swr;
    gint width, height;
    gdouble duration;

    AVBufferRef *hw_device;
    gboolean hw_decoding;

    gboolean ok;
    gchar *error;

    FtPlayerReadyFunc callback;
    gpointer callback_data;
} OpenResult;

static void range_format_close(AVFormatContext **fmtp);

static void
open_result_clear(OpenResult *r)
{
    range_format_close(&r->fmt);
    range_format_close(&r->audio_fmt);
    if (r->vdec) avcodec_free_context(&r->vdec);
    if (r->adec) avcodec_free_context(&r->adec);
    if (r->sws) { sws_freeContext(r->sws); r->sws = NULL; }
    if (r->swr) swr_free(&r->swr);
    if (r->hw_device) av_buffer_unref(&r->hw_device);
    g_clear_pointer(&r->error, g_free);
}

/* Picks VAAPI when the decoder offers it, otherwise the first format. */
static enum AVPixelFormat
vaapi_get_format(AVCodecContext *ctx, const enum AVPixelFormat *pix_fmts)
{
    (void)ctx;
    for (const enum AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; p++)
        if (*p == AV_PIX_FMT_VAAPI)
            return *p;
    return pix_fmts[0];
}

static gboolean
codec_supports_vaapi(const AVCodec *codec)
{
    for (int i = 0;; i++) {
        const AVCodecHWConfig *cfg = avcodec_get_hw_config(codec, i);
        if (!cfg)
            break;
        if (cfg->pix_fmt == AV_PIX_FMT_VAAPI &&
            (cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX))
            return TRUE;
    }
    return FALSE;
}

static gboolean
open_decoder(AVFormatContext *fmt, enum AVMediaType type, int *stream_index,
             AVCodecContext **dec_ctx, AVBufferRef *hw_device,
             gboolean *hw_used)
{
    *hw_used = FALSE;
    *stream_index = av_find_best_stream(fmt, type, -1, -1, NULL, 0);
    if (*stream_index < 0)
        return FALSE;

    AVCodecParameters *par = fmt->streams[*stream_index]->codecpar;
    const AVCodec *codec = avcodec_find_decoder(par->codec_id);
    if (!codec)
        return FALSE;

    *dec_ctx = avcodec_alloc_context3(codec);
    if (!*dec_ctx)
        return FALSE;

    if (avcodec_parameters_to_context(*dec_ctx, par) < 0) {
        avcodec_free_context(dec_ctx);
        return FALSE;
    }

    /* Must be set before avcodec_open2(); 0 means auto (all cores). */
    (*dec_ctx)->thread_count = 0;

    if (type == AVMEDIA_TYPE_VIDEO && hw_device &&
        codec_supports_vaapi(codec)) {
        (*dec_ctx)->hw_device_ctx = av_buffer_ref(hw_device);
        (*dec_ctx)->get_format = vaapi_get_format;
        if (avcodec_open2(*dec_ctx, codec, NULL) >= 0) {
            *hw_used = TRUE;
            return TRUE;
        }

        /* VAAPI failed for this stream; retry on the CPU. */
        avcodec_free_context(dec_ctx);
        *dec_ctx = avcodec_alloc_context3(codec);
        if (!*dec_ctx)
            return FALSE;
        if (avcodec_parameters_to_context(*dec_ctx, par) < 0) {
            avcodec_free_context(dec_ctx);
            return FALSE;
        }
        (*dec_ctx)->thread_count = 0;
    }

    if (avcodec_open2(*dec_ctx, codec, NULL) < 0) {
        avcodec_free_context(dec_ctx);
        return FALSE;
    }
    return TRUE;
}

/* ---- Ranged HTTP AVIO -------------------------------------------------
 * googlevideo URLs from the direct resolver carry rqh=1 and throttle
 * open-ended requests to ~50 KiB/s, while bounded Range requests run at full
 * speed.  ffmpeg's http protocol only requests an open-ended range, so this
 * AVIO streams the file in 8 MiB ranges through libcurl and starts the next
 * range as soon as the previous one finishes. */
#define RANGE_IO_CHUNK_BYTES (8 * 1024 * 1024)
#define RANGE_IO_RING_BYTES  (256 * 1024)
#define RANGE_IO_MAX_RETRIES 3
#define RANGE_IO_USER_AGENT \
    "Mozilla/5.0 (X11; Linux x86_64) OpenLecture/3.0"

typedef struct {
    gchar *url;
    FtPlayer *player;
    gint generation;

    CURLM *multi;
    CURL *curl;
    gchar curl_error[CURL_ERROR_SIZE];
    gint64 total_size;
    gint64 pos;              /* next byte delivered to ffmpeg */
    gint64 chunk_start;
    gint64 chunk_end;        /* exclusive */
    gint64 recv_pos;         /* next byte expected from current chunk */
    gint64 chunk_written;
    gint64 chunk_requested;
    long http_code;
    char http_reason[64];

    guint8 *ring;
    gsize ring_start;
    gsize ring_end;

    gboolean active;
    gboolean paused;
    gboolean completed;
    gboolean eof;
    gboolean failed;
    CURLcode result;
    gint retries;
    gchar error[192];
    gboolean has_error;
} FtRangeIo;

static gboolean
range_io_should_abort(FtRangeIo *io)
{
    if (!io || !io->player)
        return FALSE;
    if (g_atomic_int_get(&io->player->load_generation) != io->generation)
        return TRUE;
    return player_interrupt_cb(io->player) != 0;
}

static void
range_io_set_error(FtRangeIo *io, const gchar *fmt, ...)
{
    if (io->has_error)
        return;
    va_list ap;
    va_start(ap, fmt);
    g_vsnprintf(io->error, sizeof(io->error), fmt, ap);
    va_end(ap);
    io->has_error = TRUE;
}

static gint64
range_url_clen(const gchar *url)
{
    const gchar *p = url;
    while ((p = strstr(p, "clen=")) != NULL) {
        if (p == url || p[-1] == '?' || p[-1] == '&') {
            gchar *end = NULL;
            gint64 v = g_ascii_strtoll(p + 5, &end, 10);
            if (end && end != p + 5 && v > 0 && v < ((gint64)1 << 40))
                return v;
        }
        p += 5;
    }
    return -1;
}

static int
range_progress_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                  curl_off_t ultotal, curl_off_t ulnow)
{
    (void)dltotal; (void)dlnow; (void)ultotal; (void)ulnow;
    return range_io_should_abort(clientp) ? 1 : 0;
}

static size_t
range_header_cb(char *buffer, size_t size, size_t nmemb, void *userdata)
{
    FtRangeIo *io = userdata;
    gsize len = size * nmemb;
    gchar line[256];
    gsize copy = MIN(len, sizeof(line) - 1);
    memcpy(line, buffer, copy);
    line[copy] = '\0';

    if (g_str_has_prefix(line, "HTTP/")) {
        const gchar *sp = strchr(line, ' ');
        if (sp) {
            gchar *end = NULL;
            long code = strtol(sp + 1, &end, 10);
            if (end && end != sp + 1) {
                io->http_code = code;
                while (*end == ' ')
                    end++;
                gsize rlen = strcspn(end, "\r\n");
                if (rlen >= sizeof(io->http_reason))
                    rlen = sizeof(io->http_reason) - 1;
                memcpy(io->http_reason, end, rlen);
                io->http_reason[rlen] = '\0';
            }
        }
    } else if (strncasecmp(line, "Content-Range:", 14) == 0) {
        const gchar *p = line + 14;
        while (*p == ' ')
            p++;
        if (strncasecmp(p, "bytes", 5) == 0) {
            p += 5;
            while (*p == ' ')
                p++;
            const gchar *slash = strchr(p, '/');
            if (slash && slash[1] != '*') {
                gchar *end = NULL;
                gint64 total = g_ascii_strtoll(slash + 1, &end, 10);
                if (end && end != slash + 1 && total > 0)
                    io->total_size = total;
            }
        }
    } else if (strncasecmp(line, "Content-Length:", 15) == 0 &&
               io->http_code == 200 && io->chunk_start == 0 &&
               io->total_size < 0) {
        const gchar *p = line + 15;
        while (*p == ' ')
            p++;
        gchar *end = NULL;
        gint64 total = g_ascii_strtoll(p, &end, 10);
        if (end && end != p && total > 0)
            io->total_size = total;
    }
    return len;
}

static size_t
range_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    FtRangeIo *io = userdata;
    gsize len = size * nmemb;
    if (io->failed || io->eof)
        return 0;
    if (len > RANGE_IO_RING_BYTES - io->ring_end) {
        io->paused = TRUE;
        return CURL_WRITEFUNC_PAUSE;
    }
    memcpy(io->ring + io->ring_end, ptr, len);
    io->ring_end += len;
    io->recv_pos += (gint64)len;
    io->chunk_written += (gint64)len;
    return len;
}

static void
range_io_abort_transfer(FtRangeIo *io)
{
    if (io->active && io->multi && io->curl)
        curl_multi_remove_handle(io->multi, io->curl);
    io->active = FALSE;
    io->paused = FALSE;
    io->completed = FALSE;
    io->result = CURLE_OK;
}

static gboolean
range_io_sleep(FtRangeIo *io, gint ms)
{
    for (gint waited = 0; waited < ms; waited += 20) {
        if (range_io_should_abort(io))
            return FALSE;
        g_usleep(20 * 1000);
    }
    return !range_io_should_abort(io);
}

static gboolean
range_io_start_chunk(FtRangeIo *io)
{
    if (io->total_size >= 0 && io->pos >= io->total_size) {
        io->eof = TRUE;
        return FALSE;
    }
    io->ring_start = io->ring_end = 0;
    io->chunk_start = io->pos;
    io->recv_pos = io->pos;
    io->chunk_written = 0;
    gint64 end = io->chunk_start + RANGE_IO_CHUNK_BYTES;
    if (io->total_size >= 0 && end > io->total_size)
        end = io->total_size;
    io->chunk_end = end;
    io->chunk_requested = end - io->chunk_start;
    io->http_code = 0;
    io->http_reason[0] = '\0';
    io->curl_error[0] = '\0';
    io->result = CURLE_OK;
    io->completed = FALSE;
    io->paused = FALSE;

    gchar range[64];
    g_snprintf(range, sizeof(range),
               "%" G_GINT64_FORMAT "-%" G_GINT64_FORMAT,
               io->chunk_start, io->chunk_end - 1L);

    CURL *curl = io->curl;
    curl_easy_reset(curl);
    curl_easy_setopt(curl, CURLOPT_URL, io->url);
    curl_easy_setopt(curl, CURLOPT_RANGE, range);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, range_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, io);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, range_header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, io);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, io->curl_error);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, RANGE_IO_USER_AGENT);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 8000L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 10L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, range_progress_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, io);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);

    CURLMcode mc = curl_multi_add_handle(io->multi, curl);
    if (mc != CURLM_OK) {
        range_io_set_error(io, "curl error: %s", curl_multi_strerror(mc));
        io->failed = TRUE;
        return FALSE;
    }
    io->active = TRUE;
    return TRUE;
}

static int
range_io_finish_chunk(FtRangeIo *io)
{
    io->completed = FALSE;
    CURLcode result = io->result;

    if (range_io_should_abort(io)) {
        range_io_abort_transfer(io);
        return AVERROR_EXIT;
    }

    if (result == CURLE_OK && io->http_code < 400) {
        if (io->http_code == 200 && io->chunk_start > 0) {
            range_io_set_error(io, "server ignored byte range");
            io->failed = TRUE;
            return AVERROR(EIO);
        }
        if (io->total_size >= 0 && io->recv_pos >= io->total_size) {
            io->eof = TRUE;
            io->retries = 0;
            return 1;
        }
        if (io->total_size < 0 && io->chunk_written < io->chunk_requested) {
            io->eof = TRUE;
            io->retries = 0;
            return 1;
        }
        if (io->total_size >= 0 && io->recv_pos < io->chunk_end) {
            if (io->retries < RANGE_IO_MAX_RETRIES) {
                io->retries++;
                return 0;
            }
            range_io_set_error(io, "stream ended early");
            io->failed = TRUE;
            return AVERROR(EIO);
        }
        io->retries = 0;
        return 0;
    }

    if (result == CURLE_HTTP_RETURNED_ERROR || io->http_code >= 400) {
        long code = io->http_code;
        if (code == 416 && io->total_size >= 0 &&
            io->pos >= io->total_size) {
            io->eof = TRUE;
            io->retries = 0;
            return 1;
        }
        gboolean transient = code == 408 || code == 429 || code == 500 ||
            code == 502 || code == 503 || code == 504;
        if (transient && io->retries < RANGE_IO_MAX_RETRIES) {
            io->retries++;
            if (!range_io_sleep(io, 150 * io->retries))
                return AVERROR_EXIT;
            return 0;
        }
        range_io_set_error(io, "HTTP %ld%s%s", code,
                           io->http_reason[0] ? " " : "",
                           io->http_reason);
        io->failed = TRUE;
        return AVERROR(EIO);
    }

    if (io->retries < RANGE_IO_MAX_RETRIES) {
        io->retries++;
        if (!range_io_sleep(io, 150 * io->retries))
            return AVERROR_EXIT;
        return 0;
    }
    const gchar *detail = io->curl_error[0]
        ? io->curl_error : curl_easy_strerror(result);
    range_io_set_error(io, "curl error: %s", detail);
    io->failed = TRUE;
    return AVERROR(EIO);
}

static int
range_io_fill(FtRangeIo *io)
{
    if (io->failed)
        return AVERROR(EIO);
    if (io->eof)
        return AVERROR_EOF;

    for (;;) {
        if (range_io_should_abort(io)) {
            range_io_abort_transfer(io);
            io->ring_start = io->ring_end = 0;
            return AVERROR_EXIT;
        }

        if (io->ring_end == io->ring_start) {
            io->ring_start = io->ring_end = 0;
            if (!io->active && io->completed) {
                int ret = range_io_finish_chunk(io);
                if (ret < 0)
                    return ret;
                if (ret > 0)
                    return AVERROR_EOF;
            }
            if (!io->active) {
                if (io->failed)
                    return AVERROR(EIO);
                if (io->eof)
                    return AVERROR_EOF;
                if (!range_io_start_chunk(io)) {
                    if (io->failed)
                        return AVERROR(EIO);
                    return AVERROR_EOF;
                }
            }
        }

        if (io->paused && io->active) {
            curl_easy_pause(io->curl, CURLPAUSE_CONT);
            io->paused = FALSE;
        }

        int running = 0;
        CURLMcode mc = curl_multi_perform(io->multi, &running);
        if (mc != CURLM_OK) {
            range_io_set_error(io, "curl error: %s",
                               curl_multi_strerror(mc));
            io->failed = TRUE;
            return AVERROR(EIO);
        }

        int left = 0;
        CURLMsg *msg;
        while ((msg = curl_multi_info_read(io->multi, &left))) {
            if (msg->msg == CURLMSG_DONE) {
                io->result = msg->data.result;
                io->completed = TRUE;
                if (io->active) {
                    curl_multi_remove_handle(io->multi, io->curl);
                    io->active = FALSE;
                }
            }
        }

        if (io->ring_end > io->ring_start)
            break;
        if (!io->active)
            continue;
        curl_multi_poll(io->multi, NULL, 0, 20, NULL);
    }
    return 0;
}

static int
range_io_read(void *opaque, uint8_t *buf, int size)
{
    FtRangeIo *io = opaque;
    if (!io || size <= 0)
        return size == 0 ? 0 : AVERROR(EINVAL);

    /* Fill the whole requested block before returning it.  FFmpeg's
     * avio_read() treats an error after a short read as a successful short
     * read, which makes the MP4 demuxer emit a truncated packet flagged
     * corrupt when a seek aborts a network fill mid-sample.  Accumulating
     * here lets an abort or failure discard everything copied so far and
     * propagate as a clean error instead. */
    int total = 0;
    while (total < size) {
        if (range_io_should_abort(io)) {
            range_io_abort_transfer(io);
            io->ring_start = io->ring_end = 0;
            return AVERROR_EXIT;
        }
        if (io->ring_end == io->ring_start) {
            int ret = range_io_fill(io);
            if (ret < 0) {
                if (ret == AVERROR_EOF && total > 0)
                    return total;
                return ret;
            }
        }
        gsize avail = io->ring_end - io->ring_start;
        if (avail == 0) {
            if (total > 0)
                return total;
            return AVERROR_EOF;
        }
        gsize n = MIN((gsize)(size - total), avail);
        memcpy(buf + total, io->ring + io->ring_start, n);
        io->ring_start += n;
        io->pos += (gint64)n;
        total += (int)n;
        if (io->ring_start == io->ring_end)
            io->ring_start = io->ring_end = 0;
    }
    return total;
}

static gint64
range_io_seek(void *opaque, gint64 offset, int whence)
{
    FtRangeIo *io = opaque;
    if (!io)
        return AVERROR(EINVAL);
    whence &= ~AVSEEK_FORCE;
    if (whence == AVSEEK_SIZE)
        return io->total_size >= 0 ? io->total_size : AVERROR(ENOSYS);

    gint64 target;
    switch (whence) {
    case SEEK_SET:
        target = offset;
        break;
    case SEEK_CUR:
        target = io->pos + offset;
        break;
    case SEEK_END:
        if (io->total_size < 0)
            return AVERROR(ENOSYS);
        target = io->total_size + offset;
        break;
    default:
        return AVERROR(EINVAL);
    }
    if (target < 0)
        return AVERROR(EINVAL);
    if (io->total_size >= 0 && target > io->total_size)
        target = io->total_size;

    range_io_abort_transfer(io);
    io->ring_start = io->ring_end = 0;
    io->pos = target;
    io->recv_pos = target;
    io->eof = FALSE;
    io->failed = FALSE;
    io->has_error = FALSE;
    io->error[0] = '\0';
    io->retries = 0;
    return target;
}

static int
range_interrupt_cb(void *opaque)
{
    return range_io_should_abort(opaque) ? 1 : 0;
}

static FtRangeIo *
range_io_new(const gchar *url, FtPlayer *player, gint generation)
{
    FtRangeIo *io = g_new0(FtRangeIo, 1);
    io->url = g_strdup(url);
    io->player = player;
    io->generation = generation;
    io->total_size = range_url_clen(url);
    io->ring = g_malloc(RANGE_IO_RING_BYTES);
    io->multi = curl_multi_init();
    io->curl = curl_easy_init();
    if (!io->multi || !io->curl) {
        if (io->curl) curl_easy_cleanup(io->curl);
        if (io->multi) curl_multi_cleanup(io->multi);
        g_free(io->ring);
        g_free(io->url);
        g_free(io);
        return NULL;
    }
    curl_multi_setopt(io->multi, CURLMOPT_MAX_TOTAL_CONNECTIONS, 1L);
    return io;
}

static void
range_io_free(FtRangeIo *io)
{
    if (!io)
        return;
    if (io->active && io->multi && io->curl)
        curl_multi_remove_handle(io->multi, io->curl);
    if (io->curl)
        curl_easy_cleanup(io->curl);
    if (io->multi)
        curl_multi_cleanup(io->multi);
    g_free(io->ring);
    g_free(io->url);
    g_free(io);
}

static AVIOContext *
range_avio_new(FtRangeIo *io)
{
    guint8 *buf = g_malloc(65536);
    AVIOContext *pb = avio_alloc_context(buf, 65536, 0, io,
                                         range_io_read, NULL, range_io_seek);
    if (!pb) {
        g_free(buf);
        return NULL;
    }
    pb->seekable = AVIO_SEEKABLE_NORMAL;
    return pb;
}

static void
range_avio_free(AVIOContext *pb)
{
    if (!pb)
        return;
    FtRangeIo *io = pb->opaque;
    av_freep(&pb->buffer);
    avio_context_free(&pb);
    range_io_free(io);
}

static void
range_format_close(AVFormatContext **fmtp)
{
    if (!fmtp || !*fmtp)
        return;
    AVFormatContext *fmt = *fmtp;
    AVIOContext *pb = fmt->pb;
    avformat_close_input(fmtp);
    range_avio_free(pb);
}

static const gchar *
range_io_error_text(AVFormatContext *ctx)
{
    if (!ctx || !ctx->pb || !ctx->pb->opaque)
        return NULL;
    FtRangeIo *io = ctx->pb->opaque;
    return io->has_error && io->error[0] ? io->error : NULL;
}

/* Two attempts absorb a transient DNS/TLS/connect failure without turning a
 * short network blip into a visible playback error. */
#define OPEN_ATTEMPTS 2
#define OPEN_RETRY_DELAY_US 450000

static gboolean
open_http_input_once(const gchar *url, FtPlayer *player, gint generation,
                     AVFormatContext **out, const gchar *label,
                     gchar **error)
{
    *out = NULL;
    ensure_network_init();

    FtRangeIo *io = range_io_new(url, player, generation);
    if (!io) {
        *error = g_strdup_printf("cannot open %s (failed to init HTTP client)",
                                 label);
        return FALSE;
    }
    AVIOContext *pb = range_avio_new(io);
    if (!pb) {
        range_io_free(io);
        *error = g_strdup_printf("cannot open %s (out of memory)", label);
        return FALSE;
    }

    AVFormatContext *fmt = avformat_alloc_context();
    if (!fmt) {
        range_avio_free(pb);
        *error = g_strdup_printf("cannot open %s (out of memory)", label);
        return FALSE;
    }
    fmt->pb = pb;
    /* A seek or stop aborts an in-flight range request so the reader leaves
     * av_read_frame() promptly.  FFmpeg may already have copied part of the
     * sample into its packet buffer when that abort arrives and returns it
     * flagged corrupt; drop those partial packets instead of handing a
     * truncated frame to the decoder. */
    fmt->flags |= AVFMT_FLAG_CUSTOM_IO | AVFMT_FLAG_DISCARD_CORRUPT;
    fmt->probesize = 1048576;
    fmt->max_analyze_duration = 1000000;
    fmt->interrupt_callback.callback = range_interrupt_cb;
    fmt->interrupt_callback.opaque = io;

    int ret = avformat_open_input(&fmt, url, NULL, NULL);
    if (ret < 0) {
        gchar errbuf[AV_ERROR_MAX_STRING_SIZE] = { 0 };
        av_strerror(ret, errbuf, sizeof(errbuf));
        const gchar *detail = io->has_error && io->error[0]
            ? io->error : errbuf;
        *error = g_strdup_printf("cannot open %s (%s)", label, detail);
        range_avio_free(pb);
        return FALSE;
    }

    if (avformat_find_stream_info(fmt, NULL) < 0) {
        const gchar *detail = io->has_error && io->error[0]
            ? io->error : "cannot read stream info";
        *error = g_strdup_printf("cannot read %s info (%s)", label, detail);
        range_format_close(&fmt);
        return FALSE;
    }
    *out = fmt;
    return TRUE;
}

/* Opens one HTTP(S) input and reads its stream info.  Used for the video (or
 * muxed) URL and, for adaptive quality, the audio-only URL. */
static gboolean
open_http_input(const gchar *url, FtPlayer *player, gint generation,
                AVFormatContext **out, const gchar *label, gchar **error)
{
    gchar *last_error = NULL;

    for (gint attempt = 0; attempt < OPEN_ATTEMPTS; attempt++) {
        g_clear_pointer(&last_error, g_free);
        if (attempt > 0)
            g_usleep(OPEN_RETRY_DELAY_US);
        if (open_http_input_once(url, player, generation, out, label,
                                 &last_error))
            return TRUE;
        /* A 4xx rejection from the CDN cannot recover by hammering the same
         * signed URL; let the caller refresh it instead. */
        if (last_error && strstr(last_error, "HTTP 4"))
            break;
        if (attempt + 1 < OPEN_ATTEMPTS)
            g_message("%s open failed (%s); retrying", label, last_error);
    }

    *error = last_error;
    return FALSE;
}

typedef struct {
    const gchar *url;
    FtPlayer *player;
    gint generation;
    const gchar *label;
    AVFormatContext *fmt;
    gchar *error;
    gboolean ok;
} InputOpenJob;

static gpointer
open_input_job(gpointer data)
{
    InputOpenJob *job = data;
    job->ok = open_http_input(job->url, job->player, job->generation,
                              &job->fmt, job->label, &job->error);
    return NULL;
}

static void
open_worker(GTask *task, gpointer source, gpointer task_data,
            GCancellable *cancellable)
{
    (void)task; (void)source; (void)cancellable;
    OpenResult *r = task_data;

    ensure_network_init();

    /* Adaptive formats expose picture and sound as independent URLs.  Open
     * both at once so the audio connection does not add to startup latency. */
    InputOpenJob audio_job = {
        .url = r->audio_url,
        .player = r->player,
        .generation = (gint)r->generation,
        .label = "audio stream",
    };
    GThread *audio_thread = r->audio_url
        ? g_thread_new("audio-open", open_input_job, &audio_job)
        : NULL;

    gboolean video_ok =
        open_http_input(r->url, r->player, (gint)r->generation, &r->fmt,
                        "video stream", &r->error);

    if (audio_thread)
        g_thread_join(audio_thread);
    r->audio_fmt = audio_job.fmt;
    audio_job.fmt = NULL;

    if (!video_ok) {
        g_free(audio_job.error);
        return;
    }
    if (r->audio_url && !audio_job.ok) {
        r->error = audio_job.error;
        audio_job.error = NULL;
        return;
    }

    AVBufferRef *hw_device = NULL;
    if (g_getenv("OPENLECTURE_DISABLE_VAAPI")) {
        hw_device = NULL;
    } else if (av_hwdevice_ctx_create(&hw_device, AV_HWDEVICE_TYPE_VAAPI,
                                      NULL, NULL, 0) < 0) {
        hw_device = NULL;
    }

    gboolean hw_video = FALSE, hw_audio = FALSE;
    gboolean have_video = open_decoder(r->fmt, AVMEDIA_TYPE_VIDEO,
                                       &r->video_index, &r->vdec,
                                       hw_device, &hw_video);
    gboolean have_audio = open_decoder(r->audio_fmt ? r->audio_fmt : r->fmt,
                                       AVMEDIA_TYPE_AUDIO,
                                       &r->audio_index, &r->adec,
                                       NULL, &hw_audio);

    r->hw_device = hw_device;
    r->hw_decoding = hw_video;
    if (!hw_video && r->hw_device)
        av_buffer_unref(&r->hw_device);

    if (r->audio_url && !have_audio) {
        r->error = g_strdup("audio stream has no playable audio");
        return;
    }
    if (!have_video && !have_audio) {
        r->error = g_strdup("stream has no playable audio or video");
        return;
    }

    if (have_video) {
        AVCodecParameters *par = r->fmt->streams[r->video_index]->codecpar;
        r->width = par->width > 0 ? par->width : r->vdec->width;
        r->height = par->height > 0 ? par->height : r->vdec->height;
        if (r->width <= 0 || r->height <= 0) {
            r->error = g_strdup("invalid video dimensions");
            return;
        }

        /* Hardware frames only reveal their transfer format on the first
         * decoded frame, so the scaler is created lazily in the decode loop. */
        if (!r->hw_decoding) {
            r->sws = sws_getContext(r->width, r->height, r->vdec->pix_fmt,
                                    r->width, r->height, AV_PIX_FMT_BGRA,
                                    SWS_FAST_BILINEAR, NULL, NULL, NULL);
            if (!r->sws) {
                r->error = g_strdup("cannot create video scaler");
                return;
            }
        }
    }

    if (have_audio) {
        AVChannelLayout in_layout = { 0 };
        if (r->adec->ch_layout.nb_channels > 0)
            av_channel_layout_copy(&in_layout, &r->adec->ch_layout);
        else
            av_channel_layout_default(&in_layout, 2);

        AVChannelLayout out_layout = AV_CHANNEL_LAYOUT_STEREO;
        int err = swr_alloc_set_opts2(&r->swr,
                                      &out_layout, AV_SAMPLE_FMT_S16, AUDIO_OUT_RATE,
                                      &in_layout, r->adec->sample_fmt,
                                      r->adec->sample_rate, 0, NULL);
        av_channel_layout_uninit(&in_layout);

        if (err < 0 || !r->swr || swr_init(r->swr) < 0) {
            if (r->swr) swr_free(&r->swr);
            r->error = g_strdup("cannot create audio resampler");
            return;
        }
    }

    if (r->fmt->duration != AV_NOPTS_VALUE && r->fmt->duration > 0) {
        r->duration = (gdouble)r->fmt->duration / AV_TIME_BASE;
    } else if (r->video_index >= 0) {
        AVStream *s = r->fmt->streams[r->video_index];
        if (s->duration != AV_NOPTS_VALUE)
            r->duration = (gdouble)s->duration * av_q2d(s->time_base);
    }
    /* Video-only inputs sometimes omit their duration; the audio track
     * usually carries it. */
    if (r->duration <= 0 && r->audio_fmt &&
        r->audio_fmt->duration != AV_NOPTS_VALUE &&
        r->audio_fmt->duration > 0)
        r->duration = (gdouble)r->audio_fmt->duration / AV_TIME_BASE;

    r->ok = TRUE;
}

static void
open_done(GObject *source, GAsyncResult *res, gpointer user_data)
{
    (void)source;
    OpenResult *r = user_data;
    FtPlayer *p = r->player;

    /* A newer load or stop happened while opening.  Report an error so
     * callers can release their references. */
    if (r->generation != (guint)g_atomic_int_get(&p->load_generation)) {
        open_result_clear(r);
        if (r->callback)
            r->callback(FALSE, "cancelled", r->callback_data);
        g_free(r->url);
        g_free(r->audio_url);
        g_free(r);
        return;
    }

    if (!r->ok) {
        gchar *msg = g_strdup(r->error ? r->error : "cannot open stream");
        open_result_clear(r);
        p->state = FT_PLAYER_ERROR;
        g_free(p->last_error);
        p->last_error = g_strdup(msg);
        if (r->callback)
            r->callback(FALSE, msg, r->callback_data);
        g_free(msg);
        g_free(r->url);
        g_free(r->audio_url);
        g_free(r);
        return;
    }

    p->fmt_ctx = r->fmt;
    p->audio_fmt_ctx = r->audio_fmt;
    p->video_dec_ctx = r->vdec;
    p->audio_dec_ctx = r->adec;
    p->video_stream_index = r->video_index;
    p->audio_stream_index = r->audio_index;
    p->sws_ctx = r->sws;
    p->swr_ctx = r->swr;
    p->video_width = r->width;
    p->video_height = r->height;
    p->duration = r->duration;
    p->hw_device_ref = r->hw_device;
    p->hw_decoding = r->hw_decoding;
    player_install_interrupt(p);
    g_message("video decode path: %s (%dx%d, %s audio)",
              p->hw_decoding ? "VAAPI" : "software",
              p->video_width, p->video_height,
              p->audio_fmt_ctx ? "split" : "muxed");

    r->fmt = NULL;
    r->audio_fmt = NULL;
    r->vdec = NULL;
    r->adec = NULL;
    r->sws = NULL;
    r->swr = NULL;
    r->hw_device = NULL;

    p->frame = av_frame_alloc();
    p->packet = av_packet_alloc();
    if (p->audio_fmt_ctx)
        p->audio_packet = av_packet_alloc();
    if (p->hw_decoding)
        p->rgb_frame = av_frame_alloc();

    if (p->video_stream_index >= 0) {
        int stride = p->video_width * 4;
        gsize size = (gsize)stride * (gsize)p->video_height;

        g_mutex_lock(&p->frame_lock);
        p->frame_stride = stride;
        p->frame_size = size;
        p->front_buf = g_malloc0(size);
        p->back_buf = g_malloc0(size);
        p->frame_posted = FALSE;
        g_mutex_unlock(&p->frame_lock);
    }

    p->await_first_frame = p->video_stream_index >= 0 ? 1 : 0;
    if (p->audio_stream_index >= 0)
        player_open_audio(p);

    p->audio_clock = 0;
    p->video_clock = 0;
    p->external_clock = 0;
    p->sync_start_us = g_get_monotonic_time();
    p->sync_start_pts = 0;
    g_atomic_int_set(&p->seek_pending, FALSE);
    p->state = FT_PLAYER_IDLE;
    g_clear_pointer(&p->last_error, g_free);

    FtPlayerReadyFunc cb = r->callback;
    gpointer cb_data = r->callback_data;
    g_free(r->url);
    g_free(r->audio_url);
    g_free(r);

    if (cb)
        cb(TRUE, NULL, cb_data);
}

static void
player_load_async(FtPlayer *player, const gchar *stream_url,
                  const gchar *audio_url, FtVideoSurface video_area,
                  FtPlayerReadyFunc callback, gpointer user_data)
{
    g_return_if_fail(player && stream_url);

    ft_player_stop(player);

    g_clear_pointer(&player->last_error, g_free);
    player->stream_url = g_strdup(stream_url);
    player->audio_url = g_strdup(audio_url);
#ifndef FT_ANDROID
    if (video_area)
        player->gtk_picture = g_object_ref(video_area);
#else
    (void)video_area;
#endif
    player->state = FT_PLAYER_LOADING;

    OpenResult *r = g_new0(OpenResult, 1);
    r->player = player;
    r->url = g_strdup(stream_url);
    r->audio_url = g_strdup(audio_url);
    r->generation = (guint)g_atomic_int_get(&player->load_generation);
    r->video_index = -1;
    r->audio_index = -1;
    r->callback = callback;
    r->callback_data = user_data;

    GTask *task = g_task_new(NULL, NULL, open_done, r);
    g_task_set_task_data(task, r, NULL);   /* freed in open_done() */
    g_task_run_in_thread(task, open_worker);
    g_object_unref(task);
}

void
ft_player_load_async(FtPlayer *player, const gchar *stream_url,
                     FtVideoSurface video_area, FtPlayerReadyFunc callback,
                     gpointer user_data)
{
    player_load_async(player, stream_url, NULL, video_area, callback,
                      user_data);
}

void
ft_player_load_async2(FtPlayer *player, const gchar *stream_url,
                      const gchar *audio_url, FtVideoSurface video_area,
                      FtPlayerReadyFunc callback, gpointer user_data)
{
    player_load_async(player, stream_url, audio_url, video_area, callback,
                      user_data);
}

gboolean
ft_player_load(FtPlayer *player, const gchar *stream_url,
               FtVideoSurface video_area)
{
    g_return_val_if_fail(player && stream_url, FALSE);

    ft_player_stop(player);
    g_clear_pointer(&player->last_error, g_free);
    player->stream_url = g_strdup(stream_url);
#ifndef FT_ANDROID
    if (video_area)
        player->gtk_picture = g_object_ref(video_area);
#else
    (void)video_area;
#endif

    OpenResult r = { 0 };
    r.player = player;
    r.url = (gchar *)stream_url;
    r.generation = (guint)g_atomic_int_get(&player->load_generation);
    r.video_index = -1;
    r.audio_index = -1;
    open_worker(NULL, NULL, &r, NULL);

    if (!r.ok) {
        g_warning("player load failed: %s", r.error ? r.error : "unknown");
        open_result_clear(&r);
        player->state = FT_PLAYER_ERROR;
        return FALSE;
    }

    player->fmt_ctx = r.fmt;
    player->audio_fmt_ctx = r.audio_fmt;
    player->video_dec_ctx = r.vdec;
    player->audio_dec_ctx = r.adec;
    player->video_stream_index = r.video_index;
    player->audio_stream_index = r.audio_index;
    player->sws_ctx = r.sws;
    player->swr_ctx = r.swr;
    player->video_width = r.width;
    player->video_height = r.height;
    player->duration = r.duration;
    player->hw_device_ref = r.hw_device;
    player->hw_decoding = r.hw_decoding;
    r.hw_device = NULL;
    player_install_interrupt(player);
    g_message("video decode path: %s (%dx%d)",
              player->hw_decoding ? "VAAPI" : "software",
              player->video_width, player->video_height);

    player->frame = av_frame_alloc();
    player->packet = av_packet_alloc();
    if (player->audio_fmt_ctx)
        player->audio_packet = av_packet_alloc();
    if (player->hw_decoding)
        player->rgb_frame = av_frame_alloc();

    if (player->video_stream_index >= 0) {
        int stride = player->video_width * 4;
        gsize size = (gsize)stride * (gsize)player->video_height;
        g_mutex_lock(&player->frame_lock);
        player->frame_stride = stride;
        player->frame_size = size;
        player->front_buf = g_malloc0(size);
        player->back_buf = g_malloc0(size);
        player->frame_posted = FALSE;
        g_mutex_unlock(&player->frame_lock);
    }

    player->await_first_frame = player->video_stream_index >= 0 ? 1 : 0;
    if (player->audio_stream_index >= 0)
        player_open_audio(player);

    player->sync_start_us = g_get_monotonic_time();
    player->state = FT_PLAYER_IDLE;
    return TRUE;
}

void
ft_player_play(FtPlayer *p)
{
    if (!p) return;

    /* Play can arrive while the stream is still loading; there is nothing to
     * read yet, and open_done() calls play again, so ignoring it is safe. */
    if (!p->fmt_ctx || !p->packet)
        return;

    /* A decode/reader failure leaves a finished SDL thread handle behind.
     * Tear that down and start a fresh decode generation instead of silently
     * accepting PLAYING with no thread behind it. */
    if (p->state == FT_PLAYER_ERROR) {
        gdouble target = ft_player_get_position(p);
        if (!(target >= 0))
            target = 0;
        if (p->duration > 0 && target > p->duration)
            target = p->duration;
        player_recover_from_error(p, target);
        p->state = FT_PLAYER_PLAYING;
        if (p->audio_opened && !g_atomic_int_get(&p->await_first_frame))
            SDL_PauseAudioDevice(p->audio_dev, 0);
        if (!p->thread)
            ft_player_start_decode(p);
        return;
    }

    /* Re-anchor the fallback clock at the resume position, or the pause would
     * be counted as playback time and video frames would race. */
    gboolean was_paused = p->state == FT_PLAYER_PAUSED;
    gdouble resume_pos = was_paused ? ft_player_get_position(p) : 0;

    /* Replay after EOF: join the finished thread, rewind, start a new one. */
    if (p->state == FT_PLAYER_ENDED && p->thread) {
        SDL_WaitThread(p->thread, NULL);
        p->thread = NULL;
        player_request_seek(p, 0);
        p->external_clock = 0;
    }

    if (was_paused && p->thread) {
        p->sync_start_us = g_get_monotonic_time();
        p->sync_start_pts = resume_pos;
        p->external_clock = resume_pos;
    }

    if (p->audio_opened && !g_atomic_int_get(&p->await_first_frame))
        SDL_PauseAudioDevice(p->audio_dev, 0);
    p->state = FT_PLAYER_PLAYING;
    if (!p->thread)
        ft_player_start_decode(p);
}

void
ft_player_pause(FtPlayer *p)
{
    if (!p) return;
    p->state = FT_PLAYER_PAUSED;
    if (p->audio_opened)
        SDL_PauseAudioDevice(p->audio_dev, 1);
}

void
ft_player_stop(FtPlayer *p)
{
    if (!p) return;

    g_atomic_int_inc(&p->load_generation);

    p->quit = TRUE;
    g_mutex_lock(&p->read_lock);
    g_cond_broadcast(&p->read_cond);
    g_mutex_unlock(&p->read_lock);
    if (p->thread) {
        SDL_WaitThread(p->thread, NULL);
        p->thread = NULL;
    }
    player_join_readers(p);
    p->quit = FALSE;

    g_mutex_lock(&p->read_lock);
    p->reader_paused = FALSE;
    p->reader_abort = FALSE;
    p->read_error = FALSE;
    g_cond_broadcast(&p->read_cond);
    g_mutex_unlock(&p->read_lock);

    /* Drop a queued frame upload before the buffers are released, or the idle
     * callback would read front_buf after it is freed.  The decode thread is
     * joined, so no new idle can be posted from here on. */
    if (p->frame_idle_id > 0) {
        g_source_remove(p->frame_idle_id);
        p->frame_idle_id = 0;
    }

    player_close_media(p);
#ifndef FT_ANDROID
    g_clear_object(&p->gtk_picture);
#endif
    g_clear_pointer(&p->stream_url, g_free);
    g_clear_pointer(&p->audio_url, g_free);

    p->state = FT_PLAYER_IDLE;
    p->audio_clock = 0;
    p->video_clock = 0;
    p->external_clock = 0;
    g_atomic_int_set(&p->seek_pending, FALSE);
    player_set_seek_skip_until(p, 0);
    p->last_resync_us = 0;
    g_clear_pointer(&p->last_error, g_free);
}

void
ft_player_seek(FtPlayer *p, gdouble seconds)
{
    if (!p || !p->fmt_ctx || !p->packet || seconds < 0)
        return;

    if (p->duration > 0 && seconds > p->duration)
        seconds = p->duration;
    if (p->perf_enabled)
        g_message("PLAYER seek requested  %.2fs  state=%d  pos=%.2fs",
                  seconds, p->state, ft_player_get_position(p));

    /* Seeking after a decode/reader error must also recover the dead thread
     * and reader state, otherwise the seek is accepted but never processed. */
    if (p->state == FT_PLAYER_ERROR) {
        player_recover_from_error(p, seconds);
        p->state = FT_PLAYER_PLAYING;
        if (!p->thread)
            ft_player_start_decode(p);
        return;
    }

    /* The decode thread exits at EOF; join it so a seek can start a new one. */
    if (p->state == FT_PLAYER_ENDED && p->thread) {
        SDL_WaitThread(p->thread, NULL);
        p->thread = NULL;
    }

    /* Publish the target and invalidate pictures from the old position
     * before the decode thread starts tearing the current seek down. */
    player_request_seek(p, seconds);
    p->last_resync_us = g_get_monotonic_time();
    /* Publish the target immediately.  The UI poll must not fall back to the
     * old audio clock while the decode thread is still tearing down the
     * previous position. */
    p->audio_clock = seconds;
    p->video_clock = seconds;
    p->external_clock = seconds;

    /* Wake a decode thread waiting for a stalled input, and idle the readers
     * before the context is repositioned. */
    g_mutex_lock(&p->read_lock);
    g_cond_broadcast(&p->read_cond);
    g_mutex_unlock(&p->read_lock);

    if (p->state == FT_PLAYER_ENDED || p->state == FT_PLAYER_IDLE) {
        p->state = FT_PLAYER_PLAYING;
        if (!p->thread)
            ft_player_start_decode(p);
    }
}

void
ft_player_set_volume(FtPlayer *p, gdouble volume)
{
    if (!p)
        return;
    if (volume < 0) volume = 0;
    if (volume > 1) volume = 1;
    g_atomic_int_set(&p->volume_pct, (gint)(volume * 100.0 + 0.5));
}

gdouble
ft_player_get_volume(FtPlayer *p)
{
    return p ? g_atomic_int_get(&p->volume_pct) / 100.0 : 1.0;
}

void
ft_player_set_speed(FtPlayer *p, gdouble speed)
{
    if (!p)
        return;
    if (speed < 0.5) speed = 0.5;
    if (speed > 2.0) speed = 2.0;

    gint pct = (gint)(speed * 100.0 + 0.5);
    if (g_atomic_int_get(&p->speed_pct) == pct)
        return;
    g_atomic_int_set(&p->speed_pct, pct);

    if (!p->audio_opened)
        return;

    player_rebuild_speed_stream(p);
    /* Drop audio already queued at the old rate so the change is audible
     * immediately; the decode thread refills from the current position. */
    g_mutex_lock(&p->audio_lock);
    if (p->audio_dev)
        SDL_ClearQueuedAudio(p->audio_dev);
    g_mutex_unlock(&p->audio_lock);
}

gdouble
ft_player_get_speed(FtPlayer *p)
{
    return p ? g_atomic_int_get(&p->speed_pct) / 100.0 : 1.0;
}

gdouble
ft_player_get_duration(FtPlayer *p)
{
    return p ? p->duration : 0;
}

static gdouble
audible_audio_clock(FtPlayer *p)
{
    if (!p->audio_opened || !p->audio_dev)
        return -1;

    /* While waiting for the first video frame the device is paused, so queued
     * audio never drains; report unavailable and use the monotonic clock. */
    if (g_atomic_int_get(&p->await_first_frame))
        return -1;

    /* No meaningful audio clock before the first audio frame; returning 0
     * would make every early video frame wait out the pacing guard. */
    if (p->audio_clock <= 0)
        return -1;

    guint queued = SDL_GetQueuedAudioSize(p->audio_dev);

    /* An empty queue means the device consumed everything we decoded, so the
     * audio clock cannot advance; callers fall back to the monotonic clock. */
    if (queued == 0)
        return -1;

    gdouble bytes_per_sec = (gdouble)AUDIO_OUT_RATE * AUDIO_OUT_CH * 2;
    gdouble speed = g_atomic_int_get(&p->speed_pct) / 100.0;
    if (speed <= 0)
        speed = 1.0;
    /* Queued bytes are in the device's 48 kHz timeline; at 2x they represent
     * twice as much media time, so the remaining time scales with the rate. */
    return p->audio_clock - ((gdouble)queued / bytes_per_sec) * speed;
}

gdouble
ft_player_get_position(FtPlayer *p)
{
    if (!p) return 0;

    gdouble t;

    if (player_seek_is_pending(p)) {
        t = player_seek_target(p);
    } else if (p->audio_stream_index >= 0) {
        gdouble ac = audible_audio_clock(p);
        if (ac >= 0) {
            t = ac;
        } else if (p->state == FT_PLAYER_PLAYING &&
                   p->video_clock > p->audio_clock) {
            /* The device underran and the last queued audio PTS is stale.
             * Follow the picture instead of freezing the clock mid-video. */
            t = p->video_clock;
        } else {
            t = p->audio_clock;
        }
    } else if (p->video_clock > 0) {
        t = p->video_clock;
    } else {
        t = p->external_clock;
    }

    if (t < 0) t = 0;
    if (p->duration > 0 && t > p->duration) t = p->duration;
    return t;
}

FtPlayerState
ft_player_get_state(FtPlayer *p)
{
    return p ? p->state : FT_PLAYER_IDLE;
}

const gchar *
ft_player_get_error(FtPlayer *p)
{
    return p ? p->last_error : NULL;
}

gboolean
ft_player_is_buffering(FtPlayer *p)
{
    /* seek_pending covers the interval between the UI request and do_seek()
     * reaching the point where it can wait for a new picture.  Without it the
     * spinner stays hidden while the old frame is still on screen. */
    return p && (player_seek_is_pending(p) ||
                 g_atomic_int_get(&p->await_first_frame) != 0);
}

/* Optional diagnostics for playback smoothness: OPENLECTURE_PLAYER_STATS=1
 * prints decoded-frame rate plus decode/convert/texture costs every two
 * seconds.  Kept out of normal runs so the log stays quiet. */
static void
player_perf_report(FtPlayer *p, gboolean force)
{
    if (!p || !p->perf_enabled)
        return;

    gint64 now = g_get_monotonic_time();
    gint64 elapsed = now - p->perf_last_us;
    if (!force && elapsed < 2 * G_USEC_PER_SEC)
        return;

    gdouble seconds = elapsed > 0 ? elapsed / 1e6 : 1.0;
    gdouble nframes = p->perf_frames > 0 ? (gdouble)p->perf_frames : 1.0;
    gdouble span_pts = p->perf_last_pts - p->perf_first_pts;
    gdouble span_wall = (p->perf_last_wall - p->perf_first_wall) / 1e6;
    gint64 texture_us = g_atomic_int_get(&p->perf_texture_us);
    gdouble audible = audible_audio_clock(p);
    gdouble queued_s = p->audio_dev
        ? (gdouble)SDL_GetQueuedAudioSize(p->audio_dev) /
          (AUDIO_OUT_RATE * AUDIO_OUT_CH * 2) : 0;

    g_mutex_lock(&p->read_lock);
    guint vq_pkts = g_queue_get_length(p->video_packets);
    guint aq_pkts = g_queue_get_length(p->audio_packets);
    gsize vq_bytes = p->video_packet_bytes;
    gsize aq_bytes = p->audio_packet_bytes;
    gboolean veof = p->reader_eof_video;
    gboolean aeof = p->reader_eof_audio;
    gint readers_busy = g_atomic_int_get(&p->readers_busy);
    g_mutex_unlock(&p->read_lock);

    g_message("PLAYER stats  %.1f fps  late %" G_GUINT64_FORMAT
              "  drops %" G_GUINT64_FORMAT "  coalesced %" G_GUINT64_FORMAT
              "  span %.2f/%.2f s"
              "  vpkt %" G_GUINT64_FORMAT "  apkt %" G_GUINT64_FORMAT
              "  rx %" G_GUINT64_FORMAT "  dec %" G_GUINT64_FORMAT
              "  rxfail %" G_GUINT64_FORMAT " (err %d)"
              "  nobuf %" G_GUINT64_FORMAT "  nosws %" G_GUINT64_FORMAT
              "  skip %" G_GUINT64_FORMAT
              "  resync %" G_GUINT64_FORMAT
              "  xferfail %" G_GUINT64_FORMAT
              " (err %d)"
              "  decode %.1f/%.1f ms  send %.1f ms  xfer %.1f ms"
              "  scale %.1f ms  wait %.1f ms  convert %.1f/%.1f ms"
              "  texture %.1f ms"
              "  clock a=%.2f q=%.2f ac=%.2f vc=%.2f pos=%.2f"
              "  vq %u/%.1fMB  aq %u/%.1fKB  eof %d/%d busy %d",
              p->perf_frames / seconds,
              p->perf_late_frames, p->perf_late_drops, p->perf_coalesced,
              span_pts, span_wall,
              p->perf_video_pkts, p->perf_audio_pkts, p->perf_receive_calls,
              p->perf_decoded, p->perf_receive_fail, p->perf_last_receive_err,
              p->perf_no_buffer, p->perf_no_scaler,
              p->perf_seek_skips, p->perf_resyncs,
              p->perf_transfer_fail, p->perf_last_transfer_err,
              p->perf_decode_us / (1000.0 * nframes),
              p->perf_max_decode_us / 1000.0,
              p->perf_send_us / (1000.0 * nframes),
              p->perf_xfer_us / (1000.0 * nframes),
              p->perf_scale_us / (1000.0 * nframes),
              p->perf_wait_us / (1000.0 * nframes),
              p->perf_convert_us / (1000.0 * nframes),
              p->perf_max_convert_us / 1000.0,
              texture_us / (1000.0 * nframes),
              audible, queued_s, p->audio_clock, p->video_clock,
              ft_player_get_position(p),
              vq_pkts, vq_bytes / (1024.0 * 1024.0),
              aq_pkts, aq_bytes / 1024.0, veof, aeof, readers_busy);

    p->perf_last_us = now;
    p->perf_first_wall = 0;
    p->perf_last_wall = 0;
    p->perf_frames = 0;
    p->perf_video_pkts = 0;
    p->perf_audio_pkts = 0;
    p->perf_receive_calls = 0;
    p->perf_decoded = 0;
    p->perf_receive_fail = 0;
    p->perf_no_buffer = 0;
    p->perf_no_scaler = 0;
    p->perf_seek_skips = 0;
    p->perf_transfer_fail = 0;
    p->perf_late_frames = 0;
    p->perf_late_drops = 0;
    p->perf_coalesced = 0;
    p->perf_resyncs = 0;
    p->perf_decode_us = 0;
    p->perf_send_us = 0;
    p->perf_wait_us = 0;
    p->perf_xfer_us = 0;
    p->perf_scale_us = 0;
    p->perf_convert_us = 0;
    p->perf_max_decode_us = 0;
    p->perf_max_convert_us = 0;
    g_atomic_int_set(&p->perf_texture_us, 0);
}

static gboolean
push_frame_idle(gpointer user_data)
{
    FtPlayer *p = user_data;
    guint8 *snapshot = NULL;
    gsize size = 0;
    gint stride = 0, w = 0, h = 0;
    gboolean post_seek = FALSE;

    gint64 started = g_get_monotonic_time();

    g_mutex_lock(&p->frame_lock);
    p->frame_idle_id = 0;
    post_seek = p->front_is_post_seek;
    if (p->front_buf && p->frame_size > 0) {
        size = p->frame_size;
        stride = p->frame_stride;
        w = p->video_width;
        h = p->video_height;
        snapshot = g_malloc(size);
        memcpy(snapshot, p->front_buf, size);
    }
    p->frame_posted = FALSE;
    g_mutex_unlock(&p->frame_lock);

    if (!snapshot)
        return G_SOURCE_REMOVE;

#ifdef FT_ANDROID
    if (p->frame_cb && w > 0 && h > 0 && stride > 0) {
        p->frame_cb(snapshot, w, h, stride, p->frame_cb_data);
    }
    g_free(snapshot);
#else
    if (p->gtk_picture && w > 0 && h > 0 && stride > 0) {
        GBytes *bytes = g_bytes_new_take(snapshot, size);
        GdkTexture *tex = gdk_memory_texture_new(w, h, GDK_MEMORY_DEFAULT,
                                                 bytes, stride);
        g_bytes_unref(bytes);

        g_clear_object(&p->gtk_texture);
        p->gtk_texture = tex;
        gtk_picture_set_paintable(GTK_PICTURE(p->gtk_picture),
                                  GDK_PAINTABLE(tex));
    } else {
        g_free(snapshot);
    }
#endif

    if (p->perf_enabled)
        g_atomic_int_add(&p->perf_texture_us,
                         (gint)(g_get_monotonic_time() - started));

    /* First picture after load/seek is on screen: let the soundtrack start.
     * Running on the main thread means the texture is already committed.  A
     * queued callback from before the seek may run first; it must not release
     * the audio while the front buffer still shows the old position.  Re-check
     * after the upload because do_seek() may have invalidated the buffer while
     * this callback was copying it. */
    if (post_seek) {
        g_mutex_lock(&p->frame_lock);
        gboolean still_post_seek = p->front_is_post_seek;
        g_mutex_unlock(&p->frame_lock);
        if (still_post_seek)
            player_release_audio_after_first_frame(p);
    }

    return G_SOURCE_REMOVE;
}

static void
publish_video_frame(FtPlayer *p)
{
    gboolean post = FALSE;

    g_mutex_lock(&p->frame_lock);
    if (p->front_buf && p->back_buf) {
        guint8 *tmp = p->front_buf;
        p->front_buf = p->back_buf;
        p->back_buf = tmp;
        p->front_is_post_seek = TRUE;
        if (!p->frame_posted) {
            p->frame_posted = TRUE;
            post = TRUE;
        } else if (p->perf_enabled) {
            p->perf_coalesced++;
        }
    }
    g_mutex_unlock(&p->frame_lock);

    if (post) {
        /* Tracked so ft_player_stop() can cancel it before freeing the frame
         * buffers.  frame_posted stays TRUE until the callback runs, so at
         * most one idle is queued. */
        g_mutex_lock(&p->frame_lock);
        p->frame_idle_id = g_idle_add_full(G_PRIORITY_DEFAULT,
                                           push_frame_idle, p, NULL);
        g_mutex_unlock(&p->frame_lock);
    }
}

static void
do_seek(FtPlayer *p)
{
    gdouble target = player_seek_target(p);
    int64_t ts = (int64_t)(target * AV_TIME_BASE);
    if (p->perf_enabled)
        g_message("PLAYER seek  target %.2fs", target);

    /* Stop the readers and wait for any in-flight av_read_frame() to leave.
     * seek_pending also makes the AVIO interrupt callback abort a network
     * read, so the wait ends at the next FFmpeg I/O check. */
    g_mutex_lock(&p->read_lock);
    p->reader_paused = TRUE;
    g_cond_broadcast(&p->read_cond);
    while (g_atomic_int_get(&p->readers_busy) > 0)
        g_cond_wait(&p->read_cond, &p->read_lock);
    g_mutex_unlock(&p->read_lock);

    /* Packets buffered before the seek belong to the old position. */
    player_flush_packets(p);

    /* Allow the seek itself to run even though seek_pending is still set. */
    p->seeking_now = TRUE;
    if (av_seek_frame(p->fmt_ctx, -1, ts, AVSEEK_FLAG_BACKWARD) < 0)
        g_warning("seek to %.2f failed", target);
    if (p->audio_fmt_ctx &&
        av_seek_frame(p->audio_fmt_ctx, -1, ts, AVSEEK_FLAG_BACKWARD) < 0)
        g_warning("audio seek to %.2f failed", target);
    p->seeking_now = FALSE;

    if (p->video_dec_ctx) avcodec_flush_buffers(p->video_dec_ctx);
    if (p->audio_dec_ctx) avcodec_flush_buffers(p->audio_dec_ctx);
    if (p->swr_ctx) swr_convert(p->swr_ctx, NULL, 0, NULL, 0);

    /* Mute and pause until the seek's first video frame is shown, otherwise
     * audio starts over a frozen picture.  push_frame_idle() clears the flag.
     * Invalidate the old front buffer first: a frame upload queued before the
     * seek must not be allowed to release the audio. */
    g_mutex_lock(&p->frame_lock);
    p->front_is_post_seek = FALSE;
    g_mutex_unlock(&p->frame_lock);

    if (p->audio_opened) {
        g_mutex_lock(&p->audio_lock);
        if (p->speed_stream)
            SDL_AudioStreamClear(p->speed_stream);
        SDL_ClearQueuedAudio(p->audio_dev);
        g_mutex_unlock(&p->audio_lock);
        SDL_PauseAudioDevice(p->audio_dev, 1);
    }
    g_atomic_int_set(&p->await_first_frame,
                     p->video_stream_index >= 0 ? 1 : 0);

    p->audio_clock = target;
    p->video_clock = target;
    p->external_clock = target;
    player_set_seek_skip_until(p, target);
    p->last_resync_us = g_get_monotonic_time();
    p->sync_start_us = g_get_monotonic_time();
    p->sync_start_pts = target;

    g_mutex_lock(&p->read_lock);
    g_atomic_int_set(&p->seek_pending, FALSE);
    p->reader_paused = FALSE;
    g_cond_broadcast(&p->read_cond);
    g_mutex_unlock(&p->read_lock);
}

/* Pace a video frame against the audible audio clock (or wall clock). */
static void
wait_for_frame_pts(FtPlayer *p, gdouble pts)
{
    gint guard = 0;
    while (!p->quit && !player_seek_is_pending(p) &&
           p->state == FT_PLAYER_PLAYING && guard++ < 2000) {
        gdouble audible = audible_audio_clock(p);
        if (audible >= 0) {
            if (pts <= audible + 0.02)
                return;
        } else {
            gdouble elapsed = (g_get_monotonic_time() - p->sync_start_us) / 1e6;
            if (p->sync_start_pts + elapsed >= pts - 0.005)
                return;
        }
        /* 1 ms polling keeps 60 fps frame delivery within half a frame of
         * its due time; the old 4 ms sleep added visible timing jitter. */
        SDL_Delay(1);
    }
}

/* Pull one decoded video frame, convert/publish it, and return TRUE.  FALSE
 * means the decoder has no frame ready (EAGAIN/EOF) or playback was
 * interrupted by a seek/quit. */
static gboolean
receive_video_frame(FtPlayer *p)
{
    if (p->quit || player_seek_is_pending(p))
        return FALSE;

    if (p->perf_enabled)
        p->perf_receive_calls++;

    gint64 t0 = g_get_monotonic_time();
    int rx = avcodec_receive_frame(p->video_dec_ctx, p->frame);
    if (rx < 0) {
        if (p->perf_enabled) {
            p->perf_receive_fail++;
            p->perf_last_receive_err = rx;
        }
        return FALSE;
    }
    if (p->perf_enabled)
        p->perf_decoded++;
    gint64 t1 = g_get_monotonic_time();

    AVStream *st = p->fmt_ctx->streams[p->video_stream_index];
    gdouble pts = (gdouble)p->frame->best_effort_timestamp *
                  av_q2d(st->time_base);

    if (pts + 0.05 < player_seek_skip_until(p)) {
        if (p->perf_enabled)
            p->perf_seek_skips++;
        av_frame_unref(p->frame);
        return TRUE;
    }

    wait_for_frame_pts(p, pts);
    gint64 t2 = g_get_monotonic_time();

    gdouble audible = audible_audio_clock(p);
    if (audible >= 0 && pts + 0.5 < audible) {
        /* More than half a second behind: drop the frame and let the decoder
         * catch up instead of replaying a backlog after a network hiccup. */
        if (p->perf_enabled)
            p->perf_late_drops++;
        av_frame_unref(p->frame);
        return TRUE;
    }

    AVFrame *src = p->frame;
    if (p->hw_decoding && p->frame->format == AV_PIX_FMT_VAAPI) {
        if (!p->rgb_frame)
            p->rgb_frame = av_frame_alloc();
        if (p->rgb_frame)
            av_frame_unref(p->rgb_frame);
        int xfer = p->rgb_frame
            ? av_hwframe_transfer_data(p->rgb_frame, p->frame, 0)
            : AVERROR(ENOMEM);
        if (p->perf_enabled)
            p->perf_xfer_us += g_get_monotonic_time() - t2;
        if (xfer < 0) {
            if (p->perf_enabled) {
                p->perf_transfer_fail++;
                p->perf_last_transfer_err = xfer;
                if (p->perf_transfer_fail == 1) {
                    gchar errbuf[AV_ERROR_MAX_STRING_SIZE] = { 0 };
                    av_strerror(xfer, errbuf, sizeof(errbuf));
                    g_message("PLAYER hwframe transfer failed: %s", errbuf);
                }
            }
            av_frame_unref(p->frame);
            return TRUE;
        }
        src = p->rgb_frame;
    }

    /* Hardware frames only expose their transfer format after the first
     * frame, so the scaler is created here. */
    if (!p->sws_ctx) {
        p->sws_ctx = sws_getContext(
            src->width, src->height, src->format,
            p->video_width, p->video_height, AV_PIX_FMT_BGRA,
            SWS_FAST_BILINEAR, NULL, NULL, NULL);
    }

    if (p->perf_enabled && !p->perf_logged_frame) {
        p->perf_logged_frame = TRUE;
        g_message("PLAYER frame  src %dx%d fmt=%d  dst %dx%d  buffer=%p"
                  "  scaler=%p",
                  src->width, src->height, src->format,
                  p->video_width, p->video_height,
                  (void *)p->back_buf, (void *)p->sws_ctx);
    }

    if (!p->back_buf) {
        if (p->perf_enabled)
            p->perf_no_buffer++;
        av_frame_unref(p->frame);
        if (p->rgb_frame)
            av_frame_unref(p->rgb_frame);
        return TRUE;
    }
    if (!p->sws_ctx) {
        if (p->perf_enabled)
            p->perf_no_scaler++;
        av_frame_unref(p->frame);
        if (p->rgb_frame)
            av_frame_unref(p->rgb_frame);
        return TRUE;
    }

    if (p->back_buf && p->sws_ctx) {
        uint8_t *dst[4] = { p->back_buf, NULL, NULL, NULL };
        int dst_linesize[4] = { p->frame_stride, 0, 0, 0 };
        gint64 scale_start = g_get_monotonic_time();
        sws_scale(p->sws_ctx,
                  (const uint8_t * const *)src->data,
                  src->linesize, 0, src->height,
                  dst, dst_linesize);
        gint64 t3 = g_get_monotonic_time();
        if (p->perf_enabled)
            p->perf_scale_us += t3 - scale_start;
        if (p->perf_enabled) {
            gint64 decode_us = t1 - t0;
            gint64 wait_us = t2 - t1;
            gint64 convert_us = t3 - t2;
            p->perf_decode_us += decode_us;
            p->perf_wait_us += wait_us;
            p->perf_convert_us += convert_us;
            if (decode_us > p->perf_max_decode_us)
                p->perf_max_decode_us = decode_us;
            if (convert_us > p->perf_max_convert_us)
                p->perf_max_convert_us = convert_us;
            p->perf_frames++;
            if (p->perf_first_wall == 0) {
                p->perf_first_wall = t3;
                p->perf_first_pts = pts;
            }
            p->perf_last_wall = t3;
            p->perf_last_pts = pts;
            gdouble lateness = audible >= 0 ? audible - pts : 0;
            if (lateness > 0.05)
                p->perf_late_frames++;
        }
        p->video_clock = pts;
        p->external_clock = pts;
        publish_video_frame(p);
    }
    av_frame_unref(p->frame);
    if (p->rgb_frame)
        av_frame_unref(p->rgb_frame);
    return TRUE;
}

/* Feed one demuxed video packet to the decoder and publish every frame that
 * comes out.  Video packets always come from fmt_ctx, even with split audio. */
static void
decode_video_packet(FtPlayer *p, AVPacket *pkt)
{
    /* avcodec_send_packet() returns EAGAIN while the decoder holds frames.
     * Dropping the packet there starves the picture while audio plays, so
     * drain a frame and retry the same packet. */
    int guard = 0;
    for (;;) {
        if (p->quit || player_seek_is_pending(p))
            return;
        gint64 ts = g_get_monotonic_time();
        int ret = avcodec_send_packet(p->video_dec_ctx, pkt);
        if (p->perf_enabled)
            p->perf_send_us += g_get_monotonic_time() - ts;
        if (ret == AVERROR(EAGAIN)) {
            if (!receive_video_frame(p) || ++guard > 16)
                return;
            continue;
        }
        if (ret < 0)
            return;
        break;
    }

    while (receive_video_frame(p))
        ;
}

/* Converts through the speed stream when one is active, then queues the
 * resulting 48 kHz samples.  Returns TRUE when something was queued. */
static gboolean
player_queue_audio(FtPlayer *p, const guint8 *data, gsize bytes)
{
    gboolean queued = FALSE;

    g_mutex_lock(&p->audio_lock);
    if (p->speed_stream) {
        if (SDL_AudioStreamPut(p->speed_stream, data, (int)bytes) == 0) {
            int available = SDL_AudioStreamAvailable(p->speed_stream);
            if (available > 0) {
                if (available > p->speed_buf_size) {
                    g_free(p->speed_buf);
                    p->speed_buf = g_malloc(available);
                    p->speed_buf_size = available;
                }
                int got = SDL_AudioStreamGet(p->speed_stream,
                                             p->speed_buf, available);
                if (got > 0) {
                    SDL_QueueAudio(p->audio_dev, p->speed_buf, got);
                    queued = TRUE;
                }
            }
        }
    } else if (p->audio_dev) {
        SDL_QueueAudio(p->audio_dev, data, bytes);
        queued = TRUE;
    }
    g_mutex_unlock(&p->audio_lock);
    return queued;
}

/* Pull one decoded audio frame, convert/queue it, and return TRUE. */
static gboolean
receive_audio_frame(FtPlayer *p, AVFormatContext *ctx)
{
    if (p->quit || player_seek_is_pending(p))
        return FALSE;

    if (avcodec_receive_frame(p->audio_dec_ctx, p->frame) < 0)
        return FALSE;

    AVStream *st = ctx->streams[p->audio_stream_index];
    gdouble pts = (gdouble)p->frame->best_effort_timestamp *
                  av_q2d(st->time_base);

    if (pts + 0.05 < player_seek_skip_until(p)) {
        av_frame_unref(p->frame);
        return TRUE;
    }

    if (p->swr_ctx && p->audio_opened) {
        int in_rate = p->audio_dec_ctx->sample_rate > 0
                          ? p->audio_dec_ctx->sample_rate
                          : AUDIO_OUT_RATE;
        int out_samples = (int)av_rescale_rnd(
            swr_get_delay(p->swr_ctx, in_rate) + p->frame->nb_samples,
            AUDIO_OUT_RATE, in_rate, AV_ROUND_UP);

        gsize need = (gsize)out_samples * AUDIO_OUT_CH * 2;
        if ((gint)need > p->audio_buf_samples) {
            g_free(p->audio_buf);
            p->audio_buf = g_malloc(need);
            p->audio_buf_samples = (gint)need;
        }

        uint8_t *outbuf = p->audio_buf;
        int got = swr_convert(p->swr_ctx, &outbuf, out_samples,
                              (const uint8_t **)p->frame->data,
                              p->frame->nb_samples);
        if (got > 0) {
            gsize bytes = (gsize)got * AUDIO_OUT_CH * 2;

            gint volume = g_atomic_int_get(&p->volume_pct);
            if (volume < 100) {
                gint16 *samples = (gint16 *)p->audio_buf;
                gsize n_samples = bytes / 2;
                for (gsize i = 0; i < n_samples; i++)
                    samples[i] = (gint16)(
                        ((gint32)samples[i] * volume) / 100);
            }

            /* A short decoded-audio cushion absorbs bitrate spikes and decode
             * stalls without letting audio run seconds ahead of the picture;
             * the compressed read-ahead queue still covers network stalls. */
            gsize cushion = (gsize)(AUDIO_OUT_RATE * AUDIO_OUT_CH * 2 *
                                    AUDIO_MAX_CUSHION);
            gboolean queued = FALSE;
            if (g_atomic_int_get(&p->await_first_frame)) {
                /* The device is paused until the first picture shows, so the
                 * queue cannot drain.  Drop frames past the cushion rather
                 * than blocking video demuxing and deadlocking. */
                if (SDL_GetQueuedAudioSize(p->audio_dev) < cushion)
                    queued = player_queue_audio(p, p->audio_buf, bytes);
            } else {
                while (!p->quit && !player_seek_is_pending(p) &&
                       SDL_GetQueuedAudioSize(p->audio_dev) > cushion)
                    SDL_Delay(5);
                queued = player_queue_audio(p, p->audio_buf, bytes);
            }

            if (queued) {
                p->audio_clock = pts +
                    (gdouble)p->frame->nb_samples / (gdouble)in_rate;
                p->external_clock = p->audio_clock;
            }
        }
    }
    av_frame_unref(p->frame);
    return TRUE;
}

/* ctx is audio_fmt_ctx for adaptive streams or fmt_ctx for muxed files, and
 * timestamps must come from that same input. */
static void
decode_audio_packet(FtPlayer *p, AVFormatContext *ctx, AVPacket *pkt)
{
    int guard = 0;
    for (;;) {
        if (p->quit || player_seek_is_pending(p))
            return;
        int ret = avcodec_send_packet(p->audio_dec_ctx, pkt);
        if (ret == AVERROR(EAGAIN)) {
            if (!receive_audio_frame(p, ctx) || ++guard > 16)
                return;
            continue;
        }
        if (ret < 0)
            return;
        break;
    }

    while (receive_audio_frame(p, ctx))
        ;
}

/*
 * Take the next compressed packet from the read-ahead queues.  For split
 * inputs, audio is preferred whenever the SDL queue falls below half a
 * second; otherwise video is preferred, and whichever queue has data is used
 * when the other is empty so a stalled input cannot deadlock playback.
 */
static int
player_read_next(FtPlayer *p, FtQueuedPacket **out_qp)
{
    *out_qp = NULL;

    g_mutex_lock(&p->read_lock);
    for (;;) {
        if (p->quit || p->reader_abort) {
            g_mutex_unlock(&p->read_lock);
            return AVERROR_EXIT;
        }
        if (player_seek_is_pending(p)) {
            g_mutex_unlock(&p->read_lock);
            return AVERROR(EAGAIN);
        }

        /* While waiting for the first picture after a seek, keep audio
         * packets queued instead of decoding them.  Otherwise the audio
         * decoder races through seconds of soundtrack in milliseconds, the
         * audio clock jumps far ahead, and the video resync code seeks the
         * picture to the end of the lecture. */
        if (g_atomic_int_get(&p->await_first_frame)) {
            *out_qp = player_take_video_locked(p);
            if (*out_qp) {
                g_mutex_unlock(&p->read_lock);
                return 0;
            }
            if (p->reader_eof_video) {
                /* No picture can arrive; let the remaining audio play. */
                g_mutex_unlock(&p->read_lock);
                player_release_audio_after_first_frame(p);
                g_mutex_lock(&p->read_lock);
                continue;
            }
            g_cond_wait(&p->read_cond, &p->read_lock);
            continue;
        }

        if (!p->audio_fmt_ctx) {
            if (!g_queue_is_empty(p->video_packets)) {
                *out_qp = player_take_packet_locked(p, FALSE);
                g_mutex_unlock(&p->read_lock);
                return 0;
            }
            if (p->reader_eof_video) {
                g_mutex_unlock(&p->read_lock);
                return AVERROR_EOF;
            }
        } else {
            gboolean have_video = !g_queue_is_empty(p->video_packets);
            gboolean have_audio = !g_queue_is_empty(p->audio_packets);

            if (!have_video && !have_audio &&
                p->reader_eof_video && p->reader_eof_audio) {
                g_mutex_unlock(&p->read_lock);
                return AVERROR_EOF;
            }

            gboolean want_audio =
                audio_cushion_seconds(p) < AUDIO_TARGET_CUSHION;
            if (want_audio && have_audio)
                *out_qp = player_take_packet_locked(p, TRUE);
            else if (have_video)
                *out_qp = player_take_packet_locked(p, FALSE);
            else if (have_audio)
                *out_qp = player_take_packet_locked(p, TRUE);

            if (*out_qp) {
                g_mutex_unlock(&p->read_lock);
                return 0;
            }
        }

        g_cond_wait(&p->read_cond, &p->read_lock);
    }
}

static gdouble
video_packet_pts(FtPlayer *p, const AVPacket *pkt)
{
    if (!p || !pkt || p->video_stream_index < 0 || !p->fmt_ctx)
        return -1;
    int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
    if (ts == AV_NOPTS_VALUE)
        return -1;
    return (gdouble)ts *
           av_q2d(p->fmt_ctx->streams[p->video_stream_index]->time_base);
}

static int
decode_thread_fn(void *user_data)
{
    FtPlayer *p = user_data;

    while (!p->quit) {
        player_perf_report(p, FALSE);
        if (player_seek_is_pending(p)) {
            do_seek(p);
            continue;
        }

        if (p->state == FT_PLAYER_PAUSED) {
            SDL_Delay(20);
            continue;
        }
        if (p->state != FT_PLAYER_PLAYING) {
            SDL_Delay(10);
            continue;
        }

        /* Media is only torn down after this thread is joined. */
        if (!p->fmt_ctx || !p->packet) {
            SDL_Delay(10);
            continue;
        }

        FtQueuedPacket *qp = NULL;
        int ret = player_read_next(p, &qp);
        if (ret == AVERROR(EAGAIN)) {
            SDL_Delay(1);
            continue;
        }
        if (ret == AVERROR_EOF) {
            p->state = FT_PLAYER_ENDED;
            p->external_clock = p->duration > 0
                ? p->duration : p->video_clock;
            /* No further picture can release the audio, and seeking to the
             * very end can legitimately produce no frame past the target. */
            player_release_audio_after_first_frame(p);
            break;
        }
        if (ret == AVERROR_EXIT) {
            if (p->reader_abort) {
                p->state = FT_PLAYER_ERROR;
                break;
            }
            SDL_Delay(2);
            continue;
        }
        if (ret < 0) {
            gchar errbuf[AV_ERROR_MAX_STRING_SIZE] = { 0 };
            av_strerror(ret, errbuf, sizeof(errbuf));
            g_free(p->last_error);
            p->last_error = g_strdup_printf("Playback interrupted: %s",
                                            errbuf);
            p->state = FT_PLAYER_ERROR;
            break;
        }

        AVPacket *pkt = qp->pkt;
        AVFormatContext *pkt_ctx = p->audio_fmt_ctx
            ? (qp->is_audio ? p->audio_fmt_ctx : p->fmt_ctx)
            : p->fmt_ctx;

        if (!qp->is_audio &&
            pkt->stream_index == p->video_stream_index &&
            p->video_dec_ctx) {
            gdouble vpts = video_packet_pts(p, pkt);
            gdouble audible = audible_audio_clock(p);
            gint64 now = g_get_monotonic_time();

            /* A stalled video input leaves its read-ahead queue behind the
             * audible position.  Jump to the audio clock instead of decoding
             * a backlog that would keep the picture frozen for seconds.  This
             * is only meaningful once the post-seek picture is on screen;
             * before that the audio clock is not authoritative. */
            if (vpts >= 0 && audible >= 0 &&
                !g_atomic_int_get(&p->await_first_frame) &&
                vpts + VIDEO_RESYNC_LAG < audible &&
                now - p->last_resync_us > VIDEO_RESYNC_MIN_US) {
                p->last_resync_us = now;
                p->perf_resyncs++;
                g_message("PLAYER resync  video %.2fs behind audio, seeking "
                          "to %.2fs", audible - vpts, audible);
                queued_packet_free(qp);
                ft_player_seek(p, audible);
                continue;
            }

            if (p->perf_enabled)
                p->perf_video_pkts++;
            decode_video_packet(p, pkt);
        } else if (qp->is_audio && p->audio_dec_ctx) {
            if (p->perf_enabled)
                p->perf_audio_pkts++;
            decode_audio_packet(p, pkt_ctx, pkt);
        }

        queued_packet_free(qp);
    }

    if (p->packet)
        av_packet_unref(p->packet);
    if (p->audio_packet)
        av_packet_unref(p->audio_packet);
    player_perf_report(p, TRUE);
    return 0;
}

gpointer
ft_player_decode_thread(gpointer user_data)
{
    decode_thread_fn(user_data);
    return NULL;
}

static void
player_join_readers(FtPlayer *p)
{
    if (p->reader_video_thread) {
        g_thread_join(p->reader_video_thread);
        p->reader_video_thread = NULL;
    }
    if (p->reader_audio_thread) {
        g_thread_join(p->reader_audio_thread);
        p->reader_audio_thread = NULL;
    }
    g_clear_pointer(&p->reader_video, g_free);
    g_clear_pointer(&p->reader_audio, g_free);
}

/* Main thread only.  Rewinds the demux/decode state after FT_PLAYER_ERROR
 * without closing the HTTP inputs, so a retry or seek can start a fresh decode
 * thread at target.  Mirrors the thread/reader cleanup done by stop(). */
static void
player_recover_from_error(FtPlayer *p, gdouble target)
{
    if (!p)
        return;

    p->quit = TRUE;
    g_mutex_lock(&p->read_lock);
    g_cond_broadcast(&p->read_cond);
    g_mutex_unlock(&p->read_lock);

    if (p->thread) {
        SDL_WaitThread(p->thread, NULL);
        p->thread = NULL;
    }
    player_join_readers(p);
    p->quit = FALSE;

    g_mutex_lock(&p->read_lock);
    p->reader_paused = FALSE;
    p->reader_abort = FALSE;
    p->read_error = FALSE;
    p->seeking_now = FALSE;
    g_cond_broadcast(&p->read_cond);
    g_mutex_unlock(&p->read_lock);

    if (p->frame_idle_id > 0) {
        g_source_remove(p->frame_idle_id);
        p->frame_idle_id = 0;
    }
    g_mutex_lock(&p->frame_lock);
    p->frame_posted = FALSE;
    p->front_is_post_seek = FALSE;
    g_mutex_unlock(&p->frame_lock);

    player_flush_packets(p);
    if (p->video_dec_ctx) avcodec_flush_buffers(p->video_dec_ctx);
    if (p->audio_dec_ctx) avcodec_flush_buffers(p->audio_dec_ctx);
    if (p->swr_ctx) swr_convert(p->swr_ctx, NULL, 0, NULL, 0);

    if (p->audio_opened) {
        g_mutex_lock(&p->audio_lock);
        if (p->speed_stream)
            SDL_AudioStreamClear(p->speed_stream);
        SDL_ClearQueuedAudio(p->audio_dev);
        g_mutex_unlock(&p->audio_lock);
        SDL_PauseAudioDevice(p->audio_dev, 1);
    }
    g_atomic_int_set(&p->await_first_frame,
                     p->video_stream_index >= 0 ? 1 : 0);

    p->audio_clock = target;
    p->video_clock = target;
    p->external_clock = target;
    p->sync_start_us = g_get_monotonic_time();
    p->sync_start_pts = target;
    p->last_resync_us = g_get_monotonic_time();
    player_set_seek_skip_until(p, target);
    player_request_seek(p, target);
    g_clear_pointer(&p->last_error, g_free);
}

static gboolean
player_start_readers(FtPlayer *p)
{
    if (p->reader_video_thread)
        return TRUE;
    if (!p->fmt_ctx)
        return FALSE;

    p->reader_video = g_new0(FtReader, 1);
    p->reader_video->player = p;
    p->reader_video->ctx = p->fmt_ctx;
    p->reader_video->audio_input = FALSE;
    p->reader_video_thread = g_thread_new("openlecture-read-video",
                                           reader_thread_fn,
                                           p->reader_video);

    if (p->audio_fmt_ctx) {
        p->reader_audio = g_new0(FtReader, 1);
        p->reader_audio->player = p;
        p->reader_audio->ctx = p->audio_fmt_ctx;
        p->reader_audio->audio_input = TRUE;
        p->reader_audio_thread = g_thread_new("openlecture-read-audio",
                                              reader_thread_fn,
                                              p->reader_audio);
    }
    return TRUE;
}

gboolean
ft_player_start_decode(FtPlayer *p)
{
    if (!p || p->thread)
        return p && p->thread != NULL;

    /* Never spawn a demux thread before open_done() adopts the media. */
    if (!p->fmt_ctx || !p->packet)
        return FALSE;

    p->quit = FALSE;
    p->sync_start_us = g_get_monotonic_time();
    p->sync_start_pts = p->external_clock > 0 ? p->external_clock : 0;

    /* Readers start first so the decode thread never waits on an empty queue
     * during normal startup. */
    if (!player_start_readers(p))
        return FALSE;

    p->thread = SDL_CreateThread(decode_thread_fn, "openlecture-decode", p);
    if (!p->thread) {
        g_warning("SDL_CreateThread failed: %s", SDL_GetError());
        return FALSE;
    }
    return TRUE;
}
