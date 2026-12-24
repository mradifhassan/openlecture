/*
 * Channel header (avatar, name, subscriber count) over a paged video grid.
 * Switching channels or receiving API data patches the retained widgets and
 * reconciles the grid through an id-keyed card pool.
 */

#include <gtk/gtk.h>
#include "ui/views/channel.h"
#include "app.h"
#include "router.h"
#include "ui/widgets/video_card.h"
#include "ui/widgets/card_pool.h"
#include "ui/widgets/flow_wrap.h"
#include "ui/widgets/avatar.h"

#define CHANNEL_PAGE_SIZE 24

typedef enum {
    CHANNEL_FETCH_IDLE,
    CHANNEL_FETCH_INFLIGHT,
    CHANNEL_FETCH_FAILED,
} ChannelFetchState;

typedef struct {
    FtApp *app;
    GtkWidget *grid;
    GtkWidget *grid_wrap;
    GtkWidget *status;
    GtkWidget *more_btn;
    GtkWidget *retry_btn;
    GtkWidget *avatar;
    GtkWidget *name;
    GtkWidget *subs;

    gchar *channel_id;
    GList *videos;      /* owned deep copies (snapshot of the channel catalog) */
    guint shown;
    guint last_rev;
    ChannelFetchState fetch_state;
    gchar *fetch_error; /* owned */
    gboolean dead;
    gint refs;          /* owner + in-flight fetch callbacks */

    FtCardPool *pool;
} ChannelViewData;

typedef struct {
    ChannelViewData *view;
    gchar *channel_id;
} ChannelFetchReq;

static void channel_view_data_unref(ChannelViewData *d);

static void
channel_view_data_free(gpointer user_data)
{
    ChannelViewData *d = user_data;
    if (!d) return;
    d->dead = TRUE;
    channel_view_data_unref(d);
}

static void
channel_fetch_req_free(ChannelFetchReq *req)
{
    if (!req) return;
    g_clear_pointer(&req->channel_id, g_free);
    if (req->view)
        channel_view_data_unref(req->view);
    g_free(req);
}

static void
channel_sync(ChannelViewData *d)
{
    guint total = g_list_length(d->videos);
    if (d->shown > total)
        d->shown = total;

    GList *prefix = NULL;
    guint n = 0;
    for (GList *l = d->videos; l && n < d->shown; l = l->next, n++)
        prefix = g_list_prepend(prefix, l->data);
    prefix = g_list_reverse(prefix);

    ft_card_pool_sync(d->grid, d->pool, prefix);
    g_list_free(prefix);

    if (d->more_btn)
        gtk_widget_set_visible(d->more_btn, d->shown < total);
    if (d->status) {
        gchar *txt;
        if (total == 0) {
            if (d->fetch_state == CHANNEL_FETCH_INFLIGHT)
                txt = g_strdup("Loading videos…");
            else if (d->fetch_state == CHANNEL_FETCH_FAILED)
                txt = g_strdup("Could not load videos for this channel.");
            else
                txt = g_strdup("No videos cached for this channel yet.");
        } else {
            txt = g_strdup_printf("Showing %u of %u videos", d->shown, total);
        }
        gtk_label_set_text(GTK_LABEL(d->status), txt);
        g_free(txt);
    }
    if (d->retry_btn) {
        gboolean show = d->fetch_state == CHANNEL_FETCH_FAILED && total == 0;
        gtk_widget_set_visible(d->retry_btn, show);
        if (show && d->fetch_error && *d->fetch_error)
            gtk_widget_set_tooltip_text(d->retry_btn, d->fetch_error);
    }
}

static void
channel_apply_header(ChannelViewData *d)
{
    FtChannel *ch = NULL;
    GList *chans = ft_catalog_get_subscribed_channels();
    for (GList *l = chans; l; l = l->next) {
        FtChannel *c = l->data;
        if (g_strcmp0(c->id, d->channel_id) == 0) { ch = c; break; }
    }

    ft_avatar_apply(d->avatar,
                    ch && ch->name ? ch->name : NULL,
                    ch && ch->initials ? ch->initials : NULL);
    gtk_label_set_text(GTK_LABEL(d->name),
                       ch && ch->name ? ch->name : "Channel");
    gtk_label_set_text(GTK_LABEL(d->subs),
                       ch && ch->subscriber_count ? ch->subscriber_count : "");

    g_list_free_full(chans, (GDestroyNotify)ft_channel_free);
}

static void
channel_reload(ChannelViewData *d)
{
    FtApp *app = d->app;

    g_list_free_full(d->videos, (GDestroyNotify)ft_video_free);
    d->videos = NULL;

    FtCatalog *cat = d->channel_id
        ? g_hash_table_lookup(app->data_cache, d->channel_id) : NULL;
    if (cat) {
        for (GList *l = cat->videos; l; l = l->next)
            d->videos = g_list_append(d->videos, ft_video_copy(l->data));
    }

    guint total = g_list_length(d->videos);
    if (d->shown == 0)
        d->shown = MIN((guint)CHANNEL_PAGE_SIZE, total);
    else if (d->shown > total)
        d->shown = total;
    d->last_rev = app->data_revision;
}

static void
channel_view_data_unref(ChannelViewData *d)
{
    if (!d || --d->refs > 0)
        return;
    ft_card_pool_free(d->pool);
    g_clear_pointer(&d->channel_id, g_free);
    g_clear_pointer(&d->fetch_error, g_free);
    g_list_free_full(d->videos, (GDestroyNotify)ft_video_free);
    g_free(d);
}

static void
on_channel_fetch_done(gboolean ok, const gchar *error_message,
                      gpointer user_data)
{
    ChannelFetchReq *req = user_data;
    ChannelViewData *d = req ? req->view : NULL;
    if (d && !d->dead && g_app && d->app == g_app &&
        g_strcmp0(d->channel_id, req->channel_id) == 0) {
        d->fetch_state = ok ? CHANNEL_FETCH_IDLE : CHANNEL_FETCH_FAILED;
        g_clear_pointer(&d->fetch_error, g_free);
        if (!ok)
            d->fetch_error = g_strdup(error_message ? error_message
                                                    : "request failed");
        channel_sync(d);
    }
    channel_fetch_req_free(req);
}

static void
channel_maybe_fetch(ChannelViewData *d)
{
    if (!d->channel_id || !*d->channel_id ||
        d->fetch_state == CHANNEL_FETCH_INFLIGHT)
        return;
    if (g_list_length(d->videos) > 0) {
        if (d->fetch_state == CHANNEL_FETCH_FAILED) {
            d->fetch_state = CHANNEL_FETCH_IDLE;
            g_clear_pointer(&d->fetch_error, g_free);
        }
        return;
    }

    d->fetch_state = CHANNEL_FETCH_INFLIGHT;
    g_clear_pointer(&d->fetch_error, g_free);
    ChannelFetchReq *req = g_new0(ChannelFetchReq, 1);
    d->refs++;
    req->view = d;
    req->channel_id = g_strdup(d->channel_id);
    ft_api_fetch_channel_videos_cb(d->app, d->channel_id,
                                   on_channel_fetch_done, req);
}

static void
on_channel_retry_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    ChannelViewData *d = user_data;
    if (!d || d->dead)
        return;
    d->fetch_state = CHANNEL_FETCH_IDLE;
    g_clear_pointer(&d->fetch_error, g_free);
    channel_sync(d);
    channel_maybe_fetch(d);
    channel_sync(d);
}

static void
channel_apply(ChannelViewData *d)
{
    channel_apply_header(d);
    channel_sync(d);
}

static void
on_channel_load_more(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    ChannelViewData *d = user_data;
    d->shown += CHANNEL_PAGE_SIZE;
    channel_sync(d);
}

static void
on_channel_back_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    ft_router_go_back(user_data);
}

static void
on_channel_card_activated(FtVideoCard *card, const gchar *video_id,
                          gpointer user_data)
{
    (void)card;
    ChannelViewData *d = user_data;
    FtApp *app = d->app;

    FtCatalog *cat = d->channel_id
        ? g_hash_table_lookup(app->data_cache, d->channel_id) : NULL;
    FtVideo *found = NULL;
    if (cat) {
        for (GList *l = cat->videos; l; l = l->next) {
            FtVideo *v = l->data;
            if (g_strcmp0(v->id, video_id) == 0) { found = v; break; }
        }
    }

    FtVideo *new_video = found ? ft_video_copy(found) : NULL;

    if (!new_video) {
        /* Falls back to the global cache, which returns owned copies. */
        GList *all = ft_app_get_all_cached_videos(app);
        for (GList *l = all; l; l = l->next) {
            FtVideo *v = l->data;
            if (g_strcmp0(v->id, video_id) == 0) { new_video = ft_video_copy(v); break; }
        }
        g_list_free_full(all, (GDestroyNotify)ft_video_free);
    }

    if (!new_video) {
        new_video = ft_video_new();
        new_video->id = g_strdup(video_id);
        new_video->title = g_strdup("Video");
        new_video->channel_name = g_strdup("YouTube Channel");
    }

    ft_app_set_watch_video(app, new_video);
    ft_app_clear_selected_playlist(app);

    app->active_view = FT_VIEW_WATCH;
    ft_app_render(app);
    ft_router_sync_hash(app);
}

GtkWidget *
ft_view_channel_new(FtApp *app, FtChannel *channel)
{
    (void)channel;  /* resolved via app->selected_channel_id */

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(box, TRUE);
    gtk_widget_set_vexpand(box, TRUE);
    gtk_widget_set_margin_start(box, 12);
    gtk_widget_set_margin_end(box, 12);
    gtk_widget_set_margin_top(box, 8);

    ChannelViewData *d = g_new0(ChannelViewData, 1);
    d->refs = 1;
    d->app = app;
    d->channel_id = g_strdup(app->selected_channel_id ? app->selected_channel_id : "");
    d->last_rev = G_MAXUINT;

    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_hexpand(header, TRUE);
    gtk_widget_set_margin_top(header, 6);
    gtk_widget_set_margin_start(header, 6);
    gtk_widget_set_margin_end(header, 6);

    GtkWidget *back = gtk_button_new_with_label("Back");
    gtk_box_append(GTK_BOX(header), back);
    g_signal_connect(back, "clicked", G_CALLBACK(on_channel_back_clicked), app);

    d->avatar = gtk_label_new("CH");
    gtk_widget_set_size_request(d->avatar, 36, 36);
    gtk_widget_set_halign(d->avatar, GTK_ALIGN_START);
    gtk_widget_set_valign(d->avatar, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(d->avatar, "ft-card-avatar");
    gtk_widget_add_css_class(d->avatar, "ft-avatar");
    gtk_box_append(GTK_BOX(header), d->avatar);

    GtkWidget *info = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    d->name = gtk_label_new("Channel");
    gtk_widget_set_halign(d->name, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(d->name), 0);
    gtk_label_set_ellipsize(GTK_LABEL(d->name), PANGO_ELLIPSIZE_END);
    d->subs = gtk_label_new("");
    gtk_widget_set_halign(d->subs, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(d->subs), 0);
    gtk_widget_set_opacity(d->subs, 0.7);
    gtk_box_append(GTK_BOX(info), d->name);
    gtk_box_append(GTK_BOX(info), d->subs);
    gtk_box_append(GTK_BOX(header), info);

    d->grid = gtk_flow_box_new();
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(d->grid), 5);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(d->grid), 1);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(d->grid), 24);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(d->grid), 18);
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(d->grid), GTK_SELECTION_NONE);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(d->grid), TRUE);
    gtk_widget_set_hexpand(d->grid, TRUE);
    gtk_widget_set_valign(d->grid, GTK_ALIGN_START);
    gtk_widget_set_vexpand(d->grid, TRUE);

    d->grid_wrap = ft_flow_wrap_new(d->grid);

    GtkWidget *scrolled = gtk_scrolled_window_new();
    gtk_widget_set_hexpand(scrolled, TRUE);
    gtk_widget_set_vexpand(scrolled, TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scrolled), d->grid_wrap);

    d->status = gtk_label_new(NULL);
    gtk_widget_set_halign(d->status, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(d->status), 0);
    gtk_widget_add_css_class(d->status, "dim-label");

    d->more_btn = gtk_button_new_with_label("Load more");
    gtk_widget_set_halign(d->more_btn, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_top(d->more_btn, 12);
    gtk_widget_set_margin_bottom(d->more_btn, 12);
    g_signal_connect(d->more_btn, "clicked",
                     G_CALLBACK(on_channel_load_more), d);

    d->retry_btn = gtk_button_new_with_label("Retry");
    gtk_widget_set_halign(d->retry_btn, GTK_ALIGN_START);
    gtk_widget_set_margin_top(d->retry_btn, 4);
    gtk_widget_set_visible(d->retry_btn, FALSE);
    g_signal_connect(d->retry_btn, "clicked",
                     G_CALLBACK(on_channel_retry_clicked), d);

    gtk_box_append(GTK_BOX(box), header);
    gtk_box_append(GTK_BOX(box), d->status);
    gtk_box_append(GTK_BOX(box), d->retry_btn);
    gtk_box_append(GTK_BOX(box), scrolled);
    gtk_box_append(GTK_BOX(box), d->more_btn);

    d->pool = ft_video_card_pool_new(G_CALLBACK(on_channel_card_activated), d);

    g_object_set_data_full(G_OBJECT(box), "channel-data", d,
                           channel_view_data_free);

    channel_reload(d);
    channel_apply(d);
    channel_maybe_fetch(d);

    return box;
}

void
ft_view_channel_update(GtkWidget *view, FtApp *app)
{
    ChannelViewData *d = g_object_get_data(G_OBJECT(view), "channel-data");
    if (!d) return;

    const gchar *want = app->selected_channel_id ? app->selected_channel_id : "";
    gboolean channel_changed = g_strcmp0(d->channel_id, want) != 0;
    gboolean data_changed = d->last_rev != app->data_revision;

    if (!channel_changed && !data_changed)
        return;

    if (channel_changed) {
        g_free(d->channel_id);
        d->channel_id = g_strdup(want);
        d->shown = 0;
        d->fetch_state = CHANNEL_FETCH_IDLE;
        g_clear_pointer(&d->fetch_error, g_free);
    }

    channel_reload(d);
    channel_apply(d);
    channel_maybe_fetch(d);
}
