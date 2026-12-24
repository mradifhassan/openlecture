#ifndef OPENLECTURE_PLAYER_H
#define OPENLECTURE_PLAYER_H

#include <glib.h>
#include <SDL2/SDL.h>

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>

#ifdef FT_ANDROID
/* The Android front end has no GTK; frames are handed to the SDL renderer
 * through ft_player_set_frame_callback(). */
typedef gpointer FtVideoSurface;
typedef void (*FtPlayerFrameFunc)(const guint8 *pixels, gint width,
                                  gint height, gint stride,
                                  gpointer user_data);
#else
#include <gtk/gtk.h>
typedef GtkWidget *FtVideoSurface;
#endif

typedef enum {
    FT_PLAYER_IDLE,
    FT_PLAYER_LOADING,
    FT_PLAYER_PLAYING,
    FT_PLAYER_PAUSED,
    FT_PLAYER_SEEKING,
    FT_PLAYER_ENDED,
    FT_PLAYER_ERROR,
} FtPlayerState;

/* Invoked on the main thread when an asynchronous load finishes. */
typedef void (*FtPlayerReadyFunc)(gboolean ok, const gchar *error_message,
                                  gpointer user_data);

typedef struct _FtReader FtReader;

typedef struct _FtPlayer {
    FtPlayerState state;
    gchar *last_error;            /* owned; last open or read failure */

    gchar *stream_url;
    gchar *audio_url;             /* separate audio-only URL, or NULL */

    SDL_AudioDeviceID audio_dev;
    gboolean audio_opened;

    AVFormatContext *fmt_ctx;     /* video, or muxed audio+video */
    AVFormatContext *audio_fmt_ctx; /* audio-only input when audio_url is set */
    int video_stream_index;
    int audio_stream_index;       /* index in audio_fmt_ctx, when open */
    AVCodecContext *video_dec_ctx;
    AVCodecContext *audio_dec_ctx;
    struct SwsContext *sws_ctx;
    struct SwrContext *swr_ctx;
    AVFrame *frame;
    AVFrame *rgb_frame;           /* software copy of a hardware frame */
    AVPacket *packet;             /* readiness sentinel; readers own their packets */
    AVPacket *audio_packet;       /* separate audio input sentinel */
    AVBufferRef *hw_device_ref;   /* VAAPI device, NULL when decoding on CPU */
    gboolean hw_decoding;

    gint video_width;
    gint video_height;
    gdouble duration;
    gint audio_out_rate;

    /* S16 interleaved conversion scratch. */
    guint8 *audio_buf;
    gint audio_buf_samples;

    /* 0..100, written by the UI thread and read by the decode thread. */
    gint volume_pct;

    /* Playback rate as a percentage (100 = normal).  Audio is resampled into
     * the fixed-rate device, so voices rise in pitch at faster rates. */
    gint speed_pct;
    GMutex audio_lock;            /* guards the speed stream and its buffer */
    SDL_AudioStream *speed_stream;
    guint8 *speed_buf;
    gint speed_buf_size;

    /* A/V sync clocks, in seconds. */
    gdouble audio_clock;
    gdouble video_clock;
    gdouble external_clock;
    gint64 sync_start_us;
    gdouble sync_start_pts;

    /* Frame handoff to the GTK main thread, double buffered. */
    GMutex frame_lock;
    guint8 *front_buf;
    guint8 *back_buf;
    gsize frame_size;
    gint frame_stride;
    gboolean frame_posted;
    gboolean front_is_post_seek;  /* front_buf holds a frame from this seek */
    guint frame_idle_id;          /* pending push_frame_idle source, 0 if none */
    /* Stays 1 until the first video frame after a load or seek is on screen;
     * audio is held back meanwhile so a stalled video cannot turn into
     * audio-only playback. */
    gint await_first_frame;

    SDL_Thread *thread;
    gboolean quit;

    /* Read-ahead.  Dedicated reader threads demux each input independently,
     * so a stalled video socket cannot starve audio and the decode loop can
     * catch up after a network blip instead of falling permanently behind. */
    GMutex read_lock;
    GCond read_cond;
    FtReader *reader_video;
    FtReader *reader_audio;
    GThread *reader_video_thread;
    GThread *reader_audio_thread;
    gint readers_busy;            /* atomic count inside av_read_frame() */
    gboolean reader_paused;       /* seek in progress; readers must idle */
    gboolean reader_abort;        /* fatal read error */
    gboolean reader_eof_video;
    gboolean reader_eof_audio;
    gboolean read_error;
    GQueue *video_packets;        /* of FtQueuedPacket */
    GQueue *audio_packets;
    gsize video_packet_bytes;
    gsize audio_packet_bytes;

    /* Written by the UI thread, read by the decode thread, the reader threads
     * and FFmpeg's I/O interrupt callback, so it must be accessed atomically. */
    gint seek_pending;
    /* TRUE while av_seek_frame() runs.  The AVIO interrupt callback uses it to
     * abort an in-flight av_read_frame() promptly on a new seek, without
     * interrupting the seek itself. */
    gboolean seeking_now;
    /* Last automatic re-seek used to recover from a video stall.  Rate-limits
     * recovery attempts on a network that cannot keep up with the bitrate. */
    gint64 last_resync_us;
    /* Seek destination and the PTS before which decoded pictures are stale.
     * Both are written by the UI thread and read by the decode thread; the
     * lock keeps a later request from being read half-updated. */
    GMutex seek_lock;
    gdouble seek_target;
    gboolean perf_enabled;        /* OPENLECTURE_PLAYER_STATS=1 */
    gint64 perf_last_us;
    guint64 perf_frames;
    guint64 perf_decoded;
    guint64 perf_video_pkts;
    guint64 perf_audio_pkts;
    guint64 perf_receive_calls;
    guint64 perf_receive_fail;
    guint64 perf_no_buffer;
    guint64 perf_no_scaler;
    guint64 perf_seek_skips;
    guint64 perf_transfer_fail;
    gint perf_last_transfer_err;
    gint perf_last_receive_err;
    gboolean perf_logged_frame;
    gdouble perf_first_pts;
    gdouble perf_last_pts;
    gint64 perf_first_wall;
    gint64 perf_last_wall;
    guint64 perf_late_frames;
    guint64 perf_late_drops;
    guint64 perf_coalesced;
    guint64 perf_resyncs;
    gint64 perf_decode_us;
    gint64 perf_send_us;
    gint64 perf_wait_us;
    gint64 perf_xfer_us;
    gint64 perf_scale_us;
    gint64 perf_convert_us;
    gint perf_texture_us;
    gint64 perf_max_decode_us;
    gint64 perf_max_convert_us;

    /* After a seek, decoded frames before this PTS are dropped so playback
     * resumes at the requested time rather than the preceding keyframe. */
    gdouble seek_skip_until;

#ifdef FT_ANDROID
    FtPlayerFrameFunc frame_cb;   /* main-thread RGBA frame sink */
    gpointer frame_cb_data;
#else
    GtkWidget *gtk_picture;       /* strong ref while the player owns it */
    GdkTexture *gtk_texture;      /* current frame texture */
#endif

    /* Results from an older async load are discarded when this changes.
     * Accessed atomically so an in-flight open can bail out promptly. */
    gint load_generation;
} FtPlayer;

FtPlayer *ft_player_new(void);
void ft_player_free(FtPlayer *player);

/* Blocking load of a direct stream URL. */
gboolean ft_player_load(FtPlayer *player, const gchar *stream_url,
                        FtVideoSurface video_area);

/* Non-blocking load; the callback fires on the main thread.  Safe to call
 * again while a previous load is in flight (the stale result is discarded). */
void ft_player_load_async(FtPlayer *player, const gchar *stream_url,
                          FtVideoSurface video_area, FtPlayerReadyFunc callback,
                          gpointer user_data);

/* Like ft_player_load_async(), but a non-NULL audio_url is opened as a
 * separate audio-only input, leaving the video input to supply only video
 * packets.  Used for adaptive DASH streams. */
void ft_player_load_async2(FtPlayer *player, const gchar *stream_url,
                           const gchar *audio_url, FtVideoSurface video_area,
                           FtPlayerReadyFunc callback, gpointer user_data);

void ft_player_play(FtPlayer *player);
void ft_player_pause(FtPlayer *player);
void ft_player_stop(FtPlayer *player);
void ft_player_seek(FtPlayer *player, gdouble seconds);

/* Volume in 0.0..1.0, applied to audio queued after the call.  Safe to call
 * from the GTK main thread while the decode thread is running. */
void ft_player_set_volume(FtPlayer *player, gdouble volume);
gdouble ft_player_get_volume(FtPlayer *player);

/* Playback rate, clamped to 0.5..2.0.  Safe to call while playing. */
void ft_player_set_speed(FtPlayer *player, gdouble speed);
gdouble ft_player_get_speed(FtPlayer *player);

gdouble ft_player_get_duration(FtPlayer *player);
gdouble ft_player_get_position(FtPlayer *player);
FtPlayerState ft_player_get_state(FtPlayer *player);
/* Borrowed error text for FT_PLAYER_ERROR, or NULL. */
const gchar *ft_player_get_error(FtPlayer *player);
/* TRUE while the picture for a load/seek has not been published yet. */
gboolean ft_player_is_buffering(FtPlayer *player);

#ifdef FT_ANDROID
/* Installs the sink that receives every published frame on the main thread.
 * The pixel buffer is only valid for the duration of the call. */
void ft_player_set_frame_callback(FtPlayer *player, FtPlayerFrameFunc callback,
                                  gpointer user_data);
#endif

gpointer ft_player_decode_thread(gpointer user_data);
gboolean ft_player_start_decode(FtPlayer *player);

#endif /* OPENLECTURE_PLAYER_H */
