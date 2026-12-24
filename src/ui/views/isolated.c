/*
 * Isolated single-video page: player, title, duration and description, with no
 * feed or recommendations.  Async results are tagged with a load generation so
 * a late response for a previous video can never overwrite the current one.
 */

#include <gtk/gtk.h>
#include "ui/views/isolated.h"
#include "app.h"
#include "router.h"
#include "api.h"
#include "player.h"
#include "storage.h"
#include "ui/widgets/seekbar.h"

#define SEEKBAR_UPDATE_MS 500

typedef struct {
    FtApp *app;
    GtkWidget *picture;
    GtkWidget *seekbar;
    GtkWidget *play_btn;
    GtkWidget *time_label;
    GtkWidget *title_label;
    GtkWidget *desc_label;
    GtkWidget *status_label;
    GtkWidget *retry_btn;

    guint position_timer;
    gint refs;
    gboolean dead;

    gdouble last_pos;           /* snapshot surviving player stop */
    gdouble last_dur;
    gboolean progress_valid;

    gchar *video_id;            /* owned */
    gchar *meta_requested_id;   /* metadata fetch in flight for this id */
    const FtVideo *last_meta;   /* borrowed, compared by identity */
    guint load_gen;             /* guards stale async stream results */
} IsolatedViewData;

typedef struct {
    IsolatedViewData *d;
    guint gen;
} IsolatedReq;

static gboolean update_seekbar(gpointer user_data);
static void on_stream_extracted(json_object *result, const gchar *error,
                                gpointer user_data);
static void on_player_ready(gboolean ok, const gchar *error_message,
                            gpointer user_data);

static IsolatedViewData *
isolated_data_ref(IsolatedViewData *d)
{
    d->refs++;
    return d;
}

static void
isolated_data_unref(IsolatedViewData *d)
{
    if (d->refs > 0)
        d->refs--;
    if (d->refs > 0)
        return;

    if (d->position_timer > 0) {
        g_source_remove(d->position_timer);
        d->position_timer = 0;
    }
    g_clear_pointer(&d->video_id, g_free);
    g_clear_pointer(&d->meta_requested_id, g_free);
    g_free(d);
}

static IsolatedReq *
isolated_req_new(IsolatedViewData *d)
{
    IsolatedReq *req = g_new0(IsolatedReq, 1);
    req->d = isolated_data_ref(d);
    req->gen = d->load_gen;
    return req;
}

static void
isolated_req_free(IsolatedReq *req)
{
    if (!req) return;
    isolated_data_unref(req->d);
    g_free(req);
}

static void
isolated_set_status(IsolatedViewData *d, const gchar *text, gboolean visible)
{
    gtk_label_set_text(GTK_LABEL(d->status_label), text ? text : "");
    gtk_widget_set_visible(d->status_label, visible);
}

static void
isolated_set_retry_visible(IsolatedViewData *d, gboolean visible)
{
    if (d && d->retry_btn)
        gtk_widget_set_visible(d->retry_btn, visible);
}

/* Persists the current position for the isolated video.  Uses the snapshot
 * when the player has already been stopped, so exit paths never lose the last
 * known position. */
static void
isolated_save_progress(IsolatedViewData *d)
{
    if (!d || !d->app || !d->app->player || !d->video_id || !*d->video_id)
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
        if (!video && d->app->isolated_video_data &&
            g_strcmp0(d->app->isolated_video_data->id, d->video_id) == 0)
            video = ft_video_copy(d->app->isolated_video_data);
        if (video) {
            item->title = g_strdup(video->title);
            item->thumbnail = g_strdup(video->thumbnail);
            item->channel_id = g_strdup(video->channel_id);
            item->channel_name = g_strdup(video->channel_name);
            ft_video_free(video);
        }
        if (!item->thumbnail) {
            item->thumbnail = g_strdup_printf(
                "https://i.ytimg.com/vi/%s/maxresdefault.jpg", d->video_id);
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
    d->app->history_revision++;
}

static void
isolated_start_load(IsolatedViewData *d, const gchar *video_id)
{
    d->load_gen++;
    isolated_set_retry_visible(d, FALSE);

    if (d->position_timer > 0) {
        g_source_remove(d->position_timer);
        d->position_timer = 0;
    }
    if (d->app->player)
        ft_player_stop(d->app->player);

    if (!video_id || !*video_id) {
        isolated_set_status(d, "No video selected", TRUE);
        return;
    }

    isolated_set_status(d, "Loading video…", TRUE);

    if (!d->app->player) {
        isolated_set_status(d, "Player unavailable", TRUE);
        return;
    }

    ft_api_extract_stream_url(d->app, video_id, on_stream_extracted,
                              isolated_req_new(d));
}

static void
on_isolated_retry_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    IsolatedViewData *d = user_data;
    if (d->dead)
        return;
    isolated_start_load(d, d->video_id);
}

static void
on_player_ready(gboolean ok, const gchar *error_message, gpointer user_data)
{
    IsolatedReq *req = user_data;
    IsolatedViewData *d = req->d;

    if (d->dead || req->gen != d->load_gen) {
        isolated_req_free(req);
        return;
    }

    if (!ok) {
        isolated_set_status(d, error_message ? error_message : "Playback failed",
                            TRUE);
        isolated_set_retry_visible(d, TRUE);
        isolated_req_free(req);
        return;
    }

    isolated_set_status(d, NULL, FALSE);
    ft_player_play(d->app->player);

    if (d->position_timer == 0)
        d->position_timer = g_timeout_add(SEEKBAR_UPDATE_MS, update_seekbar, d);

    isolated_req_free(req);
}

static void
on_stream_extracted(json_object *result, const gchar *error,
                    gpointer user_data)
{
    IsolatedReq *req = user_data;
    IsolatedViewData *d = req->d;

    if (d->dead || req->gen != d->load_gen) {
        isolated_req_free(req);
        return;
    }

    if (error || !result) {
        isolated_set_status(d, error ? error : "Could not resolve video stream",
                            TRUE);
        isolated_set_retry_visible(d, TRUE);
        isolated_req_free(req);
        return;
    }

    const gchar *stream_url = ft_api_find_stream_url(result);
    if (!stream_url || !*stream_url) {
        isolated_set_status(d, "No playable stream found", TRUE);
        isolated_set_retry_visible(d, TRUE);
        isolated_req_free(req);
        return;
    }

    isolated_set_status(d, "Loading video…", TRUE);
    ft_player_load_async(d->app->player, stream_url, d->picture,
                         on_player_ready, isolated_req_new(d));

    isolated_req_free(req);
}

static gboolean
update_seekbar(gpointer user_data)
{
    IsolatedViewData *d = user_data;
    if (d->dead || !d->app->player)
        return G_SOURCE_REMOVE;

    FtPlayer *player = d->app->player;
    FtPlayerState st = ft_player_get_state(player);
    gdouble pos = ft_player_get_position(player);
    gdouble dur = ft_player_get_duration(player);
    if (st != FT_PLAYER_IDLE && st != FT_PLAYER_LOADING) {
        d->last_pos = pos;
        d->last_dur = dur;
        d->progress_valid = TRUE;
    }
    ft_seekbar_set_position(FT_SEEKBAR(d->seekbar), pos);
    ft_seekbar_set_duration(FT_SEEKBAR(d->seekbar), dur);
    ft_seekbar_set_buffered(FT_SEEKBAR(d->seekbar), dur);

    if (d->time_label) {
        gint total = (gint)(pos > 0 ? pos : 0);
        gint dtot = (gint)(dur > 0 ? dur : 0);
        gchar *txt = g_strdup_printf("%d:%02d / %d:%02d",
                                     total / 60, total % 60,
                                     dtot / 60, dtot % 60);
        gtk_label_set_text(GTK_LABEL(d->time_label), txt);
        g_free(txt);
    }

    if (d->play_btn) {
        gboolean playing = st == FT_PLAYER_PLAYING;
        gtk_button_set_label(GTK_BUTTON(d->play_btn), playing ? "Pause" : "Play");
    }
    if (st == FT_PLAYER_ERROR) {
        const gchar *error = ft_player_get_error(player);
        if (error && *error)
            isolated_set_status(d, error, TRUE);
        isolated_set_retry_visible(d, TRUE);
    }
    return G_SOURCE_CONTINUE;
}

static void
on_play_pause_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    IsolatedViewData *d = user_data;
    if (d->dead || !d->app->player)
        return;

    FtPlayer *player = d->app->player;
    FtPlayerState st = ft_player_get_state(player);
    if (st == FT_PLAYER_ERROR) {
        isolated_start_load(d, d->video_id);
        return;
    }
    if (st == FT_PLAYER_PLAYING) {
        ft_player_pause(player);
    } else {
        if (st == FT_PLAYER_ENDED)
            ft_player_seek(player, 0);
        ft_player_play(player);
    }
}

/* Seeks only the player; no view update. */
static void
on_seek_requested(FtSeekbar *bar, gdouble seconds, gpointer user_data)
{
    (void)bar;
    IsolatedViewData *d = user_data;
    if (!d->dead && d->app->player)
        ft_player_seek(d->app->player, seconds);
}

static void
on_isolated_back_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    IsolatedViewData *d = user_data;
    isolated_save_progress(d);
    if (d->app->player)
        ft_player_stop(d->app->player);
    ft_router_go_back(d->app);
}

static void
isolated_apply(IsolatedViewData *d)
{
    FtApp *app = d->app;
    const gchar *id = app->isolated_video_id;
    gboolean id_changed = g_strcmp0(d->video_id, id) != 0;

    if (id_changed) {
        /* Snapshot/save the old video before switching ids. */
        isolated_save_progress(d);

        g_free(d->video_id);
        d->video_id = g_strdup(id);
        d->last_meta = NULL;
        d->last_pos = 0;
        d->last_dur = 0;
        d->progress_valid = FALSE;
        g_clear_pointer(&d->meta_requested_id, g_free);

        gtk_label_set_text(GTK_LABEL(d->title_label), "Video");
        gtk_label_set_text(GTK_LABEL(d->desc_label), "");

        isolated_start_load(d, id);

        if (id && *id && g_strcmp0(d->meta_requested_id, id) != 0) {
            /* Drop metadata belonging to the previous video so it can never
             * linger while the new request is in flight. */
            if (app->isolated_video_data &&
                g_strcmp0(app->isolated_video_data->id, id) != 0) {
                ft_video_free(app->isolated_video_data);
                app->isolated_video_data = NULL;
            }
            d->meta_requested_id = g_strdup(id);
            ft_api_fetch_video_meta(app, id);
        }
    }

    /* The api layer replaces the object wholesale, so identity suffices. */
    if (app->isolated_video_data != d->last_meta) {
        d->last_meta = app->isolated_video_data;
        FtVideo *meta = app->isolated_video_data;
        gtk_label_set_text(GTK_LABEL(d->title_label),
                           meta && meta->title ? meta->title : "Video");
        gtk_label_set_text(GTK_LABEL(d->desc_label),
                           meta && meta->description ? meta->description : "");
    }
}

static void
isolated_view_destroy(gpointer user_data)
{
    IsolatedViewData *d = user_data;
    d->dead = TRUE;
    if (d->position_timer > 0) {
        g_source_remove(d->position_timer);
        d->position_timer = 0;
    }
    if (d->app && g_app && d->app == g_app)
        isolated_save_progress(d);
    if (d->app && d->app->player)
        ft_player_stop(d->app->player);
    isolated_data_unref(d);
}

void
ft_view_isolated_save_progress(FtApp *app)
{
    if (!app || !app->view_pages[FT_VIEW_ISOLATED])
        return;
    IsolatedViewData *d = g_object_get_data(
        G_OBJECT(app->view_pages[FT_VIEW_ISOLATED]), "isolated-data");
    if (d && !d->dead)
        isolated_save_progress(d);
}

GtkWidget *
ft_view_isolated_new(FtApp *app, const gchar *video_id)
{
    (void)video_id;   /* the route lives in app->isolated_video_id */

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(box, TRUE);
    gtk_widget_set_vexpand(box, TRUE);
    gtk_widget_set_margin_start(box, 12);
    gtk_widget_set_margin_end(box, 12);
    gtk_widget_set_margin_top(box, 8);

    IsolatedViewData *d = g_new0(IsolatedViewData, 1);
    d->app = app;
    d->refs = 1;

    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_hexpand(header, TRUE);
    gtk_widget_set_margin_top(header, 6);
    gtk_widget_set_margin_start(header, 6);
    gtk_widget_set_margin_end(header, 6);

    GtkWidget *tag = gtk_label_new("Isolated Video • No Suggestions");
    gtk_widget_set_halign(tag, GTK_ALIGN_START);
    gtk_widget_set_opacity(tag, 0.6);
    gtk_box_append(GTK_BOX(header), tag);

    GtkWidget *back = gtk_button_new_with_label("Back to Open Lecture");
    gtk_box_append(GTK_BOX(header), back);
    g_signal_connect(back, "clicked", G_CALLBACK(on_isolated_back_clicked), d);

    d->picture = gtk_picture_new();
    gtk_widget_set_hexpand(d->picture, TRUE);
    gtk_widget_set_vexpand(d->picture, TRUE);
    gtk_widget_set_size_request(d->picture, 640, 360);
    gtk_widget_set_margin_top(d->picture, 8);
    gtk_widget_add_css_class(d->picture, "ft-player-surface");

    d->status_label = gtk_label_new("Loading video…");
    gtk_widget_set_halign(d->status_label, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(d->status_label), 0);
    gtk_widget_set_margin_top(d->status_label, 4);
    gtk_widget_set_opacity(d->status_label, 0.75);
    gtk_label_set_wrap(GTK_LABEL(d->status_label), TRUE);

    d->retry_btn = gtk_button_new_with_label("Retry");
    gtk_widget_set_halign(d->retry_btn, GTK_ALIGN_START);
    gtk_widget_set_margin_top(d->retry_btn, 4);
    gtk_widget_set_visible(d->retry_btn, FALSE);
    g_signal_connect(d->retry_btn, "clicked",
                     G_CALLBACK(on_isolated_retry_clicked), d);

    d->seekbar = ft_seekbar_new();
    g_signal_connect(d->seekbar, "seek-requested",
                     G_CALLBACK(on_seek_requested), d);
    gtk_widget_set_margin_top(d->seekbar, 8);

    GtkWidget *transport = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_margin_top(transport, 4);
    d->play_btn = gtk_button_new_with_label("Play");
    g_signal_connect(d->play_btn, "clicked",
                     G_CALLBACK(on_play_pause_clicked), d);
    d->time_label = gtk_label_new("0:00 / 0:00");
    gtk_widget_add_css_class(d->time_label, "dim-label");
    gtk_box_append(GTK_BOX(transport), d->play_btn);
    gtk_box_append(GTK_BOX(transport), d->time_label);

    d->title_label = gtk_label_new("Video");
    gtk_widget_set_halign(d->title_label, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(d->title_label), 0);
    gtk_widget_set_margin_top(d->title_label, 8);
    gtk_label_set_wrap(GTK_LABEL(d->title_label), TRUE);

    d->desc_label = gtk_label_new("");
    gtk_widget_set_halign(d->desc_label, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(d->desc_label), 0);
    gtk_label_set_wrap(GTK_LABEL(d->desc_label), TRUE);
    gtk_widget_set_margin_top(d->desc_label, 4);

    gtk_box_append(GTK_BOX(box), header);
    gtk_box_append(GTK_BOX(box), d->picture);
    gtk_box_append(GTK_BOX(box), d->status_label);
    gtk_box_append(GTK_BOX(box), d->retry_btn);
    gtk_box_append(GTK_BOX(box), d->seekbar);
    gtk_box_append(GTK_BOX(box), transport);
    gtk_box_append(GTK_BOX(box), d->title_label);
    gtk_box_append(GTK_BOX(box), d->desc_label);

    g_object_set_data_full(G_OBJECT(box), "isolated-data", d,
                           isolated_view_destroy);

    isolated_apply(d);

    return box;
}

void
ft_view_isolated_update(GtkWidget *view, FtApp *app)
{
    (void)app;
    IsolatedViewData *d = g_object_get_data(G_OBJECT(view), "isolated-data");
    if (!d) return;
    isolated_apply(d);
}
