/*
 * "Saved Playlists": every cached playlist across subscribed channels, pooled
 * by playlist id and patched when the catalog revision changes.
 */

#include <gtk/gtk.h>
#include "ui/views/library.h"
#include "app.h"
#include "router.h"
#include "ui/widgets/card_pool.h"
#include "ui/widgets/video_card.h"
#include "ui/widgets/flow_wrap.h"

typedef struct {
    FtApp *app;
    GtkWidget *view;
    GtkWidget *title;
    GtkWidget *history_title;
    GtkWidget *history_clear;
    GtkWidget *history_grid;
    GtkWidget *history_wrap;
    GtkWidget *history_empty;
    GtkWidget *playlists_title;
    GtkWidget *grid;
    GtkWidget *grid_wrap;
    GtkWidget *empty;
    GList *playlists;   /* owned deep copies */
    GList *cards;       /* owned synthetic FtVideo* for FtVideoCard */
    GList *history_items;  /* owned FtHistoryItem* */
    GList *history_cards;  /* owned synthetic FtVideo* for FtVideoCard */
    guint last_rev;
    guint last_history_rev;
    FtCardPool *pool;
    FtCardPool *history_pool;
} LibraryViewData;

static void
library_view_data_free(gpointer user_data)
{
    LibraryViewData *d = user_data;
    if (!d) return;
    ft_card_pool_free(d->pool);
    ft_card_pool_free(d->history_pool);
    g_list_free_full(d->cards, (GDestroyNotify)ft_video_free);
    g_list_free_full(d->playlists, (GDestroyNotify)ft_playlist_free);
    g_list_free_full(d->history_cards, (GDestroyNotify)ft_video_free);
    g_list_free_full(d->history_items, (GDestroyNotify)ft_history_item_free);
    g_free(d);
}

static void
on_library_back_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    ft_router_go_back(user_data);
}

static gchar *
history_format_duration(gdouble seconds)
{
    gint total = (gint)seconds;
    if (total < 0)
        total = 0;
    gint h = total / 3600;
    gint m = (total % 3600) / 60;
    gint s = total % 60;
    if (h > 0)
        return g_strdup_printf("%d:%02d:%02d", h, m, s);
    return g_strdup_printf("%d:%02d", m, s);
}

static FtVideo *
history_item_to_video(const FtHistoryItem *item)
{
    if (!item || !item->video_id)
        return NULL;

    FtVideo *v = ft_video_new();
    v->id = g_strdup(item->video_id);
    v->title = g_strdup(item->title && *item->title
                            ? item->title : "Video");
    v->thumbnail = g_strdup(item->thumbnail);
    v->channel_id = g_strdup(item->channel_id);
    v->channel_name = g_strdup(item->channel_name &&
                               *item->channel_name
                                   ? item->channel_name
                                   : "YouTube Channel");

    if (item->duration > 0) {
        v->duration = history_format_duration(item->duration);
        if (item->position > 0) {
            gdouble pct = item->position * 100.0 / item->duration;
            if (pct >= 95.0) {
                g_free(v->duration);
                v->duration = g_strdup("Watched");
            } else if (pct >= 1.0) {
                g_free(v->duration);
                v->duration = g_strdup_printf("%d%%", (gint)pct);
            }
        }
    }
    return v;
}

static void
on_history_card_activated(FtVideoCard *card, const gchar *video_id,
                          gpointer user_data)
{
    (void)card;
    LibraryViewData *d = user_data;
    if (!video_id)
        return;

    FtVideo *video = ft_app_lookup_video_copy(d->app, video_id);
    if (!video) {
        for (GList *l = d->history_items; l; l = l->next) {
            FtHistoryItem *item = l->data;
            if (g_strcmp0(item->video_id, video_id) == 0) {
                video = history_item_to_video(item);
                if (video) {
                    g_free(video->duration);
                    video->duration = item->duration > 0
                        ? history_format_duration(item->duration) : NULL;
                }
                break;
            }
        }
    }
    if (!video)
        return;

    ft_app_set_watch_video(d->app, video);
    ft_app_clear_selected_playlist(d->app);
    d->app->active_view = FT_VIEW_WATCH;
    ft_app_render(d->app);
    ft_router_sync_hash(d->app);
}

static void
library_load_history(LibraryViewData *d)
{
    g_list_free_full(d->history_cards, (GDestroyNotify)ft_video_free);
    d->history_cards = NULL;
    g_list_free_full(d->history_items, (GDestroyNotify)ft_history_item_free);
    d->history_items = NULL;

    gchar *path = ft_storage_default_path();
    FtStorage storage;
    if (ft_storage_open(path, &storage)) {
        d->history_items = ft_storage_load_history(&storage);
        ft_storage_close(&storage);
    }
    g_free(path);

    for (GList *l = d->history_items; l; l = l->next) {
        FtHistoryItem *item = l->data;
        /* A row is created when playback starts; only show videos that
         * actually have progress worth resuming. */
        if (item->position < 1.0)
            continue;
        FtVideo *v = history_item_to_video(item);
        if (v)
            d->history_cards = g_list_append(d->history_cards, v);
    }
    d->last_history_rev = d->app->history_revision;
}

static void
on_library_card_activated(FtVideoCard *card, const gchar *playlist_id,
                          gpointer user_data)
{
    (void)card;
    LibraryViewData *d = user_data;
    FtApp *app = d->app;
    if (!playlist_id) return;

    FtPlaylist *copy = NULL;
    for (GList *l = d->playlists; l; l = l->next) {
        FtPlaylist *p = l->data;
        if (g_strcmp0(p->id, playlist_id) == 0) {
            copy = ft_playlist_copy(p);
            break;
        }
    }
    if (!copy) return;

    ft_app_set_selected_playlist(app, copy);
    ft_app_set_watch_video(app, NULL);
    app->active_view = FT_VIEW_PLAYLIST_DETAIL;
    ft_app_render(app);
    ft_router_sync_hash(app);
}

static gboolean
contains_bengali(const gchar *text)
{
    if (!text)
        return FALSE;
    for (const gchar *p = text; *p; p = g_utf8_next_char(p)) {
        gunichar ch = g_utf8_get_char(p);
        if (ch >= 0x0980 && ch <= 0x09FF)
            return TRUE;
    }
    return FALSE;
}

static gboolean
name_matches_any(const gchar *name, const gchar * const *choices)
{
    if (!name)
        return FALSE;
    for (guint i = 0; choices[i]; i++)
        if (g_strcmp0(name, choices[i]) == 0)
            return TRUE;
    return FALSE;
}

/* 0 = Bangla/local, 1 = neutral, 2 = English.  Known English channels are
 * checked first so a stray Bengali character in a title cannot promote them. */
static gint
playlist_sort_rank(const FtPlaylist *p)
{
    static const gchar * const english[] = {
        "Khan Academy", "MIT OCW", "The Organic Chemistry Tutor", NULL
    };
    static const gchar * const local[] = {
        "OnnoRokom Pathshala", "আলকেমি (Alchemy)", "Logical Beliefs",
        "One Hour Classroom",
        "Bangladesh Olympiad on Astronomy and Astrophysics", NULL
    };

    if (name_matches_any(p->channel_name, english))
        return 2;

    if (contains_bengali(p->channel_name) || contains_bengali(p->title))
        return 0;
    if (name_matches_any(p->channel_name, local))
        return 0;

    for (GList *l = p->videos; l; l = l->next) {
        FtVideo *v = l->data;
        if (v && (contains_bengali(v->title) ||
                  contains_bengali(v->channel_name) ||
                  contains_bengali(v->description)))
            return 0;
    }
    return 1;
}

static gint
playlist_sort_cmp(gconstpointer a, gconstpointer b, gpointer user_data)
{
    (void)user_data;
    const FtPlaylist *pa = a;
    const FtPlaylist *pb = b;
    gint ra = playlist_sort_rank(pa);
    gint rb = playlist_sort_rank(pb);
    if (ra != rb)
        return ra < rb ? -1 : 1;

    gint by_channel = g_utf8_collate(
        pa->channel_name ? pa->channel_name : "",
        pb->channel_name ? pb->channel_name : "");
    if (by_channel != 0)
        return by_channel;
    return g_utf8_collate(pa->title ? pa->title : "",
                          pb->title ? pb->title : "");
}

static void
library_reload(LibraryViewData *d)
{
    library_load_history(d);

    g_list_free_full(d->cards, (GDestroyNotify)ft_video_free);
    d->cards = NULL;
    g_list_free_full(d->playlists, (GDestroyNotify)ft_playlist_free);
    d->playlists = ft_app_get_all_cached_playlists(d->app);
    d->playlists = g_list_sort_with_data(d->playlists,
                                         playlist_sort_cmp, NULL);

    /* Playlists render through the same 16:9 cards as videos. */
    for (GList *l = d->playlists; l; l = l->next)
        d->cards = g_list_append(d->cards,
            ft_video_card_item_from_playlist(l->data));

    d->last_rev = d->app->data_revision;
}

static void
library_sync(LibraryViewData *d)
{
    guint count = g_list_length(d->playlists);
    guint history_count = g_list_length(d->history_cards);

    gtk_label_set_text(GTK_LABEL(d->title), "Library");
    if (d->playlists_title) {
        gchar *heading_text = g_strdup_printf("Saved Playlists (%u)", count);
        gtk_label_set_text(GTK_LABEL(d->playlists_title), heading_text);
        g_free(heading_text);
    }

    if (d->history_title)
        gtk_label_set_text(GTK_LABEL(d->history_title), "Continue Watching");
    if (d->history_clear)
        gtk_widget_set_visible(d->history_clear, history_count > 0);
    if (d->history_grid)
        ft_card_pool_sync(d->history_grid, d->history_pool, d->history_cards);
    if (d->history_empty)
        gtk_widget_set_visible(d->history_empty, history_count == 0);

    ft_card_pool_sync(d->grid, d->pool, d->cards);
    gtk_widget_set_visible(d->empty, count == 0);
}

static void
on_history_remove_requested(FtVideoCard *card, const gchar *video_id,
                            gpointer user_data)
{
    (void)card;
    LibraryViewData *d = user_data;
    if (!video_id || !*video_id)
        return;

    gchar *path = ft_storage_default_path();
    FtStorage storage;
    if (ft_storage_open(path, &storage)) {
        if (ft_storage_remove_history(&storage, video_id))
            d->app->history_revision++;
        ft_storage_close(&storage);
    }
    g_free(path);

    library_load_history(d);
    library_sync(d);
}

static void
on_clear_history_finished(GObject *source, GAsyncResult *result,
                          gpointer user_data)
{
    GtkWidget *view = user_data;
    GError *error = NULL;
    gint choice = gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(source),
                                                 result, &error);
    if (error) {
        g_warning("clear-history dialog failed: %s", error->message);
        g_clear_error(&error);
    }

    if (choice == 1) {
        LibraryViewData *d = g_object_get_data(G_OBJECT(view), "library-data");
        if (d && g_app && d->app == g_app) {
            gchar *path = ft_storage_default_path();
            FtStorage storage;
            if (ft_storage_open(path, &storage)) {
                ft_storage_clear_history(&storage);
                ft_storage_close(&storage);
            }
            g_free(path);
            d->app->history_revision++;
            library_load_history(d);
            library_sync(d);
        }
    }

    /* Both refs were taken in on_clear_history_clicked(). */
    g_object_unref(source);
    g_object_unref(view);
}

static void
on_clear_history_clicked(GtkButton *button, gpointer user_data)
{
    LibraryViewData *d = user_data;
    GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(button));
    if (!GTK_IS_WINDOW(root))
        return;

    GtkAlertDialog *dialog = gtk_alert_dialog_new("Clear Continue Watching?");
    gtk_alert_dialog_set_detail(
        dialog,
        "This removes every saved resume position. Your playlists are not "
        "affected.");
    const gchar *buttons[] = { "Cancel", "Clear history", NULL };
    gtk_alert_dialog_set_buttons(dialog, buttons);
    gtk_alert_dialog_set_cancel_button(dialog, 0);
    gtk_alert_dialog_set_default_button(dialog, 0);

    g_object_ref(dialog);
    g_object_ref(d->view);
    gtk_alert_dialog_choose(dialog, GTK_WINDOW(root), NULL,
                            on_clear_history_finished, d->view);
    g_object_unref(dialog);
}

static GtkWidget *
library_flow_box_new(void)
{
    GtkWidget *grid = gtk_flow_box_new();
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(grid), 5);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(grid), 1);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(grid), 24);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(grid), 18);
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(grid), GTK_SELECTION_NONE);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(grid), TRUE);
    gtk_widget_set_hexpand(grid, TRUE);
    gtk_widget_set_valign(grid, GTK_ALIGN_START);
    gtk_widget_set_margin_top(grid, 10);
    return grid;
}

static GtkWidget *
library_section_title(const gchar *text)
{
    GtkWidget *label = gtk_label_new(text);
    gtk_widget_set_halign(label, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_widget_add_css_class(label, "heading");
    gtk_widget_set_margin_top(label, 6);
    return label;
}

GtkWidget *
ft_view_library_new(FtApp *app)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(box, TRUE);
    gtk_widget_set_vexpand(box, TRUE);
    gtk_widget_set_margin_start(box, 12);
    gtk_widget_set_margin_end(box, 12);
    gtk_widget_set_margin_top(box, 8);

    LibraryViewData *d = g_new0(LibraryViewData, 1);
    d->app = app;
    d->view = box;
    d->last_rev = G_MAXUINT;

    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_hexpand(header, TRUE);

    GtkWidget *back = gtk_button_new_with_label("Back");
    gtk_box_append(GTK_BOX(header), back);
    g_signal_connect(back, "clicked", G_CALLBACK(on_library_back_clicked), app);

    d->title = gtk_label_new("Library");
    gtk_widget_set_halign(d->title, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(d->title), 0);
    gtk_widget_set_hexpand(d->title, TRUE);
    gtk_widget_add_css_class(d->title, "heading");
    gtk_box_append(GTK_BOX(header), d->title);

    gtk_box_append(GTK_BOX(box), header);

    GtkWidget *content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(content, TRUE);

    GtkWidget *history_header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_hexpand(history_header, TRUE);
    d->history_title = library_section_title("Continue Watching");
    gtk_widget_set_hexpand(d->history_title, TRUE);
    gtk_box_append(GTK_BOX(history_header), d->history_title);

    d->history_clear = gtk_button_new_with_label("Clear history");
    gtk_widget_set_name(d->history_clear, "library-clear-history");
    gtk_widget_add_css_class(d->history_clear, "flat");
    gtk_widget_set_valign(d->history_clear, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(d->history_clear,
                               "Remove all videos from Continue Watching");
    gtk_widget_set_visible(d->history_clear, FALSE);
    g_signal_connect(d->history_clear, "clicked",
                     G_CALLBACK(on_clear_history_clicked), d);
    gtk_box_append(GTK_BOX(history_header), d->history_clear);
    gtk_box_append(GTK_BOX(content), history_header);

    d->history_grid = library_flow_box_new();
    gtk_widget_set_name(d->history_grid, "library-history-grid");
    d->history_wrap = ft_flow_wrap_new(d->history_grid);
    gtk_box_append(GTK_BOX(content), d->history_wrap);

    d->history_empty = gtk_label_new("Videos you watch will appear here.");
    gtk_widget_set_halign(d->history_empty, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(d->history_empty), 0);
    gtk_widget_set_margin_top(d->history_empty, 8);
    gtk_widget_add_css_class(d->history_empty, "dim-label");
    gtk_box_append(GTK_BOX(content), d->history_empty);

    d->playlists_title = library_section_title("Saved Playlists");
    gtk_widget_set_margin_top(d->playlists_title, 26);
    gtk_box_append(GTK_BOX(content), d->playlists_title);

    d->grid = library_flow_box_new();
    gtk_widget_set_name(d->grid, "library-playlists-grid");
    d->grid_wrap = ft_flow_wrap_new(d->grid);
    gtk_box_append(GTK_BOX(content), d->grid_wrap);

    d->empty = gtk_label_new("No saved playlists yet.");
    gtk_widget_set_halign(d->empty, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(d->empty), 0);
    gtk_widget_set_margin_top(d->empty, 16);
    gtk_widget_add_css_class(d->empty, "dim-label");
    gtk_box_append(GTK_BOX(content), d->empty);

    GtkWidget *scrolled = gtk_scrolled_window_new();
    gtk_widget_set_hexpand(scrolled, TRUE);
    gtk_widget_set_vexpand(scrolled, TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scrolled), content);
    gtk_box_append(GTK_BOX(box), scrolled);

    d->pool = ft_video_card_pool_new(
        G_CALLBACK(on_library_card_activated), d);
    d->history_pool = ft_video_card_pool_new_removable(
        G_CALLBACK(on_history_card_activated),
        G_CALLBACK(on_history_remove_requested), d);

    g_object_set_data_full(G_OBJECT(box), "library-data", d,
                           library_view_data_free);

    library_reload(d);
    library_sync(d);

    return box;
}

void
ft_view_library_update(GtkWidget *view, FtApp *app)
{
    LibraryViewData *d = g_object_get_data(G_OBJECT(view), "library-data");
    if (!d) return;
    if (d->last_rev == app->data_revision &&
        d->last_history_rev == app->history_revision)
        return;

    library_reload(d);
    library_sync(d);
}
