/*
 * Watch page: video surface, transport, metadata, and a playlist/related
 * sidebar.  Widgets are retained and patched in place when the video changes.
 */

#include <gtk/gtk.h>
#include <math.h>
#include "ui/views/watch.h"
#include "app.h"
#include "router.h"
#include "api.h"
#include "player.h"
#include "ui/widgets/seekbar.h"
#include "ui/widgets/card_pool.h"
#include "ui/widgets/thumb_async.h"
#include "ui/widgets/avatar.h"

/* Seekbar update period, in milliseconds.  The timer only touches player
 * state and widget properties, so a finer step stays lightweight. */
#define SEEKBAR_UPDATE_MS 250

/* Persist progress at most this often while playback is running. */
#define HISTORY_SAVE_INTERVAL_US (10 * G_USEC_PER_SEC)
#define HISTORY_RESUME_MIN_SECONDS 5.0
#define HISTORY_FINISH_MARGIN_SECONDS 15.0

/* Same order as FtStreamQualitySet.qualities[] and the popover rows. */
static const gint quality_menu_heights[FT_STREAM_QUALITY_COUNT] = {
    1080, 720, 480, 360,
};

#define SPEED_OPTION_COUNT 6
static const gdouble speed_options[SPEED_OPTION_COUNT] = {
    0.75, 1.0, 1.25, 1.5, 1.75, 2.0,
};

/* Test hook: while disabled, real pointer motion and automatic reveals from
 * finishing loads do not disturb the deterministic auto-hide countdown. */
static gboolean watch_motion_enabled = TRUE;

typedef struct {
    FtApp *app;
    GtkWidget *root;          /* page root (for focus checks in shortcuts) */
    GtkWidget *picture;       /* GtkPicture showing video frames */
    GtkWidget *status_label;  /* loading / error status */
    GtkWidget *seekbar;
    GtkWidget *play_btn;      /* play / pause transport button */
    GtkWidget *time_label;    /* "current / duration" */
    GtkWidget *title_label;
    GtkWidget *channel_label;
    GtkWidget *avatar_label;
    GtkWidget *desc_label;
    GtkWidget *desc_box;      /* description box (for expand/collapse) */
    GtkWidget *desc_more;     /* "...more" / "Show less" label */
    GtkWidget *top_row;
    GtkWidget *channel_row;
    GtkWidget *aspect;        /* 16:9 player surface */
    GtkWidget *main_area;
    GtkWidget *main_scrolled;
    GtkWidget *transport;
    GtkWidget *fullscreen_btn;
    GtkWidget *center_play_btn;  /* large blue play button over the video */
    GtkWidget *volume_btn;
    GtkWidget *volume_icon;      /* GtkImage inside volume_btn */
    GtkWidget *volume_scale;
    GtkWidget *speed_btn;
    GtkWidget *speed_label;      /* "1×", "1.25×" inside speed_btn */
    GtkWidget *speed_popover;
    GtkWidget *speed_checks[6];
    GtkWidget *cc_btn;
    GtkWidget *quality_btn;
    GtkWidget *quality_sub_label; /* "1080p · 1920×1080" inside the popover */
    GtkWidget *quality_popover;
    GtkWidget *quality_buttons[FT_STREAM_QUALITY_COUNT];
    GtkWidget *quality_checks[FT_STREAM_QUALITY_COUNT];
    GtkWidget *quality_note;
    GtkWidget *retry_btn;        /* shown after unrecoverable playback errors */

    /* A quality switch reloads the selected URLs and seeks back. */
    FtStreamQualitySet *streams;
    gint selected_height;      /* 0 = legacy single stream */
    gint loaded_height;        /* format currently adopted by the player */
    gdouble resume_pos;        /* pending seek after a quality reload */
    gboolean resume_pause;     /* reload was requested while paused */
    gboolean switching;        /* a quality reload is in flight */
    gchar *prefetched_id;      /* last playlist video pre-resolved */

    gdouble last_volume;         /* restore level when un-muting */
    GtkWidget *player_overlay;   /* video + floating controls */
    GtkWidget *controls_revealer;
    GtkWidget *controls_bar;
    GtkWidget *seek_hover_pill;  /* timestamp preview above the control bar */
    GdkCursor *hidden_cursor;
    guint controls_hide_timer;
    gboolean controls_hovered;
    gboolean cinema;          /* fullscreen playback mode */

    /* Only the contents are reconciled; visibility swaps between the two. */
    GtkWidget *sidebar;
    GtkWidget *queue_panel;
    GtkWidget *queue_title;
    GtkWidget *queue_sub;
    GtkWidget *queue_list;
    GtkWidget *queue_scrolled;  /* scrolls the active row to the top */
    GtkWidget *autoplay_toggle;
    GtkWidget *repeat_toggle;
    GtkWidget *shuffle_toggle;
    gboolean sidebar_syncing;
    GHashTable *shuffle_played; /* ids visited in the current shuffle cycle */
    gchar *shuffle_playlist_id; /* playlist the shuffle state belongs to */
    gchar *next_item_id;        /* cached shuffle choice shared with prefetch */
    guint queue_scroll_tick;    /* pending one-shot tick callback id */
    guint queue_scroll_attempts;
    GtkWidget *related_panel;
    GtkWidget *related_grid;
    GtkWidget *related_scrolled;
    GtkWidget *related_empty;

    guint position_timer;     /* GLib timeout id */
    guint volume_save_timer;  /* debounces volume persistence */
    gint64 history_saved_us;  /* monotonic time of the last history write */
    gdouble history_saved_pos;
    gdouble last_pos;          /* last-known position/duration snapshot */
    gdouble last_dur;
    gboolean progress_valid;   /* snapshot usable even after player stop */
    guint cinema_timer;       /* fits the video into the fullscreen window */
    gulong fullscreen_notify_id;
    gboolean description_expanded;
    gboolean advance_pending; /* autoplay guard after ENDED */

    gint refs;                /* reference count */
    gboolean dead;            /* widget tree destroyed */
    gchar *video_id;          /* currently loaded video id (owned) */
    guint load_gen;           /* guards stale async stream results */
    guint last_rev;           /* app->watch_rev last applied */
    guint last_data_rev;      /* app->data_revision last applied */
    gboolean refresh_attempted;   /* cache was invalidated for this load */
    guint expired_refreshes;      /* automatic refreshes for 401/403 URL misses */
    gboolean runtime_error_shown; /* one status update per decode failure */
    gboolean awaiting_playback_start; /* keep "Buffering…" until frame 1 */

    FtCardPool *queue_pool;
    FtCardPool *related_pool;
} WatchViewData;

/* Per-request context: keeps the view alive and identifies the generation. */
typedef struct {
    WatchViewData *d;
    guint gen;
} WatchReq;

static gboolean update_seekbar(gpointer user_data);
static void on_stream_extracted(json_object *result, const gchar *error,
                                gpointer user_data);
static void on_player_ready(gboolean ok, const gchar *error_message,
                            gpointer user_data);
static void watch_sync_sidebar(WatchViewData *d);
static void watch_apply(WatchViewData *d);
static void watch_set_cinema(WatchViewData *d, gboolean full);
static void watch_controls_show(WatchViewData *d, gboolean arm_timer);
static void update_quality_label(WatchViewData *d);
static void update_quality_menu(WatchViewData *d);
static void watch_quality_load(WatchViewData *d, const FtStreamQuality *q,
                               gboolean switching);
static void watch_refresh_streams(WatchViewData *d);
static void watch_retry_current(WatchViewData *d);

static gchar *
format_time(gdouble seconds)
{
    if (!(seconds > 0)) seconds = 0;
    return ft_format_duration((gint64)seconds);
}

static WatchViewData *
watch_data_ref(WatchViewData *d)
{
    d->refs++;
    return d;
}

static void
watch_data_unref(WatchViewData *d)
{
    if (d->refs > 0)
        d->refs--;
    if (d->refs > 0)
        return;

    if (d->position_timer > 0) {
        g_source_remove(d->position_timer);
        d->position_timer = 0;
    }
    if (d->volume_save_timer > 0) {
        g_source_remove(d->volume_save_timer);
        d->volume_save_timer = 0;
    }
    ft_card_pool_free(d->queue_pool);
    ft_card_pool_free(d->related_pool);
    g_clear_pointer(&d->streams, ft_stream_quality_set_free);
    g_clear_pointer(&d->video_id, g_free);
    g_clear_pointer(&d->prefetched_id, g_free);
    g_clear_pointer(&d->shuffle_playlist_id, g_free);
    g_clear_pointer(&d->next_item_id, g_free);
    if (d->shuffle_played)
        g_hash_table_destroy(d->shuffle_played);
    g_free(d);
}

static WatchReq *
watch_req_new(WatchViewData *d)
{
    WatchReq *req = g_new0(WatchReq, 1);
    req->d = watch_data_ref(d);
    req->gen = d->load_gen;
    return req;
}

static void
watch_req_free(WatchReq *req)
{
    if (!req) return;
    watch_data_unref(req->d);
    g_free(req);
}

static void
watch_set_status(WatchViewData *d, const gchar *text, gboolean visible)
{
    gtk_label_set_text(GTK_LABEL(d->status_label), text ? text : "");
    gtk_widget_set_visible(d->status_label, visible);
}

static gboolean
history_position_is_resumable(const FtHistoryItem *item)
{
    if (!item || item->position < HISTORY_RESUME_MIN_SECONDS)
        return FALSE;
    if (item->duration > 0 &&
        item->position >= item->duration - HISTORY_FINISH_MARGIN_SECONDS)
        return FALSE;
    return TRUE;
}

/* Creates or refreshes the history row before playback starts, preserving an
 * existing position.  Completed videos restart from the beginning. */
static void
watch_history_touch(WatchViewData *d, FtVideo *v)
{
    if (!d || !v || !v->id)
        return;

    gchar *path = ft_storage_default_path();
    FtStorage storage;
    if (!ft_storage_open(path, &storage)) {
        g_free(path);
        return;
    }
    FtHistoryItem *item = ft_storage_load_history_item(&storage, v->id);
    if (!item) {
        item = ft_history_item_new();
        item->video_id = g_strdup(v->id);
    }

    if (v->title && *v->title) {
        g_free(item->title);
        item->title = g_strdup(v->title);
    }
    if (v->thumbnail && *v->thumbnail) {
        g_free(item->thumbnail);
        item->thumbnail = g_strdup(v->thumbnail);
    }
    if (v->channel_id && *v->channel_id) {
        g_free(item->channel_id);
        item->channel_id = g_strdup(v->channel_id);
    }
    if (v->channel_name && *v->channel_name) {
        g_free(item->channel_name);
        item->channel_name = g_strdup(v->channel_name);
    }

    if (history_position_is_resumable(item)) {
        d->resume_pos = item->position;
    } else {
        item->position = 0;
        d->resume_pos = -1;
    }
    item->updated_at = g_get_real_time() / G_USEC_PER_SEC;
    ft_storage_save_history(&storage, item);

    d->history_saved_us = g_get_monotonic_time();
    d->history_saved_pos = item->position;
    d->last_pos = item->position;
    d->last_dur = item->duration;
    d->progress_valid = TRUE;
    d->app->history_revision++;

    ft_history_item_free(item);
    ft_storage_close(&storage);
    g_free(path);
}

/* Writes the live player position for the current video.  Skipped while the
 * player is idle or still opening, when there is nothing meaningful to store. */
static void
watch_history_save(WatchViewData *d)
{
    if (!d || !d->app || !d->app->player || !d->video_id)
        return;

    FtPlayer *player = d->app->player;
    FtPlayerState state = ft_player_get_state(player);
    gdouble pos, dur;

    if (state != FT_PLAYER_IDLE && state != FT_PLAYER_LOADING) {
        pos = ft_player_get_position(player);
        dur = ft_player_get_duration(player);
        if (dur <= 0 && d->progress_valid)
            dur = d->last_dur;
        d->last_pos = pos;
        d->last_dur = dur;
        d->progress_valid = TRUE;
    } else if (d->progress_valid) {
        /* The player may already have been stopped by a Back handler; use the
         * last position observed while it was alive. */
        pos = d->last_pos;
        dur = d->last_dur;
    } else {
        return;
    }
    if (pos < 0)
        pos = 0;
    if (dur > 0 && pos > dur)
        pos = dur;

    gchar *path = ft_storage_default_path();
    FtStorage storage;
    if (!ft_storage_open(path, &storage)) {
        g_free(path);
        return;
    }

    FtHistoryItem *item = ft_storage_load_history_item(&storage, d->video_id);
    if (!item) {
        item = ft_history_item_new();
        item->video_id = g_strdup(d->video_id);

        FtVideo *video = ft_app_lookup_video_copy(d->app, d->video_id);
        if (!video && d->app->watch_video &&
            g_strcmp0(d->app->watch_video->id, d->video_id) == 0)
            video = ft_video_copy(d->app->watch_video);
        if (video) {
            item->title = g_strdup(video->title);
            item->thumbnail = g_strdup(video->thumbnail);
            item->channel_id = g_strdup(video->channel_id);
            item->channel_name = g_strdup(video->channel_name);
            ft_video_free(video);
        }
    }

    item->position = pos;
    if (dur > 0)
        item->duration = dur;
    item->updated_at = g_get_real_time() / G_USEC_PER_SEC;

    ft_storage_save_history(&storage, item);
    ft_storage_close(&storage);
    ft_history_item_free(item);
    g_free(path);

    d->history_saved_us = g_get_monotonic_time();
    d->history_saved_pos = pos;
    d->app->history_revision++;
}

void
ft_view_watch_save_progress(FtApp *app)
{
    if (!app || !app->view_pages[FT_VIEW_WATCH])
        return;
    WatchViewData *d = g_object_get_data(
        G_OBJECT(app->view_pages[FT_VIEW_WATCH]), "watch-data");
    if (d && !d->dead)
        watch_history_save(d);
}

/* Signed CDN URLs occasionally expire slightly before the cache TTL, and a
 * stale URL fails at open time with an HTTP status.  Those need a fresh
 * resolver run rather than another attempt at the same ladder. */
static gboolean
watch_error_looks_expired(const gchar *message)
{
    if (!message)
        return FALSE;
    return strstr(message, "403") || strstr(message, "Forbidden") ||
           strstr(message, "401") || strstr(message, "Unauthorized") ||
           strstr(message, "404") || strstr(message, "410") ||
           strstr(message, "expired");
}

static void
watch_hide_retry(WatchViewData *d)
{
    if (!d)
        return;
    d->runtime_error_shown = FALSE;
    if (d->retry_btn)
        gtk_widget_set_visible(d->retry_btn, FALSE);
}

static void
watch_show_retry(WatchViewData *d)
{
    if (d && d->retry_btn)
        gtk_widget_set_visible(d->retry_btn, TRUE);
}

static const FtStreamQuality *
watch_next_lower_quality(WatchViewData *d, gint height)
{
    if (!d || !d->streams)
        return NULL;

    /* quality_menu_heights is ordered 1080, 720, 480, 360. */
    for (guint i = 0; i < FT_STREAM_QUALITY_COUNT; i++) {
        gint candidate = quality_menu_heights[i];
        if (candidate >= height)
            continue;
        const FtStreamQuality *q =
            ft_stream_quality_set_find(d->streams, candidate);
        if (q)
            return q;
    }
    return NULL;
}

/* Drops the cached ladder and asks yt-dlp for fresh signed URLs.  The current
 * selected height is kept when it is available in the new response. */
static void
watch_refresh_streams(WatchViewData *d)
{
    if (!d || d->dead || !d->app)
        return;

    FtVideo *v = d->app->watch_video;
    if (!v || !v->id) {
        watch_set_status(d, "No video selected", TRUE);
        watch_show_retry(d);
        return;
    }

    d->refresh_attempted = TRUE;
    d->load_gen++;
    if (d->app->player)
        ft_player_stop(d->app->player);

    g_clear_pointer(&d->streams, ft_stream_quality_set_free);
    d->loaded_height = 0;
    d->switching = FALSE;
    d->advance_pending = FALSE;
    watch_hide_retry(d);
    watch_set_status(d, "Refreshing stream…", TRUE);

    ft_api_stream_cache_remove(v->id);
    ft_api_extract_stream_url(d->app, v->id, on_stream_extracted,
                              watch_req_new(d));
    update_quality_menu(d);
    update_quality_label(d);
}

/* Explicit user retry starts from the top with a fresh resolver response. */
static void
watch_retry_current(WatchViewData *d)
{
    if (!d || d->dead || !d->app || !d->app->watch_video)
        return;

    d->refresh_attempted = FALSE;
    d->expired_refreshes = 0;
    d->runtime_error_shown = FALSE;
    d->selected_height = 0;
    watch_refresh_streams(d);
}

static void
on_retry_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    watch_retry_current(user_data);
}

static void
watch_start_load(WatchViewData *d, FtVideo *v)
{
    d->load_gen++;
    d->advance_pending = FALSE;
    d->refresh_attempted = FALSE;
    d->expired_refreshes = 0;
    d->runtime_error_shown = FALSE;
    d->awaiting_playback_start = FALSE;
    d->progress_valid = FALSE;
    d->last_pos = 0;
    d->last_dur = 0;
    watch_hide_retry(d);

    if (d->position_timer > 0) {
        g_source_remove(d->position_timer);
        d->position_timer = 0;
    }
    if (d->app->player)
        ft_player_stop(d->app->player);

    /* Never leak the previous video's URLs. */
    g_clear_pointer(&d->streams, ft_stream_quality_set_free);
    d->selected_height = 0;
    d->loaded_height = 0;
    d->resume_pos = -1;
    d->resume_pause = FALSE;
    d->switching = FALSE;
    g_clear_pointer(&d->prefetched_id, g_free);
    update_quality_menu(d);
    update_quality_label(d);

    if (!v || !v->id) {
        watch_set_status(d, "No video selected", TRUE);
        return;
    }

    watch_history_touch(d, v);
    watch_set_status(d, "Resolving stream…", TRUE);

    ft_api_extract_stream_url(d->app, v->id, on_stream_extracted,
                              watch_req_new(d));
}

static void
on_prefetch_result(json_object *result, const gchar *error, gpointer user_data)
{
    (void)result;
    (void)error;
    (void)user_data;
}

/* Returns the playlist entry that should follow current_id, honoring the
 * shuffle and repeat flags.  The same helper feeds both prefetching and the
 * end-of-stream autoplay handler so they always agree on the next item. */
static void
watch_shuffle_sync_playlist(WatchViewData *d)
{
    FtPlaylist *pl = d->app->selected_playlist;
    const gchar *pl_id = (pl && pl->id) ? pl->id : "";
    if (g_strcmp0(d->shuffle_playlist_id, pl_id) != 0) {
        g_free(d->shuffle_playlist_id);
        d->shuffle_playlist_id = g_strdup(pl_id);
        if (d->shuffle_played)
            g_hash_table_remove_all(d->shuffle_played);
        g_clear_pointer(&d->next_item_id, g_free);
    }
}

static FtVideo *
watch_find_playlist_video(FtPlaylist *pl, const gchar *id)
{
    if (!pl || !id)
        return NULL;
    for (GList *l = pl->videos; l; l = l->next) {
        FtVideo *v = l->data;
        if (v && g_strcmp0(v->id, id) == 0)
            return v;
    }
    return NULL;
}

static FtVideo *
watch_next_playlist_video(WatchViewData *d, const gchar *current_id)
{
    if (!d || !d->app || !d->app->selected_playlist ||
        !d->app->selected_playlist->videos)
        return NULL;

    FtApp *app = d->app;
    FtPlaylist *pl = app->selected_playlist;
    watch_shuffle_sync_playlist(d);

    if (app->playlist_shuffle) {
        if (d->next_item_id) {
            FtVideo *cached = watch_find_playlist_video(pl, d->next_item_id);
            if (cached && g_strcmp0(cached->id, current_id) != 0)
                return cached;
            g_clear_pointer(&d->next_item_id, g_free);
        }

        GList *candidates = NULL;
        for (GList *l = pl->videos; l; l = l->next) {
            FtVideo *v = l->data;
            if (!v || !v->id || g_strcmp0(v->id, current_id) == 0)
                continue;
            if (!d->shuffle_played ||
                !g_hash_table_contains(d->shuffle_played, v->id))
                candidates = g_list_append(candidates, v);
        }
        if (!candidates) {
            /* Every other item has been played in this cycle: reshuffle. */
            if (d->shuffle_played)
                g_hash_table_remove_all(d->shuffle_played);
            for (GList *l = pl->videos; l; l = l->next) {
                FtVideo *v = l->data;
                if (v && v->id && g_strcmp0(v->id, current_id) != 0)
                    candidates = g_list_append(candidates, v);
            }
        }
        if (!candidates)
            return NULL;
        guint idx = (guint)g_random_int_range(
            0, (gint)g_list_length(candidates));
        FtVideo *picked = g_list_nth_data(candidates, idx);
        g_list_free(candidates);
        if (picked && picked->id) {
            g_free(d->next_item_id);
            d->next_item_id = g_strdup(picked->id);
        }
        return picked;
    }

    g_clear_pointer(&d->next_item_id, g_free);
    FtVideo *next = NULL;
    gboolean found_current = FALSE;
    for (GList *l = pl->videos; l; l = l->next) {
        FtVideo *v = l->data;
        if (found_current) {
            next = v;
            break;
        }
        if (v && g_strcmp0(v->id, current_id) == 0)
            found_current = TRUE;
    }
    if (!next && app->playlist_repeat)
        next = pl->videos->data;
    return next;
}

static void
watch_commit_playlist_advance(WatchViewData *d, const gchar *current_id,
                              const gchar *next_id)
{
    if (!d || !d->app)
        return;
    if (d->app->playlist_shuffle) {
        if (!d->shuffle_played) {
            d->shuffle_played = g_hash_table_new_full(
                g_str_hash, g_str_equal, g_free, NULL);
        }
        if (current_id)
            g_hash_table_add(d->shuffle_played, g_strdup(current_id));
        if (next_id)
            g_hash_table_add(d->shuffle_played, g_strdup(next_id));
        g_clear_pointer(&d->next_item_id, g_free);
    }
}

/* Resolves the next playlist item during playback so Next opens instantly.
 * Standalone videos have no deterministic next item. */
static void
watch_prefetch_next(WatchViewData *d)
{
    if (!d || d->dead || !d->app || !d->app->watch_video ||
        !d->app->selected_playlist || !d->app->selected_playlist->videos)
        return;
    if (g_getenv("OPENLECTURE_DISABLE_PREFETCH"))
        return;

    const gchar *current_id = d->app->watch_video->id;
    FtVideo *next = watch_next_playlist_video(d, current_id);

    if (!next || !next->id || g_strcmp0(next->id, current_id) == 0)
        return;
    if (g_strcmp0(d->prefetched_id, next->id) == 0)
        return;

    g_free(d->prefetched_id);
    d->prefetched_id = g_strdup(next->id);
    ft_api_extract_stream_url(d->app, next->id, on_prefetch_result, NULL);
}

static void
on_player_ready(gboolean ok, const gchar *error_message, gpointer user_data)
{
    WatchReq *req = user_data;
    WatchViewData *d = req->d;

    if (d->dead || req->gen != d->load_gen) {
        watch_req_free(req);
        return;
    }

    if (!ok) {
        const gchar *message = error_message
            ? error_message : "Playback failed";

        /* An expired or IP-mismatched signed URL returns 401/403/410.
         * Re-resolving is the only fix; trying another rung of the same stale
         * ladder would fail the same way.  Allow a couple of fresh resolutions
         * because the network's public IP rotates between connections. */
        if (watch_error_looks_expired(message)) {
            if (d->expired_refreshes < 3) {
                d->expired_refreshes++;
                watch_refresh_streams(d);
                watch_req_free(req);
                return;
            }
            d->switching = FALSE;
            d->resume_pos = -1;
            d->resume_pause = FALSE;
            watch_set_status(d, message, TRUE);
            watch_show_retry(d);
            update_quality_label(d);
            update_quality_menu(d);
            watch_req_free(req);
            return;
        }

        /* A failed quality switch restores the last working format. */
        if (d->switching && d->loaded_height > 0 &&
            d->selected_height != d->loaded_height && d->streams) {
            const FtStreamQuality *previous =
                ft_stream_quality_set_find(d->streams, d->loaded_height);
            if (previous) {
                d->selected_height = previous->height;
                update_quality_menu(d);
                watch_quality_load(d, previous, TRUE);
                watch_req_free(req);
                return;
            }
        }

        /* A high rung can fail on a temporarily throttled or stalled CDN
         * connection.  Step down one rung and keep the video playing. */
        if (!d->switching) {
            const FtStreamQuality *lower =
                watch_next_lower_quality(d, d->selected_height);
            if (lower) {
                d->selected_height = lower->height;
                update_quality_menu(d);
                watch_quality_load(d, lower, FALSE);
                watch_req_free(req);
                return;
            }
        }

        /* Last automatic attempt: refresh the resolver response once. */
        if (!d->refresh_attempted) {
            watch_refresh_streams(d);
            watch_req_free(req);
            return;
        }

        d->switching = FALSE;
        d->resume_pos = -1;
        d->resume_pause = FALSE;
        watch_set_status(d, message, TRUE);
        watch_show_retry(d);
        update_quality_label(d);
        update_quality_menu(d);
        watch_req_free(req);
        return;
    }

    d->loaded_height = d->selected_height;
    d->switching = FALSE;
    d->refresh_attempted = FALSE;
    d->expired_refreshes = 0;
    d->runtime_error_shown = FALSE;
    d->awaiting_playback_start = TRUE;
    watch_hide_retry(d);
    watch_set_status(d, "Buffering…", TRUE);
    ft_player_play(d->app->player);

    if (d->resume_pos >= 0) {
        gdouble target = d->resume_pos;
        gdouble duration = ft_player_get_duration(d->app->player);
        if (duration > 0 && target > duration)
            target = duration;
        ft_player_seek(d->app->player, target);
        d->last_pos = target;
        d->last_dur = duration;
        d->progress_valid = TRUE;
        d->resume_pos = -1;
    } else {
        d->last_pos = 0;
        d->last_dur = ft_player_get_duration(d->app->player);
        d->progress_valid = TRUE;
    }
    if (d->resume_pause) {
        ft_player_pause(d->app->player);
        d->resume_pause = FALSE;
    }

    update_quality_label(d);
    update_quality_menu(d);
    if (watch_motion_enabled)
        watch_controls_show(d, TRUE);

    if (d->position_timer == 0)
        d->position_timer = g_timeout_add(SEEKBAR_UPDATE_MS, update_seekbar, d);

    watch_prefetch_next(d);
    watch_req_free(req);
}

static void
on_stream_extracted(json_object *result, const gchar *error, gpointer user_data)
{
    WatchReq *req = user_data;
    WatchViewData *d = req->d;

    if (d->dead || req->gen != d->load_gen) {
        watch_req_free(req);
        return;
    }

    if (error || !result) {
        watch_set_status(d, error ? error : "Could not resolve video stream",
                         TRUE);
        watch_show_retry(d);
        watch_req_free(req);
        return;
    }

    FtStreamQualitySet *set = ft_api_parse_stream_qualities(result);
    g_clear_pointer(&d->streams, ft_stream_quality_set_free);
    d->streams = set;

    /* After a retry or refresh, prefer the rung the user was already on. */
    const FtStreamQuality *q =
        ft_stream_quality_set_find(set, d->selected_height);
    if (!q)
        q = ft_stream_quality_set_default(set);
    if (q) {
        d->selected_height = q->height;
        d->loaded_height = 0;
        update_quality_menu(d);
        update_quality_label(d);
        watch_set_status(d, "Buffering…", TRUE);
        watch_quality_load(d, q, FALSE);
        watch_req_free(req);
        return;
    }

    /* Legacy fallback: a single URL but no parseable format list. */
    const gchar *stream_url = ft_api_find_stream_url(result);
    if (!stream_url || !*stream_url) {
        watch_set_status(d, "No playable stream found", TRUE);
        watch_show_retry(d);
        update_quality_menu(d);
        watch_req_free(req);
        return;
    }

    d->selected_height = 0;
    d->loaded_height = 0;
    update_quality_menu(d);
    update_quality_label(d);
    watch_set_status(d, "Buffering…", TRUE);

    /* The URL is only valid during this callback; ft_player_load_async()
     * copies it, and on_player_ready's reference moves to the player. */
    ft_player_load_async(d->app->player, stream_url, d->picture,
                         on_player_ready, watch_req_new(d));

    watch_req_free(req);
}

static void
watch_update_play_icon(WatchViewData *d)
{
    if (!d->app->player)
        return;

    FtPlayerState state = ft_player_get_state(d->app->player);
    gboolean playing = state == FT_PLAYER_PLAYING;

    if (d->play_btn)
        gtk_button_set_icon_name(GTK_BUTTON(d->play_btn),
                                 playing ? "media-playback-pause-symbolic"
                                         : "media-playback-start-symbolic");

    if (d->center_play_btn) {
        gtk_button_set_icon_name(
            GTK_BUTTON(d->center_play_btn),
            (state == FT_PLAYER_ENDED || state == FT_PLAYER_ERROR)
                ? "view-refresh-symbolic"
                : "media-playback-start-symbolic");
        gtk_widget_set_visible(d->center_play_btn,
                               state == FT_PLAYER_PAUSED ||
                               state == FT_PLAYER_ENDED ||
                               state == FT_PLAYER_ERROR);
    }
}

static void
watch_set_time_label(WatchViewData *d, gdouble pos, gdouble dur)
{
    if (!d->time_label)
        return;
    gchar *cur = format_time(pos);
    gchar *tot = format_time(dur);
    gchar *txt = g_strdup_printf("%s / %s", cur, tot);
    gtk_label_set_text(GTK_LABEL(d->time_label), txt);
    g_free(txt);
    g_free(cur);
    g_free(tot);
}

static gboolean
update_seekbar(gpointer user_data)
{
    WatchViewData *d = user_data;
    if (d->dead)
        return G_SOURCE_REMOVE;

    FtPlayer *player = d->app->player;
    if (!player)
        return G_SOURCE_REMOVE;

    /* While the pointer is down the widget owns the playhead; writing the
     * player's old position here makes a drag snap back. */
    gboolean scrubbing = d->seekbar &&
        ft_seekbar_get_dragging(FT_SEEKBAR(d->seekbar));
    gdouble dur = ft_player_get_duration(player);
    gdouble pos = scrubbing
        ? ft_seekbar_get_position(FT_SEEKBAR(d->seekbar))
        : ft_player_get_position(player);

    if (scrubbing) {
        ft_seekbar_set_duration(FT_SEEKBAR(d->seekbar), dur);
        ft_seekbar_set_buffered(FT_SEEKBAR(d->seekbar), dur);
    } else {
        ft_seekbar_set_position(FT_SEEKBAR(d->seekbar), pos);
        ft_seekbar_set_duration(FT_SEEKBAR(d->seekbar), dur);
        ft_seekbar_set_buffered(FT_SEEKBAR(d->seekbar), dur);
    }

    watch_set_time_label(d, pos, dur);
    watch_update_play_icon(d);

    FtPlayerState state = ft_player_get_state(player);
    if (!scrubbing && state != FT_PLAYER_IDLE && state != FT_PLAYER_LOADING) {
        d->last_pos = pos;
        d->last_dur = dur;
        d->progress_valid = TRUE;
    }
    if (state == FT_PLAYER_ERROR && !d->runtime_error_shown) {
        d->runtime_error_shown = TRUE;
        d->awaiting_playback_start = FALSE;
        const gchar *error = ft_player_get_error(player);
        /* If a signed URL expires or its IP binding stops matching mid-stream,
         * resolve a fresh ladder and resume at the last known position. */
        if (watch_error_looks_expired(error) && d->expired_refreshes < 3) {
            d->expired_refreshes++;
            d->resume_pos = pos > 0.25 ? pos : -1;
            d->resume_pause = FALSE;
            watch_refresh_streams(d);
            return G_SOURCE_CONTINUE;
        }
        watch_set_status(d, error ? error : "Playback failed", TRUE);
        watch_show_retry(d);
    }
    if (state == FT_PLAYER_PLAYING && d->awaiting_playback_start) {
        if (ft_player_is_buffering(player)) {
            if (!gtk_widget_get_visible(d->status_label))
                watch_set_status(d, "Buffering…", TRUE);
        } else {
            d->awaiting_playback_start = FALSE;
            watch_set_status(d, NULL, FALSE);
        }
    }
    if (!scrubbing &&
        (state == FT_PLAYER_PLAYING || state == FT_PLAYER_PAUSED) &&
        g_get_monotonic_time() - d->history_saved_us >=
            HISTORY_SAVE_INTERVAL_US &&
        fabs(pos - d->history_saved_pos) >= 2.0) {
        watch_history_save(d);
    }

    /* Autoplay the next playlist item once, at end of stream. */
    if (state != FT_PLAYER_ENDED &&
        (state == FT_PLAYER_PLAYING || state == FT_PLAYER_PAUSED))
        d->advance_pending = FALSE;
    if (!d->advance_pending && state == FT_PLAYER_ENDED) {
        d->advance_pending = TRUE;

        if (d->app->playlist_autoplay && d->app->selected_playlist &&
            d->app->watch_video) {
            FtVideo *current = d->app->watch_video;
            FtVideo *next = watch_next_playlist_video(d, current->id);
            if (next && next->id) {
                watch_commit_playlist_advance(d, current->id, next->id);
                if (g_strcmp0(next->id, current->id) == 0) {
                    /* Single-item playlist with repeat: replay in place. */
                    ft_player_seek(player, 0);
                    ft_player_play(player);
                    d->advance_pending = FALSE;
                    return G_SOURCE_CONTINUE;
                }
                ft_app_set_watch_video(d->app, ft_video_copy(next));
                watch_apply(d);
                ft_router_sync_hash(d->app);
                return G_SOURCE_REMOVE;
            }
        }
    }

    return G_SOURCE_CONTINUE;
}

/*
 * Seekbar and transport live in a GtkRevealer over the video.  In fullscreen
 * they fade after a few idle seconds, along with the cursor; any motion brings
 * them back.  They stay visible while paused or while the bar is hovered.
 */

#define CONTROLS_HIDE_MS_DEFAULT 1800

/* Disabled only by the smoke harness; see watch.h. */
void
ft_view_watch_debug_set_motion_enabled(gboolean enabled)
{
    watch_motion_enabled = enabled;
}

static guint
watch_controls_hide_ms(void)
{
    const gchar *env = g_getenv("OPENLECTURE_CONTROLS_HIDE_MS");
    if (env && *env) {
        gint ms = atoi(env);
        if (ms >= 50 && ms <= 60000)
            return (guint)ms;
    }
    return CONTROLS_HIDE_MS_DEFAULT;
}

/* Some Wayland cursor themes lack a "none" cursor; fall back to a
 * transparent 1x1 texture so fullscreen still hides the pointer. */
static GdkCursor *
watch_blank_cursor(void)
{
    GdkCursor *cursor = gdk_cursor_new_from_name("none", NULL);
    if (cursor)
        return cursor;

    static const guint8 pixel[4] = { 0, 0, 0, 0 };
    GBytes *bytes = g_bytes_new_static(pixel, sizeof(pixel));
    GdkTexture *texture = gdk_texture_new_from_bytes(bytes, NULL);
    cursor = gdk_cursor_new_from_texture(texture, 0, 0, NULL);
    g_object_unref(texture);
    g_bytes_unref(bytes);
    return cursor;
}

static gboolean
watch_popover_open(WatchViewData *d)
{
    GtkWidget *buttons[] = { d->cc_btn, d->speed_btn, d->quality_btn };

    for (guint i = 0; i < G_N_ELEMENTS(buttons); i++) {
        if (!buttons[i] || !GTK_IS_MENU_BUTTON(buttons[i]))
            continue;
        GtkPopover *pop = gtk_menu_button_get_popover(
            GTK_MENU_BUTTON(buttons[i]));
        if (pop && gtk_widget_get_visible(GTK_WIDGET(pop)))
            return TRUE;
    }
    return FALSE;
}

static gboolean
watch_controls_hide_cb(gpointer user_data)
{
    WatchViewData *d = user_data;
    d->controls_hide_timer = 0;

    if (d->dead || d->controls_hovered || watch_popover_open(d))
        return G_SOURCE_REMOVE;

    if (d->app && d->app->player &&
        ft_player_get_state(d->app->player) == FT_PLAYER_PAUSED)
        return G_SOURCE_REMOVE;

    if (d->controls_revealer)
        gtk_revealer_set_reveal_child(GTK_REVEALER(d->controls_revealer),
                                      FALSE);

    if (d->seek_hover_pill)
        gtk_widget_set_visible(d->seek_hover_pill, FALSE);

    if (d->player_overlay) {
        if (!d->hidden_cursor)
            d->hidden_cursor = watch_blank_cursor();
        if (d->hidden_cursor)
            gtk_widget_set_cursor(d->player_overlay, d->hidden_cursor);
    }
    return G_SOURCE_REMOVE;
}

/* Starts the auto-hide countdown without changing visibility.  Used when the
 * pointer leaves the control bar: leaving must not re-reveal controls that
 * have just auto-hidden (GTK also emits "leave" when the bar unmaps). */
static void
watch_controls_arm_hide_timer(WatchViewData *d)
{
    if (!d || d->dead)
        return;

    if (d->controls_hide_timer > 0) {
        g_source_remove(d->controls_hide_timer);
        d->controls_hide_timer = 0;
    }

    if (d->controls_revealer &&
        !gtk_revealer_get_reveal_child(GTK_REVEALER(d->controls_revealer)))
        return;

    if (d->cinema && !d->controls_hovered &&
        !watch_popover_open(d) && d->app && d->app->player &&
        ft_player_get_state(d->app->player) != FT_PLAYER_PAUSED)
        d->controls_hide_timer = g_timeout_add(watch_controls_hide_ms(),
                                               watch_controls_hide_cb, d);
}

/* Reveals the controls, restores the cursor and optionally re-arms the timer. */
static void
watch_controls_show(WatchViewData *d, gboolean arm_timer)
{
    if (!d || d->dead)
        return;

    if (d->controls_hide_timer > 0) {
        g_source_remove(d->controls_hide_timer);
        d->controls_hide_timer = 0;
    }

    if (d->controls_revealer)
        gtk_revealer_set_reveal_child(GTK_REVEALER(d->controls_revealer), TRUE);
    if (d->player_overlay)
        gtk_widget_set_cursor(d->player_overlay, NULL);

    if (arm_timer)
        watch_controls_arm_hide_timer(d);
}

static void
on_player_motion(GtkEventControllerMotion *controller, gdouble x, gdouble y,
                 gpointer user_data)
{
    (void)controller; (void)x; (void)y;
    WatchViewData *d = user_data;
    if (watch_motion_enabled)
        watch_controls_show(d, TRUE);
}

static void
on_controls_enter(GtkEventControllerMotion *controller, gdouble x, gdouble y,
                  gpointer user_data)
{
    (void)controller; (void)x; (void)y;
    WatchViewData *d = user_data;
    /* Hover during a scripted auto-hide test would keep the revealer up. */
    if (!watch_motion_enabled)
        return;
    d->controls_hovered = TRUE;
    watch_controls_show(d, FALSE);
}

static void
on_controls_leave(GtkEventControllerMotion *controller, gpointer user_data)
{
    (void)controller;
    WatchViewData *d = user_data;
    d->controls_hovered = FALSE;
    watch_controls_arm_hide_timer(d);
}

static gboolean
watch_cinema_fit(gpointer user_data)
{
    WatchViewData *d = user_data;
    if (d->dead || !d->cinema) {
        d->cinema_timer = 0;
        return G_SOURCE_REMOVE;
    }

    GtkWindow *win = d->app && d->app->window
        ? GTK_WINDOW(d->app->window) : NULL;
    if (!win)
        return G_SOURCE_CONTINUE;

    gint window_w = gtk_widget_get_width(GTK_WIDGET(win));
    gint window_h = gtk_widget_get_height(GTK_WIDGET(win));

    gint chrome = 0;
    if (d->status_label && gtk_widget_get_visible(d->status_label))
        chrome += gtk_widget_get_height(d->status_label) + 4;

    gint video_h = window_h - chrome;
    if (window_w > 200 && video_h > 160 && d->aspect) {
        gfloat ratio = (gfloat)window_w / (gfloat)video_h;
        if (fabsf(gtk_aspect_frame_get_ratio(GTK_ASPECT_FRAME(d->aspect)) -
                  ratio) > 0.01f)
            gtk_aspect_frame_set_ratio(GTK_ASPECT_FRAME(d->aspect), ratio);
    }
    return G_SOURCE_CONTINUE;
}

static void
watch_update_fullscreen_button(WatchViewData *d)
{
    if (!d->fullscreen_btn)
        return;
    gtk_button_set_icon_name(GTK_BUTTON(d->fullscreen_btn),
                             d->cinema ? "view-restore-symbolic"
                                       : "view-fullscreen-symbolic");
    gtk_widget_set_tooltip_text(d->fullscreen_btn,
                                d->cinema ? "Exit fullscreen (F11 / Esc)"
                                          : "Fullscreen (F11)");
}

static void
watch_set_cinema(WatchViewData *d, gboolean full)
{
    if (!d || d->dead)
        return;

    GtkWindow *win = d->app && d->app->window
        ? GTK_WINDOW(d->app->window) : NULL;
    if (!win)
        return;

    full = full ? TRUE : FALSE;

    if (full && !d->cinema) {
        d->cinema = TRUE;
        d->app->media_fullscreen = TRUE;

        gtk_window_fullscreen(win);
        GtkWidget *titlebar = gtk_window_get_titlebar(win);
        if (titlebar)
            gtk_widget_set_visible(titlebar, FALSE);

        gtk_widget_set_visible(d->sidebar, FALSE);
        gtk_widget_set_visible(d->top_row, FALSE);
        gtk_widget_set_visible(d->title_label, FALSE);
        gtk_widget_set_visible(d->channel_row, FALSE);
        gtk_widget_set_visible(d->desc_box, FALSE);

        gtk_widget_set_margin_start(d->main_area, 0);
        gtk_widget_set_margin_end(d->main_area, 0);
        gtk_widget_set_margin_top(d->main_area, 0);
        gtk_widget_set_margin_bottom(d->main_area, 0);

        if (d->main_scrolled)
            gtk_scrolled_window_set_policy(
                GTK_SCROLLED_WINDOW(d->main_scrolled),
                GTK_POLICY_NEVER, GTK_POLICY_NEVER);

        watch_controls_show(d, TRUE);

        if (d->cinema_timer == 0)
            d->cinema_timer = g_timeout_add(300, watch_cinema_fit, d);
    } else if (!full && d->cinema) {
        d->cinema = FALSE;
        d->app->media_fullscreen = FALSE;

        gtk_window_unfullscreen(win);
        GtkWidget *titlebar = gtk_window_get_titlebar(win);
        if (titlebar)
            gtk_widget_set_visible(titlebar, TRUE);

        gtk_widget_set_visible(d->sidebar, TRUE);
        gtk_widget_set_visible(d->top_row, TRUE);
        gtk_widget_set_visible(d->title_label, TRUE);
        gtk_widget_set_visible(d->channel_row, TRUE);
        gtk_widget_set_visible(d->desc_box, TRUE);

        gtk_widget_set_margin_start(d->main_area, 16);
        gtk_widget_set_margin_end(d->main_area, 16);
        gtk_widget_set_margin_top(d->main_area, 10);
        gtk_widget_set_margin_bottom(d->main_area, 12);

        if (d->main_scrolled)
            gtk_scrolled_window_set_policy(
                GTK_SCROLLED_WINDOW(d->main_scrolled),
                GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);

        if (d->cinema_timer > 0) {
            g_source_remove(d->cinema_timer);
            d->cinema_timer = 0;
        }
        if (d->aspect)
            gtk_aspect_frame_set_ratio(GTK_ASPECT_FRAME(d->aspect),
                                       16.0f / 9.0f);

        d->controls_hovered = FALSE;
        watch_controls_show(d, FALSE);
    }

    watch_update_fullscreen_button(d);
}

static void
on_fullscreen_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    WatchViewData *d = user_data;
    watch_set_cinema(d, !d->cinema);
}

static void
on_video_double_click(GtkGestureClick *gesture, gint n_press, gdouble x,
                      gdouble y, gpointer user_data)
{
    (void)gesture; (void)x; (void)y;
    WatchViewData *d = user_data;
    /* Take focus from the header entry so Space/arrows control playback. */
    if (d->picture)
        gtk_widget_grab_focus(d->picture);
    if (n_press == 2 && !d->dead)
        watch_set_cinema(d, !d->cinema);
}

static void
on_window_fullscreen_changed(GObject *object, GParamSpec *pspec,
                             gpointer user_data)
{
    (void)pspec;
    WatchViewData *d = user_data;
    if (d->dead || !d->cinema)
        return;
    if (!gtk_window_is_fullscreen(GTK_WINDOW(object)))
        watch_set_cinema(d, FALSE);
}

/* Called by the app reconciler when leaving the watch page. */
void
ft_view_watch_exit_fullscreen(GtkWidget *view)
{
    WatchViewData *d = view
        ? g_object_get_data(G_OBJECT(view), "watch-data") : NULL;
    if (d && d->cinema)
        watch_set_cinema(d, FALSE);
}

static void
watch_toggle_play(WatchViewData *d)
{
    if (d->dead || !d->app->player)
        return;

    FtPlayer *player = d->app->player;
    FtPlayerState st = ft_player_get_state(player);
    if (st == FT_PLAYER_ERROR) {
        watch_retry_current(d);
        return;
    }
    if (st == FT_PLAYER_PLAYING) {
        ft_player_pause(player);
        watch_history_save(d);
        watch_controls_show(d, FALSE);
    } else {
        if (st == FT_PLAYER_ENDED) {
            d->advance_pending = FALSE;
            ft_player_seek(player, 0);
        }
        ft_player_play(player);
        watch_controls_show(d, TRUE);
    }
    watch_update_play_icon(d);
}

static void
on_play_pause_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    watch_toggle_play(user_data);
}

static void
set_button_icon_size(GtkWidget *btn, gint px)
{
    if (!btn || !GTK_IS_BUTTON(btn))
        return;
    GtkWidget *child = gtk_button_get_child(GTK_BUTTON(btn));
    if (GTK_IS_IMAGE(child))
        gtk_image_set_pixel_size(GTK_IMAGE(child), px);
}

static gint
watch_load_volume_setting(void)
{
    gint volume = 100;
    gchar *path = ft_storage_default_path();
    FtStorage storage;
    if (ft_storage_open(path, &storage)) {
        gchar *value = NULL;
        if (ft_storage_load_setting(&storage, "volume", &value)) {
            gint parsed = atoi(value);
            if (parsed >= 0 && parsed <= 100)
                volume = parsed;
            g_free(value);
        }
        ft_storage_close(&storage);
    }
    g_free(path);
    return volume;
}

static gboolean
save_volume_setting_cb(gpointer user_data)
{
    WatchViewData *d = user_data;
    d->volume_save_timer = 0;
    if (!d->volume_scale)
        return G_SOURCE_REMOVE;

    gint value = (gint)gtk_range_get_value(GTK_RANGE(d->volume_scale));
    gchar text[8];
    g_snprintf(text, sizeof text, "%d", value);

    gchar *path = ft_storage_default_path();
    FtStorage storage;
    if (ft_storage_open(path, &storage)) {
        ft_storage_save_setting(&storage, "volume", text);
        ft_storage_close(&storage);
    }
    g_free(path);
    return G_SOURCE_REMOVE;
}

static gdouble
watch_load_speed_setting(void)
{
    gdouble speed = 1.0;
    gchar *path = ft_storage_default_path();
    FtStorage storage;
    if (ft_storage_open(path, &storage)) {
        gchar *value = NULL;
        if (ft_storage_load_setting(&storage, "speed", &value)) {
            gdouble parsed = g_ascii_strtod(value, NULL);
            if (parsed >= 0.5 && parsed <= 2.0)
                speed = parsed;
            g_free(value);
        }
        ft_storage_close(&storage);
    }
    g_free(path);
    return speed;
}

static void
watch_save_speed_setting(gdouble speed)
{
    gchar *text = g_strdup_printf("%.2f", speed);
    gchar *path = ft_storage_default_path();
    FtStorage storage;
    if (ft_storage_open(path, &storage)) {
        ft_storage_save_setting(&storage, "speed", text);
        ft_storage_close(&storage);
    }
    g_free(path);
    g_free(text);
}

static gchar *
speed_label_text(gdouble speed)
{
    gdouble rounded = floor(speed + 0.5);
    if (fabs(speed - rounded) < 0.01)
        return g_strdup_printf("%d×", (gint)rounded);
    if (fabs(speed * 10.0 - floor(speed * 10.0 + 0.5)) < 0.01)
        return g_strdup_printf("%.1f×", speed);
    return g_strdup_printf("%.2f×", speed);
}

static void
update_speed_ui(WatchViewData *d)
{
    if (!d || !d->app || !d->app->player)
        return;

    gdouble speed = ft_player_get_speed(d->app->player);
    if (d->speed_label) {
        gchar *text = speed_label_text(speed);
        gtk_label_set_text(GTK_LABEL(d->speed_label), text);
        g_free(text);
    }
    if (d->speed_btn) {
        gchar *text = speed_label_text(speed);
        gchar *tip = g_strdup_printf("Playback speed: %s", text);
        gtk_widget_set_tooltip_text(d->speed_btn, tip);
        g_free(tip);
        g_free(text);
    }
    for (guint i = 0; i < SPEED_OPTION_COUNT; i++) {
        if (d->speed_checks[i])
            gtk_widget_set_opacity(d->speed_checks[i],
                fabs(speed - speed_options[i]) < 0.01 ? 1.0 : 0.0);
    }
}

static void
update_volume_icon(WatchViewData *d)
{
    if (!d->volume_icon || !d->volume_scale)
        return;

    gint value = (gint)gtk_range_get_value(GTK_RANGE(d->volume_scale));
    const gchar *icon = value <= 0
        ? "audio-volume-muted-symbolic"
        : (value < 50 ? "audio-volume-low-symbolic"
                      : "audio-volume-high-symbolic");
    gtk_image_set_from_icon_name(GTK_IMAGE(d->volume_icon), icon);
}

static void
on_volume_changed(GtkRange *range, gpointer user_data)
{
    WatchViewData *d = user_data;
    gdouble value = gtk_range_get_value(range);

    if (d->app && d->app->player)
        ft_player_set_volume(d->app->player, value / 100.0);
    if (value > 0)
        d->last_volume = value;
    update_volume_icon(d);

    if (d->volume_save_timer > 0)
        g_source_remove(d->volume_save_timer);
    d->volume_save_timer =
        g_timeout_add(500, save_volume_setting_cb, d);
}

static void
on_volume_mute_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    WatchViewData *d = user_data;
    if (!d->volume_scale)
        return;

    gdouble current = gtk_range_get_value(GTK_RANGE(d->volume_scale));
    gdouble target = current > 0 ? 0.0
                                 : (d->last_volume > 0 ? d->last_volume : 100.0);
    gtk_range_set_value(GTK_RANGE(d->volume_scale), target);
}

static void
on_seek_requested(FtSeekbar *bar, gdouble seconds, gpointer user_data)
{
    (void)bar;
    WatchViewData *d = user_data;
    if (d->dead || !d->app->player)
        return;

    ft_player_seek(d->app->player, seconds);
    d->last_pos = seconds;
    d->last_dur = ft_player_get_duration(d->app->player);
    d->progress_valid = TRUE;
    watch_history_save(d);
    watch_set_time_label(d, seconds, ft_player_get_duration(d->app->player));
}

/* The 40 px seekbar would clip a timestamp, so an overlay pill is centred on
 * the pointer, kept inside the player, and floated above the control bar. */
static void
watch_place_hover_pill(WatchViewData *d, gdouble x_pixels)
{
    if (!d->seek_hover_pill || !d->seekbar || !d->player_overlay)
        return;

    GtkWidget *pill = d->seek_hover_pill;
    GtkWidget *overlay = d->player_overlay;

    gint min_w = 0, nat_w = 0;
    gtk_widget_measure(pill, GTK_ORIENTATION_HORIZONTAL, -1,
                       &min_w, &nat_w, NULL, NULL);
    /* measure() includes the widget's margins, so subtract them first. */
    gint pill_w = MAX(0, MAX(min_w, nat_w) -
                         gtk_widget_get_margin_start(pill) -
                         gtk_widget_get_margin_end(pill));

    graphene_point_t pt;
    if (!gtk_widget_compute_point(d->seekbar, overlay,
                                  &GRAPHENE_POINT_INIT((float)x_pixels, 0.0f),
                                  &pt))
        return;

    gint overlay_w = gtk_widget_get_width(overlay);
    gint x = (gint)(pt.x - pill_w / 2.0);
    if (x < 6)
        x = 6;
    if (overlay_w > 0 && x > overlay_w - pill_w - 6)
        x = MAX(6, overlay_w - pill_w - 6);

    gint bottom_margin = 8;
    graphene_point_t bar_pt;
    if (gtk_widget_compute_point(d->controls_bar, overlay,
                                 &GRAPHENE_POINT_INIT(0.0f, 0.0f), &bar_pt)) {
        gint overlay_h = gtk_widget_get_height(overlay);
        bottom_margin = MAX(8, overlay_h - (gint)bar_pt.y + 8);
    }

    gtk_widget_set_margin_start(pill, x);
    gtk_widget_set_margin_bottom(pill, bottom_margin);
}

static void
on_seek_hover_changed(FtSeekbar *bar, gboolean visible, gdouble seconds,
                      gdouble x_pixels, gpointer user_data)
{
    (void)bar;
    WatchViewData *d = user_data;
    if (d->dead || !d->seek_hover_pill)
        return;

    if (!visible) {
        gtk_widget_set_visible(d->seek_hover_pill, FALSE);
        return;
    }

    gchar *txt = format_time(seconds);
    gtk_label_set_text(GTK_LABEL(d->seek_hover_pill), txt);
    g_free(txt);

    gtk_widget_set_visible(d->seek_hover_pill, TRUE);
    watch_place_hover_pill(d, x_pixels);
}

static void
on_back_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    WatchViewData *d = user_data;
    if (d->cinema)
        watch_set_cinema(d, FALSE);
    watch_history_save(d);
    if (d->app->player)
        ft_player_stop(d->app->player);
    ft_router_go_back(d->app);
}

static void
on_desc_toggle(GtkGestureClick *gesture, gint n_press, gdouble x, gdouble y,
               gpointer user_data)
{
    (void)gesture; (void)n_press; (void)x; (void)y;
    WatchViewData *d = user_data;
    d->description_expanded = !d->description_expanded;

    GtkLabel *desc = GTK_LABEL(d->desc_label);
    gtk_label_set_lines(desc, d->description_expanded ? -1 : 2);
    gtk_label_set_ellipsize(desc, d->description_expanded ? PANGO_ELLIPSIZE_NONE
                                                          : PANGO_ELLIPSIZE_END);
    gtk_label_set_text(GTK_LABEL(d->desc_more),
                       d->description_expanded ? "Show less" : "…more");
}

static void
watch_open_video(WatchViewData *d, const gchar *video_id)
{
    FtApp *app = d->app;

    FtVideo *found = NULL;
    if (app->selected_playlist) {
        for (GList *l = app->selected_playlist->videos; l; l = l->next) {
            FtVideo *v = l->data;
            if (g_strcmp0(v->id, video_id) == 0) { found = v; break; }
        }
    }

    GList *all = NULL;
    if (!found) {
        all = ft_app_get_all_cached_videos(app);
        for (GList *l = all; l; l = l->next) {
            FtVideo *v = l->data;
            if (g_strcmp0(v->id, video_id) == 0) { found = v; break; }
        }
    }

    if (!found) {
        g_list_free_full(all, (GDestroyNotify)ft_video_free);
        return;
    }

    ft_app_set_watch_video(app, ft_video_copy(found));
    g_list_free_full(all, (GDestroyNotify)ft_video_free);

    ft_app_refresh(app);
    ft_router_sync_hash(app);
}

static void
on_queue_row_clicked(GtkButton *btn, gpointer user_data)
{
    WatchViewData *d = user_data;
    const gchar *id = g_object_get_data(G_OBJECT(btn), "queue-id");
    if (id)
        watch_open_video(d, id);
}

static void
on_related_row_clicked(GtkButton *btn, gpointer user_data)
{
    WatchViewData *d = user_data;
    const gchar *id = g_object_get_data(G_OBJECT(btn), "related-id");
    if (id)
        watch_open_video(d, id);
}

static GtkCssProvider *
watch_css(void)
{
    static GtkCssProvider *css = NULL;
    if (!css) {
        css = gtk_css_provider_new();
        gtk_css_provider_load_from_string(css,
            ".ft-watch-title { font-weight: 800; font-size: 1.25rem; }"
            ".ft-player-surface { background-color: #000000; border-radius: 12px; }"
            ".ft-avatar { background-color: #0f766e; border-radius: 999px; "
                         "color: #ffffff; font-weight: bold; }"
            ".ft-desc { background-color: rgba(127,127,127,0.10); "
                       "border-radius: 12px; padding: 8px; }"
            ".ft-transport { background-color: transparent; padding: 0; }"
            ".ft-player-overlay { background-color: #000000; "
                                 "border-radius: 12px; }"
            /* Scrim: clear at the top, soft shadow at the bottom, so white
             * icons stay legible over bright scenes without a solid bar. */
            ".ft-controls-bar {"
            "  background-image: linear-gradient(to top,"
            "      rgba(0,0,0,0.72) 0%,"
            "      rgba(0,0,0,0.34) 55%,"
            "      rgba(0,0,0,0.0) 100%);"
            "  border-radius: 0 0 12px 12px;"
            "  padding: 26px 14px 10px 14px;"
            "}"
            ".ft-controls-bar button,"
            ".ft-controls-bar menubutton > button {"
            "  background: transparent;"
            "  border: none;"
            "  box-shadow: none;"
            "  color: #ffffff;"
            "  min-width: 30px;"
            "  min-height: 30px;"
            "  padding: 4px;"
            "}"
            ".ft-controls-bar button:hover,"
            ".ft-controls-bar menubutton > button:hover {"
            "  background-color: rgba(255,255,255,0.16);"
            "  border-radius: 999px;"
            "}"
            ".ft-controls-bar label { color: #ffffff; }"
            ".ft-time-label { font-weight: 600; font-size: 0.86rem; }"
            /* An overlay sibling of the bar, so it is never clipped. */
            ".ft-seek-hover-pill {"
            "  background-color: rgba(15,15,15,0.92);"
            "  color: #ffffff;"
            "  border-radius: 6px;"
            "  padding: 3px 8px;"
            "  font-size: 0.85rem;"
            "  font-weight: 700;"
            "  box-shadow: 0 2px 8px rgba(0,0,0,0.45);"
            "}"
            ".ft-center-play {"
            "  background-color: #1da1f2;"
            "  color: #ffffff;"
            "  border-radius: 999px;"
            "  min-width: 64px;"
            "  min-height: 64px;"
            "  padding: 0;"
            "  box-shadow: 0 4px 14px rgba(0,0,0,0.45);"
            "}"
            ".ft-center-play:hover { background-color: #3ea6ff; }"
            ".ft-retry-btn {"
            "  background-color: #1da1f2;"
            "  color: #ffffff;"
            "  border: none;"
            "  border-radius: 999px;"
            "  padding: 6px 16px;"
            "  font-weight: 700;"
            "}"
            ".ft-retry-btn:hover { background-color: #3ea6ff; }"
            ".ft-volume-scale trough {"
            "  background-color: rgba(255,255,255,0.30);"
            "  min-height: 3px;"
            "  border-radius: 2px;"
            "}"
            ".ft-volume-scale highlight {"
            "  background-color: #ffffff;"
            "  border-radius: 2px;"
            "}"
            ".ft-volume-scale slider {"
            "  background-color: #ffffff;"
            "  min-width: 12px;"
            "  min-height: 12px;"
            "  margin: 0;"
            "  border-radius: 999px;"
            "}"
            ".ft-queue-active { background-color: rgba(127,127,127,0.22); "
                               "border-radius: 8px; }"
            ".ft-queue-num { color: rgba(127,127,127,0.9); }"
            ".ft-queue-num-active { color: #3ea6ff; font-weight: bold; }"
            ".ft-sidebar { border-left: 1px solid rgba(127,127,127,0.18); }"
            ".ft-thumb { background-color: #1f1f1f; border-radius: 6px; }"
            ".ft-section-label { font-weight: bold; font-size: 1.05rem; }");
        gtk_style_context_add_provider_for_display(
            gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
            GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    }
    return css;
}

static guint
queue_index_of(FtApp *app, const gchar *video_id)
{
    if (!app->selected_playlist) return 0;
    guint i = 0;
    for (GList *l = app->selected_playlist->videos; l; l = l->next, i++) {
        FtVideo *v = l->data;
        if (g_strcmp0(v->id, video_id) == 0)
            return i;
    }
    return 0;
}

static GtkWidget *
sidebar_row_new(const gchar *css_class, const gchar *id_key, const gchar *id,
                GCallback callback, gpointer user_data)
{
    GtkWidget *btn = gtk_button_new();
    gtk_widget_add_css_class(btn, "flat");
    gtk_widget_add_css_class(btn, css_class);
    gtk_widget_set_hexpand(btn, TRUE);
    gtk_widget_set_halign(btn, GTK_ALIGN_FILL);
    g_object_set_data_full(G_OBJECT(btn), id_key, g_strdup(id), g_free);
    g_signal_connect(btn, "clicked", callback, user_data);
    return btn;
}

static GtkWidget *
sidebar_row_content(GtkWidget *btn, GtkWidget **out_title,
                    GtkWidget **out_channel, GtkWidget **out_meta,
                    GtkWidget **out_thumb)
{
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_hexpand(row, TRUE);
    gtk_widget_set_margin_top(row, 3);
    gtk_widget_set_margin_bottom(row, 3);
    gtk_widget_set_margin_start(row, 4);
    gtk_widget_set_margin_end(row, 4);

    GtkWidget *thumb = gtk_picture_new();
    gtk_widget_set_size_request(thumb, 120, 68);
    gtk_widget_set_halign(thumb, GTK_ALIGN_START);
    gtk_widget_set_valign(thumb, GTK_ALIGN_START);
    gtk_picture_set_can_shrink(GTK_PICTURE(thumb), TRUE);
    gtk_picture_set_content_fit(GTK_PICTURE(thumb), GTK_CONTENT_FIT_COVER);
    gtk_widget_add_css_class(thumb, "ft-thumb");

    GtkWidget *info = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
    gtk_widget_set_hexpand(info, TRUE);
    gtk_widget_set_valign(info, GTK_ALIGN_CENTER);

    GtkWidget *title = gtk_label_new(NULL);
    gtk_widget_set_halign(title, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(title), 0);
    gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
    gtk_label_set_lines(GTK_LABEL(title), 2);
    gtk_label_set_wrap(GTK_LABEL(title), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(title), 22);

    GtkWidget *channel = gtk_label_new(NULL);
    gtk_widget_set_halign(channel, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(channel), 0);
    gtk_label_set_ellipsize(GTK_LABEL(channel), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(channel, "dim-label");

    gtk_box_append(GTK_BOX(info), title);
    gtk_box_append(GTK_BOX(info), channel);

    GtkWidget *num = gtk_label_new(NULL);
    gtk_widget_set_size_request(num, 24, -1);
    gtk_widget_set_halign(num, GTK_ALIGN_START);
    gtk_widget_set_valign(num, GTK_ALIGN_START);
    gtk_widget_add_css_class(num, "ft-queue-num");

    gtk_box_append(GTK_BOX(row), num);
    gtk_box_append(GTK_BOX(row), thumb);
    gtk_box_append(GTK_BOX(row), info);
    gtk_button_set_child(GTK_BUTTON(btn), row);

    if (out_title)   *out_title = title;
    if (out_channel) *out_channel = channel;
    if (out_meta)    *out_meta = num;
    if (out_thumb)   *out_thumb = thumb;
    return row;
}

static GtkWidget *
queue_row_create(const gchar *id, gpointer item, gpointer user_data)
{
    WatchViewData *d = user_data;
    FtVideo *v = item;

    GtkWidget *btn = sidebar_row_new("ft-queue-row", "queue-id", id,
                                     G_CALLBACK(on_queue_row_clicked), d);
    GtkWidget *num = NULL, *title = NULL, *channel = NULL, *thumb = NULL;
    sidebar_row_content(btn, &title, &channel, &num, &thumb);

    g_object_set_data(G_OBJECT(btn), "queue-title", title);
    g_object_set_data(G_OBJECT(btn), "queue-channel", channel);
    g_object_set_data(G_OBJECT(btn), "queue-num", num);
    g_object_set_data(G_OBJECT(btn), "queue-thumb", thumb);
    g_object_set_data_full(G_OBJECT(thumb), "thumb-id",
                           g_strdup(v->id ? v->id : ""), g_free);

    ft_thumb_async_load_picture(thumb, v->id, v->thumbnail);
    return btn;
}

static void
queue_row_update(GtkWidget *row, const gchar *id, gpointer item,
                 gpointer user_data)
{
    WatchViewData *d = user_data;
    FtVideo *v = item;
    FtApp *app = d->app;

    GtkLabel *num = g_object_get_data(G_OBJECT(row), "queue-num");
    GtkLabel *title = g_object_get_data(G_OBJECT(row), "queue-title");
    GtkLabel *channel = g_object_get_data(G_OBJECT(row), "queue-channel");
    GtkWidget *thumb = g_object_get_data(G_OBJECT(row), "queue-thumb");

    gboolean active = app->watch_video &&
                      g_strcmp0(app->watch_video->id, v->id) == 0;

    if (num) {
        gchar *text = g_strdup_printf("%s%u", active ? "▶ " : "",
                                      queue_index_of(app, v->id) + 1);
        gtk_label_set_text(num, text);
        g_free(text);
        gtk_widget_remove_css_class(GTK_WIDGET(num),
            active ? "ft-queue-num" : "ft-queue-num-active");
        gtk_widget_add_css_class(GTK_WIDGET(num),
            active ? "ft-queue-num-active" : "ft-queue-num");
    }
    if (title)
        gtk_label_set_text(title, v->title ? v->title : "Video");
    if (channel)
        gtk_label_set_text(channel, v->channel_name ? v->channel_name : "");

    gtk_widget_remove_css_class(row, "ft-queue-active");
    if (active)
        gtk_widget_add_css_class(row, "ft-queue-active");

    g_object_set_data_full(G_OBJECT(row), "queue-id", g_strdup(id), g_free);

    if (thumb) {
        const gchar *thumb_id = g_object_get_data(G_OBJECT(thumb), "thumb-id");
        if (g_strcmp0(thumb_id, v->id) != 0) {
            ft_thumb_async_load_picture(thumb, v->id, v->thumbnail);
            g_object_set_data_full(G_OBJECT(thumb), "thumb-id",
                                   g_strdup(v->id ? v->id : ""), g_free);
        }
    }
}

static const gchar *
video_key(gpointer item, gpointer user_data)
{
    (void)user_data;
    FtVideo *v = item;
    return v ? v->id : NULL;
}

static GtkWidget *
related_row_create(const gchar *id, gpointer item, gpointer user_data)
{
    WatchViewData *d = user_data;
    FtVideo *v = item;

    GtkWidget *btn = sidebar_row_new("ft-related-row", "related-id", id,
                                     G_CALLBACK(on_related_row_clicked), d);
    GtkWidget *num = NULL, *title = NULL, *channel = NULL, *thumb = NULL;
    sidebar_row_content(btn, &title, &channel, &num, &thumb);
    gtk_widget_set_visible(num, FALSE);

    g_object_set_data(G_OBJECT(btn), "related-title", title);
    g_object_set_data(G_OBJECT(btn), "related-channel", channel);
    g_object_set_data(G_OBJECT(btn), "related-thumb", thumb);
    g_object_set_data_full(G_OBJECT(thumb), "thumb-id",
                           g_strdup(v->id ? v->id : ""), g_free);

    ft_thumb_async_load_picture(thumb, v->id, v->thumbnail);
    return btn;
}

static void
related_row_update(GtkWidget *row, const gchar *id, gpointer item,
                   gpointer user_data)
{
    (void)user_data;
    FtVideo *v = item;

    GtkLabel *title = g_object_get_data(G_OBJECT(row), "related-title");
    GtkLabel *channel = g_object_get_data(G_OBJECT(row), "related-channel");
    GtkWidget *thumb = g_object_get_data(G_OBJECT(row), "related-thumb");

    if (title)
        gtk_label_set_text(title, v->title ? v->title : "Video");
    if (channel)
        gtk_label_set_text(channel, v->channel_name ? v->channel_name : "");

    g_object_set_data_full(G_OBJECT(row), "related-id", g_strdup(id), g_free);

    if (thumb) {
        const gchar *thumb_id = g_object_get_data(G_OBJECT(thumb), "thumb-id");
        if (g_strcmp0(thumb_id, v->id) != 0) {
            ft_thumb_async_load_picture(thumb, v->id, v->thumbnail);
            g_object_set_data_full(G_OBJECT(thumb), "thumb-id",
                                   g_strdup(v->id ? v->id : ""), g_free);
        }
    }
}

/* Collects up to limit videos.  Playlist items come first, then the rest of
 * the cached catalog. */
static GList *
build_up_next(FtApp *app, guint limit)
{
    GList *candidates = ft_app_get_all_cached_videos(app);
    GList *all_pls = ft_app_get_all_cached_playlists(app);
    GHashTable *seen = g_hash_table_new(g_str_hash, g_str_equal);
    GList *result = NULL;

    if (app->watch_video && app->watch_video->id)
        g_hash_table_add(seen, app->watch_video->id);

    for (GList *l = all_pls; l && g_list_length(result) < limit; l = l->next) {
        FtPlaylist *p = l->data;
        for (GList *v = p->videos; v && g_list_length(result) < limit; v = v->next) {
            FtVideo *pv = v->data;
            if (!pv->id || g_hash_table_contains(seen, pv->id))
                continue;
            for (GList *a = candidates; a; a = a->next) {
                FtVideo *cv = a->data;
                if (g_strcmp0(cv->id, pv->id) == 0) {
                    g_hash_table_add(seen, cv->id);
                    result = g_list_append(result, ft_video_copy(cv));
                    break;
                }
            }
        }
    }

    for (GList *a = candidates; a && g_list_length(result) < limit; a = a->next) {
        FtVideo *cv = a->data;
        if (!cv->id || g_hash_table_contains(seen, cv->id))
            continue;
        g_hash_table_add(seen, cv->id);
        result = g_list_append(result, ft_video_copy(cv));
    }

    g_hash_table_destroy(seen);
    g_list_free_full(all_pls, (GDestroyNotify)ft_playlist_free);
    g_list_free_full(candidates, (GDestroyNotify)ft_video_free);
    return result;
}

/* Rows are only allocated during GTK's layout phase, so the scroll offset
 * cannot be computed right after ft_card_pool_sync().  Retry until the active
 * row has a real allocation, then align its top edge with the viewport. */
static gboolean
queue_scroll_active_tick(GtkWidget *widget, GdkFrameClock *clock,
                         gpointer user_data)
{
    (void)widget;
    (void)clock;
    WatchViewData *d = user_data;

    if (d->dead || !d->queue_list || !d->queue_scrolled ||
        !d->app->selected_playlist || !d->app->watch_video)
        return G_SOURCE_REMOVE;

    if (++d->queue_scroll_attempts > 600)
        return G_SOURCE_REMOVE;

    guint idx = queue_index_of(d->app, d->app->watch_video->id);
    GtkListBoxRow *row = gtk_list_box_get_row_at_index(
        GTK_LIST_BOX(d->queue_list), (gint)idx);
    if (!row)
        return G_SOURCE_REMOVE;

    GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(
        GTK_SCROLLED_WINDOW(d->queue_scrolled));
    if (!adj)
        return G_SOURCE_REMOVE;

    gdouble upper = gtk_adjustment_get_upper(adj);
    gdouble page = gtk_adjustment_get_page_size(adj);
    if (upper <= 0.0)
        return G_SOURCE_CONTINUE;
    gdouble max = upper - page;
    if (max <= 0.0)
        return G_SOURCE_REMOVE;

    gdouble target = -1;
    graphene_rect_t bounds;
    if (gtk_widget_compute_bounds(GTK_WIDGET(row), d->queue_list, &bounds) &&
        bounds.size.height >= 16.0f)
        target = bounds.origin.y;

    /* The active row can be outside the allocated viewport.  All queue rows
     * share one height, so derive the position from the first visible row. */
    if (target < 0) {
        GtkListBoxRow *first = gtk_list_box_get_row_at_index(
            GTK_LIST_BOX(d->queue_list), 0);
        graphene_rect_t first_bounds;
        if (first &&
            gtk_widget_compute_bounds(GTK_WIDGET(first), d->queue_list,
                                      &first_bounds) &&
            first_bounds.size.height >= 16.0f)
            target = first_bounds.origin.y +
                     (gdouble)idx * first_bounds.size.height;
    }
    if (target < 0)
        return G_SOURCE_CONTINUE;

    target = CLAMP(target, 0.0, max);
    gtk_adjustment_set_value(adj, target);
    if (fabs(gtk_adjustment_get_value(adj) - target) < 1.0)
        return G_SOURCE_REMOVE;
    return G_SOURCE_CONTINUE;
}

static void
queue_scroll_tick_destroy(gpointer user_data)
{
    WatchViewData *d = user_data;
    d->queue_scroll_tick = 0;
}

static void
queue_scroll_active_row(WatchViewData *d)
{
    if (!d->queue_scrolled || d->dead)
        return;
    if (d->queue_scroll_tick > 0)
        gtk_widget_remove_tick_callback(d->queue_list, d->queue_scroll_tick);
    d->queue_scroll_attempts = 0;
    d->queue_scroll_tick = gtk_widget_add_tick_callback(
        d->queue_list, queue_scroll_active_tick, d,
        queue_scroll_tick_destroy);
}

static void
on_playlist_flag_toggled(GtkToggleButton *btn, gpointer user_data)
{
    WatchViewData *d = user_data;
    if (!d || d->dead || !d->app || d->sidebar_syncing)
        return;

    gboolean active = gtk_toggle_button_get_active(btn);
    if ((GtkWidget *)btn == d->autoplay_toggle) {
        d->app->playlist_autoplay = active;
    } else if ((GtkWidget *)btn == d->repeat_toggle) {
        d->app->playlist_repeat = active;
    } else if ((GtkWidget *)btn == d->shuffle_toggle) {
        d->app->playlist_shuffle = active;
        if (d->shuffle_played)
            g_hash_table_remove_all(d->shuffle_played);
        g_clear_pointer(&d->next_item_id, g_free);
    }
}

static GtkWidget *
playlist_toggle_new(const gchar *label, const gchar *tooltip,
                    WatchViewData *d)
{
    GtkWidget *btn = gtk_toggle_button_new_with_label(label);
    gtk_widget_set_tooltip_text(btn, tooltip);
    gtk_widget_add_css_class(btn, "flat");
    g_signal_connect(btn, "toggled",
                     G_CALLBACK(on_playlist_flag_toggled), d);
    return btn;
}

static void
watch_sync_sidebar(WatchViewData *d)
{
    FtApp *app = d->app;
    gboolean in_playlist = app->selected_playlist &&
                           app->selected_playlist->videos != NULL;

    gtk_widget_set_visible(d->queue_panel, in_playlist);
    gtk_widget_set_visible(d->related_panel, !in_playlist);

    if (d->autoplay_toggle && d->repeat_toggle && d->shuffle_toggle) {
        d->sidebar_syncing = TRUE;
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(d->autoplay_toggle),
                                     app->playlist_autoplay);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(d->repeat_toggle),
                                     app->playlist_repeat);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(d->shuffle_toggle),
                                     app->playlist_shuffle);
        d->sidebar_syncing = FALSE;
    }

    if (in_playlist) {
        gtk_label_set_text(GTK_LABEL(d->queue_title),
                           app->selected_playlist->title
                               ? app->selected_playlist->title : "Playlist");
        gchar *sub = g_strdup_printf(
            "%u videos%s%s", g_list_length(app->selected_playlist->videos),
            app->selected_playlist->channel_name ? " • " : "",
            app->selected_playlist->channel_name
                ? app->selected_playlist->channel_name : "");
        gtk_label_set_text(GTK_LABEL(d->queue_sub), sub);
        g_free(sub);
        ft_card_pool_sync(d->queue_list, d->queue_pool,
                          app->selected_playlist->videos);
        queue_scroll_active_row(d);
        return;
    }

    /* Owned copies from build_up_next, borrowed by the pool only for this
     * sync. */
    GList *up_next = build_up_next(app, 12);
    ft_card_pool_sync(d->related_grid, d->related_pool, up_next);

    guint n = g_list_length(up_next);
    gtk_widget_set_visible(d->related_scrolled, n > 0);
    gtk_widget_set_visible(d->related_empty, n == 0);
    g_list_free_full(up_next, (GDestroyNotify)ft_video_free);
}

static GtkWidget *
sidebar_panel_new(const gchar *heading, GtkWidget **out_heading,
                  GtkWidget **out_sub)
{
    GtkWidget *panel = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(panel, TRUE);
    gtk_widget_set_vexpand(panel, TRUE);

    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_margin_top(header, 6);
    gtk_widget_set_margin_bottom(header, 6);
    gtk_widget_set_margin_start(header, 10);
    gtk_widget_set_margin_end(header, 10);

    GtkWidget *title = gtk_label_new(heading);
    gtk_widget_set_halign(title, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(title), 0);
    gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(title, "ft-section-label");
    gtk_box_append(GTK_BOX(header), title);

    GtkWidget *sub = gtk_label_new("");
    gtk_widget_set_halign(sub, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(sub), 0);
    gtk_label_set_ellipsize(GTK_LABEL(sub), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(sub, "dim-label");
    gtk_box_append(GTK_BOX(header), sub);

    gtk_box_append(GTK_BOX(panel), header);

    if (out_heading) *out_heading = title;
    if (out_sub)     *out_sub = sub;
    return panel;
}

static GtkWidget *
sidebar_list_new(void)
{
    GtkWidget *list = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
    gtk_widget_set_hexpand(list, TRUE);
    gtk_widget_add_css_class(list, "ft-sidebar-list");
    return list;
}

static void
watch_build_sidebar(WatchViewData *d)
{
    watch_css();

    d->sidebar = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(d->sidebar, FALSE);
    gtk_widget_set_vexpand(d->sidebar, TRUE);
    gtk_widget_set_size_request(d->sidebar, 360, -1);
    gtk_widget_add_css_class(d->sidebar, "ft-sidebar");

    d->queue_panel = sidebar_panel_new("Queue", &d->queue_title, &d->queue_sub);

    GtkWidget *queue_controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_margin_start(queue_controls, 10);
    gtk_widget_set_margin_end(queue_controls, 10);
    gtk_widget_set_margin_bottom(queue_controls, 6);
    d->autoplay_toggle = playlist_toggle_new(
        "Autoplay", "Play the next playlist video automatically", d);
    d->repeat_toggle = playlist_toggle_new(
        "Repeat", "Loop the playlist when it reaches the end", d);
    d->shuffle_toggle = playlist_toggle_new(
        "Shuffle", "Play playlist videos in random order", d);
    gtk_box_append(GTK_BOX(queue_controls), d->autoplay_toggle);
    gtk_box_append(GTK_BOX(queue_controls), d->repeat_toggle);
    gtk_box_append(GTK_BOX(queue_controls), d->shuffle_toggle);
    gtk_box_append(GTK_BOX(d->queue_panel), queue_controls);

    d->queue_list = sidebar_list_new();
    ft_card_pool_sync(d->queue_list, d->queue_pool, NULL);

    GtkWidget *q_scrolled = gtk_scrolled_window_new();
    d->queue_scrolled = q_scrolled;
    gtk_widget_set_hexpand(q_scrolled, TRUE);
    gtk_widget_set_vexpand(q_scrolled, TRUE);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(q_scrolled),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(q_scrolled), d->queue_list);
    gtk_box_append(GTK_BOX(d->queue_panel), q_scrolled);
    gtk_box_append(GTK_BOX(d->sidebar), d->queue_panel);

    d->related_panel = sidebar_panel_new("Up next", NULL, NULL);
    d->related_grid = sidebar_list_new();
    gtk_widget_set_vexpand(d->related_grid, TRUE);

    d->related_scrolled = gtk_scrolled_window_new();
    gtk_widget_set_hexpand(d->related_scrolled, TRUE);
    gtk_widget_set_vexpand(d->related_scrolled, TRUE);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(d->related_scrolled),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(d->related_scrolled),
                                  d->related_grid);
    gtk_box_append(GTK_BOX(d->related_panel), d->related_scrolled);

    d->related_empty = gtk_label_new("Nothing queued yet.\nSave a playlist to "
                                     "line up videos from your channels.");
    gtk_widget_set_halign(d->related_empty, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(d->related_empty), 0);
    gtk_label_set_wrap(GTK_LABEL(d->related_empty), TRUE);
    gtk_widget_set_margin_start(d->related_empty, 12);
    gtk_widget_set_margin_end(d->related_empty, 12);
    gtk_widget_set_margin_top(d->related_empty, 12);
    gtk_widget_add_css_class(d->related_empty, "dim-label");
    gtk_box_append(GTK_BOX(d->related_panel), d->related_empty);
    gtk_box_append(GTK_BOX(d->sidebar), d->related_panel);
}

static GtkWidget *
menu_heading(const gchar *text)
{
    GtkWidget *label = gtk_label_new(text);
    gtk_widget_set_halign(label, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_widget_add_css_class(label, "heading");
    gtk_widget_set_margin_bottom(label, 4);
    return label;
}

static GtkWidget *
menu_separator(void)
{
    GtkWidget *sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_widget_set_margin_top(sep, 4);
    gtk_widget_set_margin_bottom(sep, 4);
    return sep;
}

/* Inactive choices keep an empty check slot so labels align. */
static GtkWidget *
menu_row(const gchar *title, const gchar *sub, gboolean active,
         gboolean sensitive, GtkWidget **out_sub)
{
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_margin_top(row, 3);
    gtk_widget_set_margin_bottom(row, 3);

    GtkWidget *check = gtk_image_new_from_icon_name("object-select-symbolic");
    gtk_widget_set_size_request(check, 16, 16);
    gtk_widget_set_opacity(check, active ? 1.0 : 0.0);
    gtk_box_append(GTK_BOX(row), check);

    GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(text, TRUE);

    GtkWidget *title_label = gtk_label_new(title);
    gtk_widget_set_halign(title_label, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(title_label), 0);
    gtk_box_append(GTK_BOX(text), title_label);

    GtkWidget *sub_label = NULL;
    if (sub && *sub) {
        sub_label = gtk_label_new(sub);
        gtk_widget_set_halign(sub_label, GTK_ALIGN_START);
        gtk_label_set_xalign(GTK_LABEL(sub_label), 0);
        gtk_widget_add_css_class(sub_label, "dim-label");
        gtk_box_append(GTK_BOX(text), sub_label);
    }
    gtk_box_append(GTK_BOX(row), text);

    if (!sensitive)
        gtk_widget_set_sensitive(row, FALSE);

    if (out_sub)
        *out_sub = sub_label;
    return row;
}

static GtkWidget *
menu_popover_box(void)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_margin_top(box, 10);
    gtk_widget_set_margin_bottom(box, 10);
    gtk_widget_set_margin_start(box, 12);
    gtk_widget_set_margin_end(box, 12);
    return box;
}

static void
update_quality_label(WatchViewData *d)
{
    if (!d || !d->quality_sub_label)
        return;

    FtPlayer *player = d->app ? d->app->player : NULL;
    gboolean has_dims = player && player->video_width > 0 &&
                        player->video_height > 0;
    gchar *text;

    if (has_dims && d->loaded_height > 0)
        text = g_strdup_printf("%dp · %d×%d", d->loaded_height,
                               player->video_width, player->video_height);
    else if (has_dims && d->selected_height == 0)
        text = g_strdup_printf("Source · %d×%d",
                               player->video_width, player->video_height);
    else if (d->selected_height > 0)
        text = g_strdup_printf("%dp · loading…", d->selected_height);
    else
        text = g_strdup("Source stream");

    gtk_label_set_text(GTK_LABEL(d->quality_sub_label), text);
    if (d->quality_btn) {
        gchar *tip = g_strdup_printf("Quality: %s", text);
        gtk_widget_set_tooltip_text(d->quality_btn, tip);
        g_free(tip);
    }
    g_free(text);
}

static void
update_quality_menu(WatchViewData *d)
{
    if (!d || !d->quality_buttons[0])
        return;

    guint available = 0;
    gboolean any_video_only = FALSE;

    for (guint i = 0; i < FT_STREAM_QUALITY_COUNT; i++) {
        gint height = quality_menu_heights[i];
        const FtStreamQuality *q =
            ft_stream_quality_set_find(d->streams, height);
        gboolean can_play = q != NULL;
        gboolean active = can_play && height == d->selected_height;

        if (can_play) {
            available++;
            if (!q->muxed && !q->audio_url)
                any_video_only = TRUE;
        }

        gtk_widget_set_sensitive(d->quality_buttons[i], can_play);
        gtk_widget_set_tooltip_text(
            d->quality_buttons[i],
            can_play ? NULL : "Not available for this video");
        if (d->quality_checks[i])
            gtk_widget_set_opacity(d->quality_checks[i],
                                   active ? 1.0 : 0.0);
    }

    if (d->quality_note) {
        gchar *note = NULL;
        if (!d->streams)
            note = g_strdup("Resolving available qualities…");
        else if (available <= 1)
            note = g_strdup("Only one source format is available for this video.");
        else if (any_video_only)
            note = g_strdup("Higher qualities are video-only for this video.");

        gtk_label_set_text(GTK_LABEL(d->quality_note), note ? note : "");
        gtk_widget_set_visible(d->quality_note, note != NULL);
        g_free(note);
    }
}

static void
on_speed_row_clicked(GtkButton *btn, gpointer user_data)
{
    WatchViewData *d = user_data;
    gint index = GPOINTER_TO_INT(
        g_object_get_data(G_OBJECT(btn), "speed-index"));
    if (index < 0 || index >= SPEED_OPTION_COUNT)
        return;

    if (d->speed_popover)
        gtk_popover_popdown(GTK_POPOVER(d->speed_popover));

    gdouble speed = speed_options[index];
    if (d->app->player)
        ft_player_set_speed(d->app->player, speed);
    watch_save_speed_setting(speed);
    update_speed_ui(d);
}

/* Starts or restarts playback at one rung; on_player_ready applies the resume
 * fields once the new inputs open. */
static void
watch_quality_load(WatchViewData *d, const FtStreamQuality *q,
                   gboolean switching)
{
    if (!d->app->player || !q || !q->video_url || !*q->video_url)
        return;

    gchar *status = switching
        ? g_strdup_printf("Switching to %dp…", q->height)
        : g_strdup_printf("Loading %dp…", q->height);
    watch_hide_retry(d);
    d->awaiting_playback_start = TRUE;
    watch_set_status(d, status, TRUE);
    g_free(status);

    d->load_gen++;
    ft_player_load_async2(d->app->player, q->video_url,
                          q->muxed ? NULL : q->audio_url,
                          d->picture, on_player_ready, watch_req_new(d));
    update_quality_label(d);
    update_quality_menu(d);
}

static void
on_quality_row_clicked(GtkButton *btn, gpointer user_data)
{
    WatchViewData *d = user_data;
    gint height = GPOINTER_TO_INT(
        g_object_get_data(G_OBJECT(btn), "quality-height"));

    if (d->quality_popover)
        gtk_popover_popdown(GTK_POPOVER(d->quality_popover));

    if (!d->streams || height <= 0)
        return;

    if (height == d->selected_height &&
        (d->loaded_height == height || d->switching))
        return;

    const FtStreamQuality *q = ft_stream_quality_set_find(d->streams, height);
    if (!q || !q->video_url)
        return;

    /* Capture position and play state before load_async2 tears the media
     * down. */
    gdouble pos = 0;
    FtPlayerState state = FT_PLAYER_IDLE;
    if (d->app->player) {
        pos = ft_player_get_position(d->app->player);
        state = ft_player_get_state(d->app->player);
    }

    d->resume_pos = pos > 0.25 ? pos : -1;
    d->resume_pause = state != FT_PLAYER_PLAYING;
    d->selected_height = height;
    d->switching = d->loaded_height > 0;
    d->refresh_attempted = FALSE;
    d->expired_refreshes = 0;
    d->runtime_error_shown = FALSE;

    watch_quality_load(d, q, TRUE);
}

/* Popovers are separate toplevels, so the hover flag does not cover them:
 * keep the chrome up while a menu is open and re-arm the timer on close. */
static void
on_control_popover_visible(GObject *object, GParamSpec *pspec,
                           gpointer user_data)
{
    (void)pspec;
    WatchViewData *d = user_data;
    if (gtk_widget_get_visible(GTK_WIDGET(object)))
        watch_controls_show(d, FALSE);
    else
        watch_controls_show(d, TRUE);
}

static void
watch_adjust_volume(WatchViewData *d, gdouble delta)
{
    if (!d || d->dead || !d->volume_scale)
        return;

    gdouble current = gtk_range_get_value(GTK_RANGE(d->volume_scale));
    gdouble target = CLAMP(current + delta * 100.0, 0.0, 100.0);
    if (fabs(target - current) > 0.01)
        gtk_range_set_value(GTK_RANGE(d->volume_scale), target);
    watch_controls_show(d, TRUE);
}

/* Shortcuts must never steal keys while the user is typing in the header
 * search entry or navigating a popover menu. */
static gboolean
watch_keyboard_allowed(WatchViewData *d)
{
    if (!d || d->dead || d->app->active_view != FT_VIEW_WATCH)
        return FALSE;

    GtkRoot *root = gtk_widget_get_root(d->root);
    GtkWidget *focus = root ? gtk_root_get_focus(root) : NULL;
    if (focus && (GTK_IS_EDITABLE(focus) || GTK_IS_TEXT(focus)))
        return FALSE;
    if (focus && gtk_widget_get_ancestor(focus, GTK_TYPE_POPOVER))
        return FALSE;
    return TRUE;
}

static gboolean
shortcut_play_pause(GtkWidget *widget, GVariant *args, gpointer user_data)
{
    (void)widget; (void)args;
    WatchViewData *d = user_data;
    if (!watch_keyboard_allowed(d))
        return FALSE;
    watch_toggle_play(d);
    return TRUE;
}

static gboolean
watch_seek_by(WatchViewData *d, gdouble delta)
{
    if (!watch_keyboard_allowed(d) || !d->app->player)
        return FALSE;

    gdouble pos = ft_player_get_position(d->app->player);
    gdouble dur = ft_player_get_duration(d->app->player);
    gdouble target = pos + delta;
    if (target < 0) target = 0;
    if (dur > 0 && target > dur) target = dur;
    ft_player_seek(d->app->player, target);
    watch_controls_show(d, TRUE);
    return TRUE;
}

static gboolean
shortcut_seek_back(GtkWidget *widget, GVariant *args, gpointer user_data)
{
    (void)widget; (void)args;
    return watch_seek_by(user_data, -10.0);
}

static gboolean
shortcut_seek_forward(GtkWidget *widget, GVariant *args, gpointer user_data)
{
    (void)widget; (void)args;
    return watch_seek_by(user_data, 10.0);
}

static gboolean
shortcut_volume_up(GtkWidget *widget, GVariant *args, gpointer user_data)
{
    (void)widget; (void)args;
    WatchViewData *d = user_data;
    if (!watch_keyboard_allowed(d))
        return FALSE;
    watch_adjust_volume(d, 0.05);
    return TRUE;
}

static gboolean
shortcut_volume_down(GtkWidget *widget, GVariant *args, gpointer user_data)
{
    (void)widget; (void)args;
    WatchViewData *d = user_data;
    if (!watch_keyboard_allowed(d))
        return FALSE;
    watch_adjust_volume(d, -0.05);
    return TRUE;
}

static gboolean
shortcut_fullscreen(GtkWidget *widget, GVariant *args, gpointer user_data)
{
    (void)widget; (void)args;
    WatchViewData *d = user_data;
    if (!watch_keyboard_allowed(d))
        return FALSE;
    watch_set_cinema(d, !d->cinema);
    return TRUE;
}

static gboolean
shortcut_escape(GtkWidget *widget, GVariant *args, gpointer user_data)
{
    (void)widget; (void)args;
    WatchViewData *d = user_data;
    if (!watch_keyboard_allowed(d) || !d->cinema)
        return FALSE;
    watch_set_cinema(d, FALSE);
    return TRUE;
}

static void
watch_install_shortcuts(WatchViewData *d)
{
    GtkEventController *ctrl = gtk_shortcut_controller_new();
    gtk_shortcut_controller_set_scope(GTK_SHORTCUT_CONTROLLER(ctrl),
                                      GTK_SHORTCUT_SCOPE_GLOBAL);

    struct {
        const gchar *trigger;
        GtkShortcutFunc func;
    } shortcuts[] = {
        { "space",  shortcut_play_pause },
        { "k",      shortcut_play_pause },
        { "Left",   shortcut_seek_back   },
        { "Right",  shortcut_seek_forward },
        { "Up",     shortcut_volume_up   },
        { "Down",   shortcut_volume_down },
        { "F11",    shortcut_fullscreen },
        { "f",      shortcut_fullscreen },
        { "Escape", shortcut_escape },
    };

    for (guint i = 0; i < G_N_ELEMENTS(shortcuts); i++) {
        GtkShortcutTrigger *trigger =
            gtk_shortcut_trigger_parse_string(shortcuts[i].trigger);
        GtkShortcutAction *action =
            gtk_callback_action_new(shortcuts[i].func, d, NULL);
        GtkShortcut *sc = gtk_shortcut_new(trigger, action);
        gtk_shortcut_controller_add_shortcut(GTK_SHORTCUT_CONTROLLER(ctrl), sc);
    }

    gtk_widget_add_controller(d->root, ctrl);
}

/* Entry point used by app.c.  The window controller runs in the capture phase,
 * before focused buttons can consume arrow keys, but text focus still wins. */
gboolean
ft_view_watch_handle_key(FtApp *app, guint keyval)
{
    if (!app || !app->view_pages[FT_VIEW_WATCH])
        return FALSE;

    WatchViewData *d =
        g_object_get_data(G_OBJECT(app->view_pages[FT_VIEW_WATCH]),
                          "watch-data");
    if (!watch_keyboard_allowed(d))
        return FALSE;

    switch (keyval) {
    case GDK_KEY_space:
    case GDK_KEY_k:
        watch_toggle_play(d);
        return TRUE;
    case GDK_KEY_Left:
        return watch_seek_by(d, -10.0);
    case GDK_KEY_Right:
        return watch_seek_by(d, 10.0);
    case GDK_KEY_Up:
        watch_adjust_volume(d, 0.05);
        return TRUE;
    case GDK_KEY_Down:
        watch_adjust_volume(d, -0.05);
        return TRUE;
    case GDK_KEY_f:
    case GDK_KEY_F11:
        watch_set_cinema(d, !d->cinema);
        return TRUE;
    case GDK_KEY_Escape:
        if (!d->cinema)
            return FALSE;
        watch_set_cinema(d, FALSE);
        return TRUE;
    default:
        return FALSE;
    }
}

void
ft_view_watch_focus_player(FtApp *app)
{
    if (!app || !app->view_pages[FT_VIEW_WATCH])
        return;

    WatchViewData *d =
        g_object_get_data(G_OBJECT(app->view_pages[FT_VIEW_WATCH]),
                          "watch-data");
    if (!d || d->dead || !d->picture)
        return;

    /* Focusing inside an inactive toplevel breaks GTK's active-state
     * accounting and key events would not arrive anyway; clear it instead. */
    GtkRoot *root = gtk_widget_get_root(d->picture);
    if (root && GTK_IS_WINDOW(root) &&
        !gtk_window_is_active(GTK_WINDOW(root))) {
        gtk_window_set_focus(GTK_WINDOW(root), NULL);
        return;
    }

    gtk_widget_grab_focus(d->picture);
}

static void
watch_apply(WatchViewData *d)
{
    FtApp *app = d->app;
    FtVideo *v = app->watch_video;

    const gchar *new_id = (v && v->id) ? v->id : NULL;
    gboolean video_changed = g_strcmp0(d->video_id, new_id) != 0;

    if (video_changed) {
        watch_history_save(d);
        g_free(d->video_id);
        d->video_id = g_strdup(new_id);
        d->description_expanded = FALSE;
        g_clear_pointer(&d->next_item_id, g_free);

        /* Repairs stale context and auto-attaches a playlist when one of its
         * members is opened from Home, Search or a channel page.  Standalone
         * videos clear it so the sidebar shows related videos. */
        if (v && v->id) {
            gboolean in_playlist = FALSE;
            if (app->selected_playlist && app->selected_playlist->videos) {
                for (GList *l = app->selected_playlist->videos; l;
                     l = l->next) {
                    FtVideo *pv = l->data;
                    if (g_strcmp0(pv->id, v->id) == 0) {
                        in_playlist = TRUE;
                        break;
                    }
                }
            }
            if (!in_playlist) {
                FtPlaylist *pl = ft_app_find_playlist_for_video(app, v->id);
                if (pl)
                    ft_app_set_selected_playlist(app, pl);
                else if (app->selected_playlist)
                    ft_app_clear_selected_playlist(app);
            }
        }

        watch_start_load(d, v);
    }

    gtk_label_set_text(GTK_LABEL(d->title_label),
                       v && v->title ? v->title : "Video");
    const gchar *channel_name =
        v && !ft_channel_name_is_placeholder(v->channel_name)
            ? v->channel_name : "YouTube Channel";
    gtk_label_set_text(GTK_LABEL(d->channel_label), channel_name);
    ft_avatar_apply(d->avatar_label, channel_name,
                    v ? v->initials : NULL);

    const gchar *desc = v && v->description
        ? v->description
        : "Watch the full video stream in the Open Lecture player.";
    gtk_label_set_text(GTK_LABEL(d->desc_label), desc);
    gtk_label_set_lines(GTK_LABEL(d->desc_label),
                        d->description_expanded ? -1 : 2);
    gtk_label_set_ellipsize(GTK_LABEL(d->desc_label),
                            d->description_expanded ? PANGO_ELLIPSIZE_NONE
                                                    : PANGO_ELLIPSIZE_END);
    gtk_label_set_text(GTK_LABEL(d->desc_more),
                       d->description_expanded ? "Show less" : "…more");
    gtk_widget_set_visible(d->desc_more, desc && *desc);

    watch_update_play_icon(d);
    update_quality_label(d);
    update_quality_menu(d);
    watch_sync_sidebar(d);

    d->last_rev = app->watch_rev;
    d->last_data_rev = app->data_revision;
}

static void
watch_view_destroy(gpointer user_data)
{
    WatchViewData *d = user_data;

    /* Never leave the app fullscreen with a hidden titlebar. */
    if (d->cinema)
        watch_set_cinema(d, FALSE);

    watch_history_save(d);
    d->dead = TRUE;
    if (d->queue_scroll_tick > 0 && d->queue_list) {
        gtk_widget_remove_tick_callback(d->queue_list, d->queue_scroll_tick);
        d->queue_scroll_tick = 0;
    }
    if (d->position_timer > 0) {
        g_source_remove(d->position_timer);
        d->position_timer = 0;
    }
    if (d->volume_save_timer > 0) {
        g_source_remove(d->volume_save_timer);
        d->volume_save_timer = 0;
    }
    if (d->cinema_timer > 0) {
        g_source_remove(d->cinema_timer);
        d->cinema_timer = 0;
    }
    if (d->controls_hide_timer > 0) {
        g_source_remove(d->controls_hide_timer);
        d->controls_hide_timer = 0;
    }
    g_clear_object(&d->hidden_cursor);
    if (d->fullscreen_notify_id > 0 && d->app && d->app->window) {
        g_signal_handler_disconnect(d->app->window, d->fullscreen_notify_id);
        d->fullscreen_notify_id = 0;
    }
    if (d->app && d->app->player)
        ft_player_stop(d->app->player);
    watch_data_unref(d);
}

GtkWidget *
ft_view_watch_new(FtApp *app)
{
    watch_css();

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(box, TRUE);
    gtk_widget_set_vexpand(box, TRUE);

    FtVideo *v = app->watch_video;

    WatchViewData *d = g_new0(WatchViewData, 1);
    d->app = app;
    d->root = box;
    d->refs = 1;
    d->shuffle_played = g_hash_table_new_full(g_str_hash, g_str_equal,
                                              g_free, NULL);
    d->description_expanded = FALSE;
    d->last_rev = G_MAXUINT;     /* forces the first apply */
    d->last_data_rev = G_MAXUINT;

    if (app->player)
        ft_player_set_speed(app->player, watch_load_speed_setting());

    if (app->window &&
        g_object_class_find_property(G_OBJECT_GET_CLASS(app->window),
                                     "fullscreened"))
        d->fullscreen_notify_id = g_signal_connect(
            app->window, "notify::fullscreened",
            G_CALLBACK(on_window_fullscreen_changed), d);
    d->queue_pool = ft_card_pool_new(queue_row_create, queue_row_update,
                                     video_key, d, NULL);
    d->related_pool = ft_card_pool_new(related_row_create, related_row_update,
                                       video_key, d, NULL);

    GtkWidget *main_area = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    d->main_area = main_area;
    gtk_widget_set_hexpand(main_area, TRUE);
    gtk_widget_set_margin_start(main_area, 16);
    gtk_widget_set_margin_end(main_area, 16);
    gtk_widget_set_margin_top(main_area, 10);
    gtk_widget_set_margin_bottom(main_area, 12);

    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    d->top_row = top;
    gtk_widget_set_hexpand(top, TRUE);
    GtkWidget *back = gtk_button_new_from_icon_name("go-previous-symbolic");
    gtk_widget_add_css_class(back, "flat");
    g_signal_connect(back, "clicked", G_CALLBACK(on_back_clicked), d);
    gtk_box_append(GTK_BOX(top), back);

    GtkWidget *watch_tag = gtk_label_new("Now playing");
    gtk_widget_add_css_class(watch_tag, "dim-label");
    gtk_box_append(GTK_BOX(top), watch_tag);
    gtk_box_append(GTK_BOX(main_area), top);

    d->title_label = gtk_label_new(v ? v->title : "Video");
    gtk_label_set_xalign(GTK_LABEL(d->title_label), 0);
    gtk_widget_set_halign(d->title_label, GTK_ALIGN_START);
    gtk_widget_set_hexpand(d->title_label, TRUE);
    gtk_widget_set_margin_top(d->title_label, 6);
    gtk_label_set_wrap(GTK_LABEL(d->title_label), TRUE);
    gtk_widget_add_css_class(d->title_label, "ft-watch-title");

    GtkWidget *channel_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    d->channel_row = channel_row;
    gtk_widget_add_css_class(channel_row, "ft-channel-row");
    gtk_widget_set_hexpand(channel_row, TRUE);
    gtk_widget_set_margin_top(channel_row, 8);
    gtk_widget_set_margin_bottom(channel_row, 8);

    d->avatar_label = gtk_label_new("CH");
    gtk_widget_set_size_request(d->avatar_label, 44, 44);
    gtk_widget_set_halign(d->avatar_label, GTK_ALIGN_START);
    gtk_widget_set_valign(d->avatar_label, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(d->avatar_label, "ft-avatar");
    gtk_box_append(GTK_BOX(channel_row), d->avatar_label);

    d->channel_label = gtk_label_new(
        v && !ft_channel_name_is_placeholder(v->channel_name)
            ? v->channel_name : "YouTube Channel");
    gtk_widget_set_hexpand(d->channel_label, TRUE);
    gtk_widget_set_halign(d->channel_label, GTK_ALIGN_START);
    gtk_widget_set_valign(d->channel_label, GTK_ALIGN_CENTER);
    gtk_label_set_xalign(GTK_LABEL(d->channel_label), 0);
    gtk_box_append(GTK_BOX(channel_row), d->channel_label);

    GtkWidget *overlay = gtk_overlay_new();
    d->player_overlay = overlay;
    gtk_widget_set_hexpand(overlay, TRUE);
    gtk_widget_set_vexpand(overlay, TRUE);
    gtk_widget_add_css_class(overlay, "ft-player-overlay");
    gtk_widget_set_overflow(overlay, GTK_OVERFLOW_HIDDEN);

    GtkWidget *aspect = gtk_aspect_frame_new(0.5f, 0.5f, 16.0f / 9.0f, FALSE);
    d->aspect = aspect;
    gtk_widget_set_hexpand(aspect, TRUE);
    gtk_widget_set_size_request(aspect, 480, 270);
    gtk_widget_add_css_class(aspect, "ft-player-surface");
    d->picture = gtk_picture_new();
    gtk_widget_set_hexpand(d->picture, TRUE);
    gtk_widget_set_vexpand(d->picture, TRUE);
    gtk_widget_set_focusable(d->picture, TRUE);
    gtk_picture_set_can_shrink(GTK_PICTURE(d->picture), TRUE);
    gtk_picture_set_content_fit(GTK_PICTURE(d->picture), GTK_CONTENT_FIT_CONTAIN);
    gtk_aspect_frame_set_child(GTK_ASPECT_FRAME(aspect), d->picture);
    gtk_overlay_set_child(GTK_OVERLAY(overlay), aspect);

    d->center_play_btn =
        gtk_button_new_from_icon_name("media-playback-start-symbolic");
    gtk_widget_add_css_class(d->center_play_btn, "ft-center-play");
    gtk_widget_set_halign(d->center_play_btn, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(d->center_play_btn, GTK_ALIGN_CENTER);
    gtk_widget_set_size_request(d->center_play_btn, 64, 64);
    set_button_icon_size(d->center_play_btn, 30);
    gtk_widget_set_tooltip_text(d->center_play_btn, "Play / pause (Space)");
    g_signal_connect(d->center_play_btn, "clicked",
                     G_CALLBACK(on_play_pause_clicked), d);
    gtk_widget_set_visible(d->center_play_btn, FALSE);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), d->center_play_btn);

    GtkGesture *video_click = gtk_gesture_click_new();
    gtk_widget_add_controller(d->picture, GTK_EVENT_CONTROLLER(video_click));
    g_signal_connect(video_click, "pressed",
                     G_CALLBACK(on_video_double_click), d);
    gtk_widget_set_tooltip_text(d->picture,
                                "Double-click for fullscreen");

    GtkWidget *revealer = gtk_revealer_new();
    d->controls_revealer = revealer;
    gtk_revealer_set_transition_type(GTK_REVEALER(revealer),
                                     GTK_REVEALER_TRANSITION_TYPE_SLIDE_UP);
    gtk_revealer_set_transition_duration(GTK_REVEALER(revealer), 160);
    gtk_widget_set_halign(revealer, GTK_ALIGN_FILL);
    gtk_widget_set_valign(revealer, GTK_ALIGN_END);
    gtk_revealer_set_reveal_child(GTK_REVEALER(revealer), TRUE);

    GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    d->controls_bar = controls;
    gtk_widget_add_css_class(controls, "ft-controls-bar");

    d->seekbar = ft_seekbar_new();
    g_signal_connect(d->seekbar, "seek-requested",
                     G_CALLBACK(on_seek_requested), d);
    g_signal_connect(d->seekbar, FT_SEEKBAR_SIGNAL_HOVER_CHANGED,
                     G_CALLBACK(on_seek_hover_changed), d);
    gtk_box_append(GTK_BOX(controls), d->seekbar);

    GtkWidget *transport = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    d->transport = transport;
    gtk_widget_add_css_class(transport, "ft-transport");

    d->play_btn = gtk_button_new_from_icon_name("media-playback-start-symbolic");
    gtk_widget_add_css_class(d->play_btn, "flat");
    set_button_icon_size(d->play_btn, 20);
    gtk_widget_set_tooltip_text(d->play_btn, "Play / pause (Space)");
    g_signal_connect(d->play_btn, "clicked",
                     G_CALLBACK(on_play_pause_clicked), d);
    gtk_box_append(GTK_BOX(transport), d->play_btn);

    d->time_label = gtk_label_new("0:00 / 0:00");
    gtk_widget_add_css_class(d->time_label, "ft-time-label");
    gtk_label_set_xalign(GTK_LABEL(d->time_label), 0);
    gtk_box_append(GTK_BOX(transport), d->time_label);

    GtkWidget *spacer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(spacer, TRUE);
    gtk_box_append(GTK_BOX(transport), spacer);

    d->volume_btn = gtk_button_new();
    gtk_widget_add_css_class(d->volume_btn, "flat");
    d->volume_icon = gtk_image_new_from_icon_name("audio-volume-high-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(d->volume_icon), 18);
    gtk_button_set_child(GTK_BUTTON(d->volume_btn), d->volume_icon);
    gtk_widget_set_tooltip_text(d->volume_btn, "Mute / unmute");
    g_signal_connect(d->volume_btn, "clicked",
                     G_CALLBACK(on_volume_mute_clicked), d);
    gtk_box_append(GTK_BOX(transport), d->volume_btn);

    d->volume_scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL,
                                               0, 100, 1);
    gtk_scale_set_draw_value(GTK_SCALE(d->volume_scale), FALSE);
    gtk_widget_set_size_request(d->volume_scale, 76, -1);
    gtk_widget_set_valign(d->volume_scale, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(d->volume_scale, "ft-volume-scale");
    d->last_volume = watch_load_volume_setting();
    if (d->app->player)
        ft_player_set_volume(d->app->player, d->last_volume / 100.0);
    gtk_range_set_value(GTK_RANGE(d->volume_scale), d->last_volume);
    update_volume_icon(d);
    g_signal_connect(d->volume_scale, "value-changed",
                     G_CALLBACK(on_volume_changed), d);
    gtk_box_append(GTK_BOX(transport), d->volume_scale);

    d->speed_btn = gtk_menu_button_new();
    gtk_widget_add_css_class(d->speed_btn, "flat");
    gtk_widget_add_css_class(d->speed_btn, "ft-speed-btn");
    d->speed_label = gtk_label_new(NULL);
    gtk_menu_button_set_child(GTK_MENU_BUTTON(d->speed_btn), d->speed_label);
    gtk_widget_set_tooltip_text(d->speed_btn, "Playback speed");

    GtkWidget *speed_box = menu_popover_box();
    gtk_box_append(GTK_BOX(speed_box), menu_heading("Playback speed"));
    for (guint i = 0; i < SPEED_OPTION_COUNT; i++) {
        gchar *title = speed_label_text(speed_options[i]);
        GtkWidget *row = menu_row(title, NULL, FALSE, TRUE, NULL);
        g_free(title);
        gtk_widget_set_hexpand(row, TRUE);

        GtkWidget *btn = gtk_button_new();
        gtk_widget_add_css_class(btn, "flat");
        gtk_widget_set_hexpand(btn, TRUE);
        gtk_button_set_child(GTK_BUTTON(btn), row);
        g_object_set_data(G_OBJECT(btn), "speed-index", GINT_TO_POINTER(i));
        g_signal_connect(btn, "clicked",
                         G_CALLBACK(on_speed_row_clicked), d);
        gtk_box_append(GTK_BOX(speed_box), btn);
        d->speed_checks[i] = gtk_widget_get_first_child(row);
    }
    GtkWidget *speed_pop = gtk_popover_new();
    d->speed_popover = speed_pop;
    gtk_popover_set_child(GTK_POPOVER(speed_pop), speed_box);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(d->speed_btn), speed_pop);
    g_signal_connect(speed_pop, "notify::visible",
                     G_CALLBACK(on_control_popover_visible), d);
    gtk_box_append(GTK_BOX(transport), d->speed_btn);

    d->cc_btn = gtk_menu_button_new();
    gtk_widget_add_css_class(d->cc_btn, "flat");
    gtk_widget_add_css_class(d->cc_btn, "ft-cc-btn");
    GtkWidget *cc_icon =
        gtk_image_new_from_icon_name("media-view-subtitles-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(cc_icon), 18);
    gtk_menu_button_set_child(GTK_MENU_BUTTON(d->cc_btn), cc_icon);
    gtk_widget_set_tooltip_text(d->cc_btn, "Subtitles / CC");

    GtkWidget *cc_box = menu_popover_box();
    gtk_box_append(GTK_BOX(cc_box), menu_heading("Subtitles/CC"));
    gtk_box_append(GTK_BOX(cc_box), menu_row("Off", NULL, TRUE, TRUE, NULL));
    gtk_box_append(GTK_BOX(cc_box), menu_separator());
    gtk_box_append(GTK_BOX(cc_box),
                   menu_row("No caption tracks",
                            "This stream has no subtitle track.",
                            FALSE, FALSE, NULL));
    GtkWidget *cc_pop = gtk_popover_new();
    gtk_popover_set_child(GTK_POPOVER(cc_pop), cc_box);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(d->cc_btn), cc_pop);
    g_signal_connect(cc_pop, "notify::visible",
                     G_CALLBACK(on_control_popover_visible), d);
    gtk_box_append(GTK_BOX(transport), d->cc_btn);

    d->quality_btn = gtk_menu_button_new();
    gtk_widget_add_css_class(d->quality_btn, "flat");
    gtk_widget_add_css_class(d->quality_btn, "ft-quality-btn");
    GtkWidget *q_icon =
        gtk_image_new_from_icon_name("preferences-system-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(q_icon), 18);
    gtk_menu_button_set_child(GTK_MENU_BUTTON(d->quality_btn), q_icon);
    gtk_widget_set_tooltip_text(d->quality_btn, "Quality");

    GtkWidget *q_box = menu_popover_box();
    gtk_box_append(GTK_BOX(q_box), menu_heading("Quality"));

    d->quality_sub_label = gtk_label_new("Source stream");
    gtk_widget_set_halign(d->quality_sub_label, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(d->quality_sub_label), 0);
    gtk_widget_add_css_class(d->quality_sub_label, "dim-label");
    gtk_widget_set_margin_bottom(d->quality_sub_label, 2);
    gtk_box_append(GTK_BOX(q_box), d->quality_sub_label);
    gtk_box_append(GTK_BOX(q_box), menu_separator());

    for (guint i = 0; i < FT_STREAM_QUALITY_COUNT; i++) {
        gchar *title = g_strdup_printf("%dp", quality_menu_heights[i]);
        GtkWidget *row = menu_row(title, NULL, FALSE, TRUE, NULL);
        g_free(title);
        gtk_widget_set_hexpand(row, TRUE);

        GtkWidget *btn = gtk_button_new();
        gtk_widget_add_css_class(btn, "flat");
        gtk_widget_add_css_class(btn, "ft-quality-row");
        gtk_widget_set_hexpand(btn, TRUE);
        gtk_button_set_child(GTK_BUTTON(btn), row);
        gtk_widget_set_sensitive(btn, FALSE);
        g_object_set_data(G_OBJECT(btn), "quality-height",
                          GINT_TO_POINTER(quality_menu_heights[i]));
        g_signal_connect(btn, "clicked",
                         G_CALLBACK(on_quality_row_clicked), d);
        gtk_box_append(GTK_BOX(q_box), btn);

        d->quality_buttons[i] = btn;
        d->quality_checks[i] = gtk_widget_get_first_child(row);
    }

    d->quality_note = gtk_label_new("Resolving available qualities…");
    gtk_widget_set_halign(d->quality_note, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(d->quality_note), 0);
    gtk_label_set_wrap(GTK_LABEL(d->quality_note), TRUE);
    gtk_widget_set_margin_top(d->quality_note, 4);
    gtk_widget_add_css_class(d->quality_note, "dim-label");
    gtk_box_append(GTK_BOX(q_box), d->quality_note);

    GtkWidget *q_pop = gtk_popover_new();
    d->quality_popover = q_pop;
    gtk_popover_set_child(GTK_POPOVER(q_pop), q_box);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(d->quality_btn), q_pop);
    g_signal_connect(q_pop, "notify::visible",
                     G_CALLBACK(on_control_popover_visible), d);
    gtk_box_append(GTK_BOX(transport), d->quality_btn);

    d->fullscreen_btn = gtk_button_new_from_icon_name("view-fullscreen-symbolic");
    gtk_widget_add_css_class(d->fullscreen_btn, "flat");
    gtk_widget_add_css_class(d->fullscreen_btn, "ft-fullscreen-btn");
    set_button_icon_size(d->fullscreen_btn, 18);
    gtk_widget_set_tooltip_text(d->fullscreen_btn, "Fullscreen (F11)");
    g_signal_connect(d->fullscreen_btn, "clicked",
                     G_CALLBACK(on_fullscreen_clicked), d);
    gtk_box_append(GTK_BOX(transport), d->fullscreen_btn);
    gtk_box_append(GTK_BOX(controls), transport);

    update_volume_icon(d);

    gtk_revealer_set_child(GTK_REVEALER(revealer), controls);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), revealer);

    d->seek_hover_pill = gtk_label_new("");
    gtk_widget_add_css_class(d->seek_hover_pill, "ft-seek-hover-pill");
    gtk_widget_set_halign(d->seek_hover_pill, GTK_ALIGN_START);
    gtk_widget_set_valign(d->seek_hover_pill, GTK_ALIGN_END);
    gtk_widget_set_can_target(d->seek_hover_pill, FALSE);
    gtk_widget_set_visible(d->seek_hover_pill, FALSE);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), d->seek_hover_pill);

    /* Motion reveals the controls in fullscreen; hovering the bar keeps
     * them up until the pointer leaves. */
    GtkEventController *overlay_motion = gtk_event_controller_motion_new();
    gtk_widget_add_controller(overlay, overlay_motion);
    g_signal_connect(overlay_motion, "motion",
                     G_CALLBACK(on_player_motion), d);

    GtkEventController *controls_motion = gtk_event_controller_motion_new();
    gtk_widget_add_controller(controls, controls_motion);
    g_signal_connect(controls_motion, "enter",
                     G_CALLBACK(on_controls_enter), d);
    g_signal_connect(controls_motion, "leave",
                     G_CALLBACK(on_controls_leave), d);

    gtk_box_append(GTK_BOX(main_area), overlay);

    d->status_label = gtk_label_new("Loading video…");
    gtk_widget_set_halign(d->status_label, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(d->status_label), 0);
    gtk_widget_set_margin_top(d->status_label, 4);
    gtk_widget_add_css_class(d->status_label, "dim-label");
    gtk_label_set_wrap(GTK_LABEL(d->status_label), TRUE);
    gtk_box_append(GTK_BOX(main_area), d->status_label);

    d->retry_btn = gtk_button_new_with_label("Retry playback");
    gtk_widget_add_css_class(d->retry_btn, "ft-retry-btn");
    gtk_widget_set_halign(d->retry_btn, GTK_ALIGN_START);
    gtk_widget_set_margin_top(d->retry_btn, 4);
    gtk_widget_set_visible(d->retry_btn, FALSE);
    g_signal_connect(d->retry_btn, "clicked",
                     G_CALLBACK(on_retry_clicked), d);
    gtk_box_append(GTK_BOX(main_area), d->retry_btn);

    gtk_box_append(GTK_BOX(main_area), d->title_label);
    gtk_box_append(GTK_BOX(main_area), d->channel_row);

    d->desc_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(d->desc_box, TRUE);
    gtk_widget_set_margin_top(d->desc_box, 10);
    gtk_widget_add_css_class(d->desc_box, "ft-desc");
    gtk_widget_set_cursor_from_name(d->desc_box, "pointer");

    d->desc_label = gtk_label_new(
        v && v->description ? v->description
                            : "Watch the full video stream in the Open Lecture player.");
    gtk_widget_set_halign(d->desc_label, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(d->desc_label), 0);
    gtk_label_set_wrap(GTK_LABEL(d->desc_label), TRUE);
    gtk_label_set_lines(GTK_LABEL(d->desc_label), 2);
    gtk_label_set_ellipsize(GTK_LABEL(d->desc_label), PANGO_ELLIPSIZE_END);

    d->desc_more = gtk_label_new("…more");
    gtk_widget_set_halign(d->desc_more, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(d->desc_more), 0);
    gtk_widget_set_margin_top(d->desc_more, 2);

    GtkGesture *desc_gesture = gtk_gesture_click_new();
    gtk_widget_add_controller(GTK_WIDGET(d->desc_box),
                              GTK_EVENT_CONTROLLER(desc_gesture));
    g_signal_connect(desc_gesture, "pressed", G_CALLBACK(on_desc_toggle), d);

    gtk_box_append(GTK_BOX(d->desc_box), d->desc_label);
    gtk_box_append(GTK_BOX(d->desc_box), d->desc_more);
    gtk_box_append(GTK_BOX(main_area), d->desc_box);

    GtkWidget *main_scrolled = gtk_scrolled_window_new();
    d->main_scrolled = main_scrolled;
    gtk_widget_set_hexpand(main_scrolled, TRUE);
    gtk_widget_set_vexpand(main_scrolled, TRUE);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(main_scrolled),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(main_scrolled), main_area);

    watch_build_sidebar(d);

    /* Fluid video column plus a fixed 360 px sidebar. */
    GtkWidget *split = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(split, TRUE);
    gtk_widget_set_vexpand(split, TRUE);
    gtk_widget_set_hexpand(main_scrolled, TRUE);
    gtk_widget_set_hexpand(d->sidebar, FALSE);
    gtk_box_append(GTK_BOX(split), main_scrolled);
    gtk_box_append(GTK_BOX(split), d->sidebar);
    gtk_box_append(GTK_BOX(box), split);

    g_object_set_data_full(G_OBJECT(box), "watch-data", d, watch_view_destroy);

    watch_install_shortcuts(d);
    update_speed_ui(d);

    watch_apply(d);

    return box;
}

void
ft_view_watch_update(GtkWidget *view, FtApp *app)
{
    WatchViewData *d = g_object_get_data(G_OBJECT(view), "watch-data");
    if (!d) return;
    if (d->last_rev == app->watch_rev &&
        d->last_data_rev == app->data_revision)
        return;

    watch_apply(d);
}
