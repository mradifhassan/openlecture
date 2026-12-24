/*
 * Playlist detail: header plus a grid of video cards.  The view owns a deep
 * copy of the playlist, so freeing app->selected_playlist elsewhere cannot
 * leave a dangling pointer.  Cards are pooled by video id.
 */

#include <gtk/gtk.h>
#include "ui/views/playlist.h"
#include "app.h"
#include "router.h"
#include "ui/widgets/video_card.h"
#include "ui/widgets/card_pool.h"
#include "ui/widgets/flow_wrap.h"

typedef struct {
    FtApp *app;
    FtPlaylist *playlist;   /* owned copy of the playlist being shown */
    GtkWidget *title;
    GtkWidget *count;
    GtkWidget *save_btn;
    GtkWidget *delete_btn;
    GtkWidget *grid;
    GtkWidget *grid_wrap;
    FtCardPool *pool;
} PlaylistViewData;

static void playlist_sync(PlaylistViewData *d);

static void
playlist_view_data_free(gpointer user_data)
{
    PlaylistViewData *d = user_data;
    if (!d) return;
    ft_card_pool_free(d->pool);
    g_clear_pointer(&d->playlist, ft_playlist_free);
    g_free(d);
}

static void
on_playlist_card_activated(FtVideoCard *card, const gchar *video_id,
                           gpointer user_data)
{
    (void)card;
    PlaylistViewData *d = user_data;
    FtApp *app = d->app;
    if (!d->playlist) return;

    FtVideo *found = NULL;
    for (GList *l = d->playlist->videos; l; l = l->next) {
        FtVideo *v = l->data;
        if (g_strcmp0(v->id, video_id) == 0) { found = v; break; }
    }

    FtVideo *new_video = found ? ft_video_copy(found) : NULL;
    if (!new_video) {
        new_video = ft_video_new();
        new_video->id = g_strdup(video_id);
        new_video->title = g_strdup("Video");
        new_video->channel_name = g_strdup("YouTube Channel");
    }

    ft_app_set_watch_video(app, new_video);
    /* Kept for autoplay; the app owns its own copy. */
    ft_app_set_selected_playlist(app, ft_playlist_copy(d->playlist));

    app->active_view = FT_VIEW_WATCH;
    ft_app_render(app);
    ft_router_sync_hash(app);
}

static void
on_playlist_back_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    ft_router_go_back(user_data);
}

static void
on_playlist_save_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    PlaylistViewData *d = user_data;
    if (!d->playlist || !d->playlist->id)
        return;
    if (ft_app_save_user_playlist(d->app, d->playlist))
        playlist_sync(d);
}

static void
on_playlist_delete_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    PlaylistViewData *d = user_data;
    if (!d->playlist || !d->playlist->id)
        return;
    if (!ft_app_delete_user_playlist(d->app, d->playlist->id))
        return;

    ft_app_clear_selected_playlist(d->app);
    d->app->active_view = FT_VIEW_LIBRARY;
    ft_app_render(d->app);
    ft_router_sync_hash(d->app);
}

static void
playlist_sync(PlaylistViewData *d)
{
    FtPlaylist *p = d->playlist;

    gtk_label_set_text(GTK_LABEL(d->title),
                       p && p->title ? p->title : "Playlist");

    guint count = p ? (p->video_count ? p->video_count
                                      : g_list_length(p->videos)) : 0;
    gchar *count_text = count ? g_strdup_printf("%u videos", count) : g_strdup("");
    gtk_label_set_text(GTK_LABEL(d->count), count_text);
    g_free(count_text);

    if (d->delete_btn) {
        gboolean user_pl = p && p->id &&
            ft_app_is_user_playlist(d->app, p->id);
        gtk_widget_set_visible(d->delete_btn, user_pl);
        if (d->save_btn)
            gtk_widget_set_visible(d->save_btn, p && p->id && !user_pl);
    }

    ft_card_pool_sync(d->grid, d->pool, p ? p->videos : NULL);
}

/* Adopts app->selected_playlist when it changed; TRUE on change. */
static gboolean
playlist_adopt(PlaylistViewData *d)
{
    FtPlaylist *sel = d->app->selected_playlist;

    if (!sel) {
        if (!d->playlist) return FALSE;
        g_clear_pointer(&d->playlist, ft_playlist_free);
        return TRUE;
    }

    if (d->playlist && g_strcmp0(d->playlist->id, sel->id) == 0)
        return FALSE;

    g_clear_pointer(&d->playlist, ft_playlist_free);
    d->playlist = ft_playlist_copy(sel);
    return TRUE;
}

GtkWidget *
ft_view_playlist_new(FtApp *app, FtPlaylist *playlist)
{
    (void)playlist;   /* adopt app->selected_playlist */

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(box, TRUE);
    gtk_widget_set_vexpand(box, TRUE);
    gtk_widget_set_margin_start(box, 12);
    gtk_widget_set_margin_end(box, 12);
    gtk_widget_set_margin_top(box, 8);

    PlaylistViewData *d = g_new0(PlaylistViewData, 1);
    d->app = app;

    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_hexpand(header, TRUE);
    gtk_widget_set_margin_top(header, 6);
    gtk_widget_set_margin_start(header, 6);
    gtk_widget_set_margin_end(header, 6);

    GtkWidget *back = gtk_button_new_with_label("Back");
    gtk_box_append(GTK_BOX(header), back);
    g_signal_connect(back, "clicked", G_CALLBACK(on_playlist_back_clicked), app);

    d->title = gtk_label_new("Playlist");
    gtk_widget_set_halign(d->title, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(d->title), 0);
    gtk_label_set_ellipsize(GTK_LABEL(d->title), PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(d->title, TRUE);
    gtk_widget_add_css_class(d->title, "heading");
    gtk_box_append(GTK_BOX(header), d->title);

    d->count = gtk_label_new("");
    gtk_widget_set_halign(d->count, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(d->count), 0);
    gtk_widget_set_opacity(d->count, 0.7);
    gtk_box_append(GTK_BOX(header), d->count);

    d->save_btn = gtk_button_new_with_label("Save playlist");
    gtk_widget_set_halign(d->save_btn, GTK_ALIGN_END);
    gtk_widget_set_visible(d->save_btn, FALSE);
    g_signal_connect(d->save_btn, "clicked",
                     G_CALLBACK(on_playlist_save_clicked), d);
    gtk_box_append(GTK_BOX(header), d->save_btn);

    d->delete_btn = gtk_button_new_with_label("Delete playlist");
    gtk_widget_set_halign(d->delete_btn, GTK_ALIGN_END);
    gtk_widget_set_visible(d->delete_btn, FALSE);
    g_signal_connect(d->delete_btn, "clicked",
                     G_CALLBACK(on_playlist_delete_clicked), d);
    gtk_box_append(GTK_BOX(header), d->delete_btn);

    d->grid = gtk_flow_box_new();
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(d->grid), 5);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(d->grid), 1);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(d->grid), 24);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(d->grid), 18);
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(d->grid),
                                    GTK_SELECTION_NONE);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(d->grid), TRUE);
    gtk_widget_set_hexpand(d->grid, TRUE);
    gtk_widget_set_valign(d->grid, GTK_ALIGN_START);
    gtk_widget_set_margin_start(d->grid, 4);
    gtk_widget_set_margin_end(d->grid, 4);
    gtk_widget_set_margin_top(d->grid, 8);

    d->grid_wrap = ft_flow_wrap_new(d->grid);

    GtkWidget *scrolled = gtk_scrolled_window_new();
    gtk_widget_set_hexpand(scrolled, TRUE);
    gtk_widget_set_vexpand(scrolled, TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scrolled), d->grid_wrap);

    gtk_box_append(GTK_BOX(box), header);
    gtk_box_append(GTK_BOX(box), scrolled);

    d->pool = ft_video_card_pool_new(
        G_CALLBACK(on_playlist_card_activated), d);

    g_object_set_data_full(G_OBJECT(box), "playlist-data", d,
                           playlist_view_data_free);

    playlist_adopt(d);
    playlist_sync(d);

    return box;
}

void
ft_view_playlist_update(GtkWidget *view, FtApp *app)
{
    PlaylistViewData *d = g_object_get_data(G_OBJECT(view), "playlist-data");
    if (!d) return;
    if (!playlist_adopt(d))
        return;
    playlist_sync(d);
}
