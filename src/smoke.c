/*
 * Scripted test harnesses, enabled through environment variables.  They drive
 * the same state transitions as the real UI (ft_app_render(), ft_app_refresh(),
 * and real signals on the watch page) and assert that in-view changes neither
 * call ft_app_render_body() nor replace the page widget.
 */

#include <gtk/gtk.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "smoke.h"
#include "app.h"
#include "player.h"
#include "api.h"
#include "storage.h"
#include "router.h"
#include "stream_formats.h"
#include "ui/widgets/seekbar.h"
#include "ui/widgets/video_card.h"
#include "ui/widgets/avatar.h"
#include "ui/widgets/thumb_async.h"
#include "ui/views/watch.h"

static guint smoke_seek_emissions;
static gdouble smoke_last_seek_seconds;

static void
smoke_count_seek(FtSeekbar *bar, gdouble seconds, gpointer user_data)
{
    (void)bar; (void)user_data;
    smoke_seek_emissions++;
    smoke_last_seek_seconds = seconds;
}

typedef struct {
    FtApp *app;
    guint step;
    guint checks;
    guint failures;

    GtkWidget *home_page;
    GtkWidget *search_page;
    GtkWidget *channel_page;
    GtkWidget *library_page;
    GtkWidget *playlist_page;
    GtkWidget *watch_page;
    GtkWidget *isolated_page;

    GtkWidget *home_grid;
    guint home_children_before;

    gchar *channel_id;
    gchar *playlist_video_a;
    gchar *playlist_video_b;
    gchar *isolated_id;

    guint queue_rows_before;
    guint scroll_wait;
    gint desc_lines_before;
} Smoke;

static GtkWidget *
find_by_type(GtkWidget *root, GType type)
{
    if (!root)
        return NULL;
    if (G_TYPE_CHECK_INSTANCE_TYPE(root, type))
        return root;
    for (GtkWidget *c = gtk_widget_get_first_child(root); c;
         c = gtk_widget_get_next_sibling(c)) {
        GtkWidget *found = find_by_type(c, type);
        if (found)
            return found;
    }
    return NULL;
}

static GtkWidget *
find_by_name(GtkWidget *root, const gchar *name)
{
    if (!root)
        return NULL;
    if (g_strcmp0(gtk_widget_get_name(root), name) == 0)
        return root;
    for (GtkWidget *c = gtk_widget_get_first_child(root); c;
         c = gtk_widget_get_next_sibling(c)) {
        GtkWidget *found = find_by_name(c, name);
        if (found)
            return found;
    }
    return NULL;
}

static GtkWidget *
find_by_css(GtkWidget *root, const gchar *css_class)
{
    if (!root)
        return NULL;
    if (gtk_widget_has_css_class(root, css_class))
        return root;
    for (GtkWidget *c = gtk_widget_get_first_child(root); c;
         c = gtk_widget_get_next_sibling(c)) {
        GtkWidget *found = find_by_css(c, css_class);
        if (found)
            return found;
    }
    return NULL;
}

static guint
count_css(GtkWidget *root, const gchar *css_class)
{
    if (!root)
        return 0;

    guint n = gtk_widget_has_css_class(root, css_class) ? 1 : 0;
    for (GtkWidget *c = gtk_widget_get_first_child(root); c;
         c = gtk_widget_get_next_sibling(c))
        n += count_css(c, css_class);
    return n;
}

static guint
count_by_type(GtkWidget *root, GType type)
{
    if (!root)
        return 0;

    guint n = G_TYPE_CHECK_INSTANCE_TYPE(root, type) ? 1 : 0;
    for (GtkWidget *c = gtk_widget_get_first_child(root); c;
         c = gtk_widget_get_next_sibling(c))
        n += count_by_type(c, type);
    return n;
}

static guint
count_children(GtkWidget *root)
{
    guint n = 0;
    for (GtkWidget *c = root ? gtk_widget_get_first_child(root) : NULL; c;
         c = gtk_widget_get_next_sibling(c))
        n++;
    return n;
}

/* First GtkEventControllerMotion attached to a widget (the watch page puts one
 * on the player overlay and one on the floating control bar). */
static GtkEventControllerMotion *
find_motion_controller(GtkWidget *widget)
{
    if (!widget)
        return NULL;
    GListModel *controllers = gtk_widget_observe_controllers(widget);
    guint n = g_list_model_get_n_items(controllers);
    GtkEventControllerMotion *motion = NULL;
    for (guint i = 0; i < n; i++) {
        GObject *o = g_list_model_get_item(controllers, i);
        if (GTK_IS_EVENT_CONTROLLER_MOTION(o)) {
            motion = GTK_EVENT_CONTROLLER_MOTION(o);
            g_object_unref(o);
            break;
        }
        g_object_unref(o);
    }
    g_object_unref(controllers);
    return motion;
}

static GtkWidget *
find_button_label(GtkWidget *root, const gchar *label)
{
    if (!root)
        return NULL;
    if (GTK_IS_BUTTON(root) &&
        g_strcmp0(gtk_button_get_label(GTK_BUTTON(root)), label) == 0)
        return root;
    for (GtkWidget *c = gtk_widget_get_first_child(root); c;
         c = gtk_widget_get_next_sibling(c)) {
        GtkWidget *found = find_button_label(c, label);
        if (found)
            return found;
    }
    return NULL;
}

/* Depth-first collection of widgets carrying a CSS class.  List/grid children
 * are siblings, so the array preserves their visual order. */
static void
collect_css(GtkWidget *root, const gchar *css_class, GPtrArray *out)
{
    if (!root)
        return;
    if (gtk_widget_has_css_class(root, css_class))
        g_ptr_array_add(out, root);
    for (GtkWidget *c = gtk_widget_get_first_child(root); c;
         c = gtk_widget_get_next_sibling(c))
        collect_css(c, css_class, out);
}

/* Depth-first collection of widgets of a given type. */
static void
collect_by_type(GtkWidget *root, GType type, GPtrArray *out)
{
    if (!root)
        return;
    if (G_TYPE_CHECK_INSTANCE_TYPE(root, type))
        g_ptr_array_add(out, root);
    for (GtkWidget *c = gtk_widget_get_first_child(root); c;
         c = gtk_widget_get_next_sibling(c))
        collect_by_type(c, type, out);
}

static gint
child_index(GtkWidget *parent, GtkWidget *child)
{
    gint i = 0;
    for (GtkWidget *c = parent ? gtk_widget_get_first_child(parent) : NULL; c;
         c = gtk_widget_get_next_sibling(c), i++)
        if (c == child)
            return i;
    return -1;
}

static GtkWidget *
find_first_label(GtkWidget *root)
{
    if (!root)
        return NULL;
    if (GTK_IS_LABEL(root))
        return root;
    for (GtkWidget *c = gtk_widget_get_first_child(root); c;
         c = gtk_widget_get_next_sibling(c)) {
        GtkWidget *found = find_first_label(c);
        if (found)
            return found;
    }
    return NULL;
}

/* Number of cards FlowBox placed on its first row; guards against a 960 px
 * thumbnail texture inflating every child's natural width. */
static guint
flow_first_row_count(GtkWidget *flow)
{
    if (!flow || !GTK_IS_FLOW_BOX(flow))
        return 0;

    GtkWidget *first = GTK_WIDGET(
        gtk_flow_box_get_child_at_index(GTK_FLOW_BOX(flow), 0));
    if (!first)
        return 0;

    graphene_rect_t first_bounds;
    if (!gtk_widget_compute_bounds(first, flow, &first_bounds))
        return 0;

    guint count = 0;
    for (guint i = 0;; i++) {
        GtkWidget *child = GTK_WIDGET(
            gtk_flow_box_get_child_at_index(GTK_FLOW_BOX(flow), (int)i));
        if (!child)
            break;
        graphene_rect_t bounds;
        if (!gtk_widget_compute_bounds(child, flow, &bounds))
            break;
        if ((gint)bounds.origin.y != (gint)first_bounds.origin.y)
            break;
        count++;
    }
    return count;
}

static gboolean
check(Smoke *s, const gchar *label, gboolean ok)
{
    s->checks++;
    if (!ok)
        s->failures++;
    g_print("SMOKE %s  %s\n", ok ? "PASS" : "FAIL", label);
    return ok;
}

/* Exercise the history store used by Continue Watching without touching the
 * user's real configuration. */
static void
smoke_history_storage_roundtrip(Smoke *s)
{
    gchar *dir = g_dir_make_tmp("openlecture-smoke-XXXXXX", NULL);
    gchar *path = dir ? g_build_filename(dir, "openlecture.ini", NULL) : NULL;
    FtStorage storage;
    gboolean opened = path && ft_storage_open(path, &storage);
    check(s, "history storage opens in a temporary config", opened);

    if (opened) {
        FtHistoryItem *older = ft_history_item_new();
        older->video_id = g_strdup("older-video");
        older->title = g_strdup("Older video");
        older->position = 42;
        older->duration = 100;
        older->updated_at = 100;

        FtHistoryItem *newer = ft_history_item_new();
        newer->video_id = g_strdup("newer-video");
        newer->title = g_strdup("Newer video");
        newer->position = 7;
        newer->duration = 200;
        newer->updated_at = 200;

        ft_storage_save_history(&storage, older);
        ft_storage_save_history(&storage, newer);

        GList *items = ft_storage_load_history(&storage);
        check(s, "history is ordered newest first",
              g_list_length(items) == 2 &&
              g_strcmp0(((FtHistoryItem *)items->data)->video_id,
                        "newer-video") == 0);
        g_list_free_full(items, (GDestroyNotify)ft_history_item_free);

        check(s, "a single history entry can be removed",
              ft_storage_remove_history(&storage, "older-video"));
        check(s, "removed history entry no longer loads",
              ft_storage_load_history_item(&storage, "older-video") == NULL);
        check(s, "removing an absent history entry reports false",
              !ft_storage_remove_history(&storage, "older-video"));

        check(s, "all history can be cleared",
              ft_storage_clear_history(&storage));
        items = ft_storage_load_history(&storage);
        check(s, "cleared history is empty", items == NULL);
        g_list_free_full(items, (GDestroyNotify)ft_history_item_free);

        ft_storage_close(&storage);
        ft_history_item_free(older);
        ft_history_item_free(newer);
    }

    if (path) {
        g_remove(path);
        g_free(path);
    }
    if (dir) {
        g_rmdir(dir);
        g_free(dir);
    }
}

/* M-1/L-4: playlist videos, subscriptions, catalog cache and route restore
 * must survive a close/reopen of the INI store. */
static void
smoke_playlist_and_cache_storage_roundtrip(Smoke *s)
{
    gchar *dir = g_dir_make_tmp("openlecture-smoke-store-XXXXXX", NULL);
    gchar *path = dir ? g_build_filename(dir, "openlecture.ini", NULL) : NULL;
    FtStorage storage;
    gboolean opened = path && ft_storage_open(path, &storage);
    check(s, "persistence storage opens in a temporary config", opened);

    if (opened) {
        FtPlaylist *pl = ft_playlist_new();
        pl->id = g_strdup("PL-smoke-1");
        pl->title = g_strdup("Saved Playlist");
        pl->channel_id = g_strdup("UC-smoke");
        pl->channel_name = g_strdup("Smoke Channel");
        pl->thumbnail = g_strdup("https://example.invalid/thumb.jpg");
        FtVideo *v1 = ft_video_new();
        v1->id = g_strdup("vid-smoke-1");
        v1->title = g_strdup("First Saved");
        v1->duration = g_strdup("1:02");
        v1->thumbnail = g_strdup("https://example.invalid/1.jpg");
        v1->channel_id = g_strdup("UC-smoke");
        v1->channel_name = g_strdup("Smoke Channel");
        v1->description = g_strdup("Description one");
        FtVideo *v2 = ft_video_new();
        v2->id = g_strdup("vid-smoke-2");
        v2->title = g_strdup("Second Saved");
        v2->duration = g_strdup("2:03");
        v2->thumbnail = g_strdup("https://example.invalid/2.jpg");
        v2->channel_id = g_strdup("UC-smoke");
        v2->channel_name = g_strdup("Smoke Channel");
        pl->videos = g_list_append(pl->videos, v1);
        pl->videos = g_list_append(pl->videos, v2);
        pl->video_count = 2;

        check(s, "playlist save succeeds", ft_storage_save_playlist(&storage, pl));

        GList *chans = NULL;
        FtChannel *ch = g_new0(FtChannel, 1);
        ch->id = g_strdup("UC-smoke");
        chans = g_list_append(chans, ch);
        check(s, "subscribed channel save succeeds",
              ft_storage_save_channels(&storage, chans));
        g_list_free_full(chans, (GDestroyNotify)ft_channel_free);

        GHashTable *cache = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                  g_free,
                                                  (GDestroyNotify)ft_catalog_free);
        FtCatalog *cat = ft_catalog_new("UC-cache");
        FtVideo *cv = ft_video_new();
        cv->id = g_strdup("vid-cache");
        cv->title = g_strdup("Cached Video");
        cv->duration = g_strdup("3:04");
        cv->thumbnail = g_strdup("https://example.invalid/cache.jpg");
        cv->channel_id = g_strdup("UC-cache");
        cv->channel_name = g_strdup("Cache Channel");
        cat->videos = g_list_append(cat->videos, cv);
        g_hash_table_insert(cache, g_strdup("UC-cache"), cat);
        check(s, "catalog cache save succeeds",
              ft_storage_save_catalog_cache(&storage, cache));
        g_hash_table_destroy(cache);

        check(s, "last route save succeeds",
              ft_storage_save_last_route(&storage, "#/library"));

        ft_storage_close(&storage);
        check(s, "persistence storage reopens", ft_storage_open(path, &storage));

        GList *loaded = ft_storage_load_playlists(&storage);
        check(s, "saved playlist reloads", g_list_length(loaded) == 1);
        if (loaded) {
            FtPlaylist *lp = loaded->data;
            FtVideo *lv0 = lp->videos ? lp->videos->data : NULL;
            FtVideo *lv1 = lp->videos ? lp->videos->next
                                        ? lp->videos->next->data : NULL
                                      : NULL;
            check(s, "playlist metadata and videos round-trip",
                  g_strcmp0(lp->id, "PL-smoke-1") == 0 &&
                  g_strcmp0(lp->title, "Saved Playlist") == 0 &&
                  g_strcmp0(lp->channel_id, "UC-smoke") == 0 &&
                  lp->video_count == 2 &&
                  g_list_length(lp->videos) == 2 &&
                  lv0 && lv1 &&
                  g_strcmp0(lv0->id, "vid-smoke-1") == 0 &&
                  g_strcmp0(lv0->title, "First Saved") == 0 &&
                  g_strcmp0(lv0->duration, "1:02") == 0 &&
                  g_strcmp0(lv0->description, "Description one") == 0 &&
                  g_strcmp0(lv1->id, "vid-smoke-2") == 0);
        }
        g_list_free_full(loaded, (GDestroyNotify)ft_playlist_free);

        GList *loaded_chans = NULL;
        ft_storage_load_channels(&storage, &loaded_chans);
        check(s, "subscribed channel id persists",
              g_list_length(loaded_chans) == 1 &&
              g_strcmp0(loaded_chans->data, "UC-smoke") == 0);
        g_list_free_full(loaded_chans, g_free);

        GHashTable *loaded_cache = NULL;
        ft_storage_load_catalog_cache(&storage, &loaded_cache);
        FtCatalog *lcat = loaded_cache
            ? g_hash_table_lookup(loaded_cache, "UC-cache") : NULL;
        FtVideo *lcv = lcat && lcat->videos ? lcat->videos->data : NULL;
        check(s, "catalog cache videos deep-load",
              lcat && lcv &&
              g_strcmp0(lcv->id, "vid-cache") == 0 &&
              g_strcmp0(lcv->title, "Cached Video") == 0 &&
              g_strcmp0(lcv->duration, "3:04") == 0);
        if (loaded_cache)
            g_hash_table_destroy(loaded_cache);

        gchar *route = NULL;
        check(s, "last route reloads",
              ft_storage_load_last_route(&storage, &route) &&
              g_strcmp0(route, "#/library") == 0);
        g_free(route);

        check(s, "playlist delete succeeds",
              ft_storage_delete_playlist(&storage, "PL-smoke-1"));
        loaded = ft_storage_load_playlists(&storage);
        check(s, "deleted playlist no longer loads", loaded == NULL);
        g_list_free_full(loaded, (GDestroyNotify)ft_playlist_free);

        ft_storage_close(&storage);
        ft_playlist_free(pl);
    }

    if (path) {
        g_remove(path);
        g_free(path);
    }
    if (dir) {
        g_rmdir(dir);
        g_free(dir);
    }
}

/* The subscribed-channel filter borrows matching entries from the built-in
 * list; it must not free those channels while returning them to callers. */
static void
smoke_subscription_filter_regression(Smoke *s)
{
    GList *filter = g_list_append(NULL,
                                  g_strdup("UCBA6OI6vEDK13jfoiuX694A"));
    ft_catalog_set_subscribed_channel_ids(filter);
    g_list_free_full(filter, g_free);

    GList *chans = ft_catalog_get_subscribed_channels();
    check(s, "subscription filter returns only the matching channel",
          chans && chans->next == NULL);
    if (chans) {
        FtChannel *ch = chans->data;
        check(s, "filtered channel data stays valid after list cleanup",
              ch && g_strcmp0(ch->id, "UCBA6OI6vEDK13jfoiuX694A") == 0 &&
              ch->name && *ch->name && ch->url && *ch->url);
    }
    g_list_free_full(chans, (GDestroyNotify)ft_channel_free);
    ft_catalog_set_subscribed_channel_ids(NULL);
}

/* M-2/M-3/M-4/L-1: route grammar, UTF-8 slugs and escaped search hashes. */
static void
smoke_router_regression(Smoke *s)
{
    FtRoute *r = ft_router_parse_route("#/");
    check(s, "router: #/ parses as home",
          r && r->type == FT_ROUTE_HOME);
    ft_router_free_route(r);

    r = ft_router_parse_route("#/library");
    check(s, "router: #/library parses as library",
          r && r->type == FT_ROUTE_LIBRARY);
    ft_router_free_route(r);

    r = ft_router_parse_route("#/search/linear%20algebra");
    check(s, "router: search route decodes query",
          r && r->type == FT_ROUTE_SEARCH &&
          g_strcmp0(r->search_query, "linear algebra") == 0);
    ft_router_free_route(r);

    r = ft_router_parse_route("#/channel/khan-academy/playlist/PL1/video/3");
    check(s, "router: nested playlist video route parses",
          r && r->type == FT_ROUTE_PLAYLIST_VIDEO &&
          g_strcmp0(r->channel_key, "khan-academy") == 0 &&
          g_strcmp0(r->playlist_id, "PL1") == 0 &&
          r->playlist_index == 3);
    ft_router_free_route(r);

    r = ft_router_parse_route("#/v/abc123");
    check(s, "router: isolated route parses",
          r && r->type == FT_ROUTE_ISOLATED &&
          g_strcmp0(r->video_id, "abc123") == 0);
    ft_router_free_route(r);

    gchar *slug = ft_router_slugify("খান একাডেমি");
    gchar *stable = ft_router_slugify(slug);
    check(s, "router: UTF-8 slugify is valid and stable",
          slug && *slug && g_strcmp0(slug, "channel") != 0 &&
          g_utf8_validate(slug, -1, NULL) &&
          g_strcmp0(slug, stable) == 0);
    g_free(slug);
    g_free(stable);

    FtApp temp = { 0 };
    temp.active_view = FT_VIEW_SEARCH;
    temp.search_query = g_strdup("a b&c");
    gchar *hash = ft_router_build_route_hash(&temp);
    check(s, "router: search hash escapes query",
          hash && strstr(hash, "a%20b%26c") != NULL);
    r = ft_router_parse_route(hash);
    check(s, "router: escaped search hash round-trips",
          r && r->type == FT_ROUTE_SEARCH &&
          g_strcmp0(r->search_query, "a b&c") == 0);
    ft_router_free_route(r);
    g_free(hash);
    g_free(temp.search_query);

    gchar *duration = ft_format_duration(65);
    gchar *long_duration = ft_format_duration(3661);
    check(s, "duration formatter uses M:SS and H:MM:SS",
          g_strcmp0(duration, "1:05") == 0 &&
          g_strcmp0(long_duration, "1:01:01") == 0);
    g_free(duration);
    g_free(long_duration);
}

static json_object *
smoke_format(const gchar *url, const gchar *vcodec, const gchar *acodec,
             gint height, const gchar *ext, gint abr, const gchar *language)
{
    json_object *o = json_object_new_object();
    json_object_object_add(o, "url", json_object_new_string(url));
    if (vcodec)
        json_object_object_add(o, "vcodec", json_object_new_string(vcodec));
    if (acodec)
        json_object_object_add(o, "acodec", json_object_new_string(acodec));
    if (height > 0)
        json_object_object_add(o, "height", json_object_new_int(height));
    if (ext)
        json_object_object_add(o, "ext", json_object_new_string(ext));
    if (abr >= 0)
        json_object_object_add(o, "abr", json_object_new_int(abr));
    if (language)
        json_object_object_add(o, "language", json_object_new_string(language));
    return o;
}

/* M-6/M-7/L-5: URL filtering, single-counted audio score and muxed flag. */
static void
smoke_stream_format_regression(Smoke *s)
{
    json_object *root = json_object_new_object();
    json_object *formats = json_object_new_array();
    json_object_array_add(formats, smoke_format(
        "chrome-extension://abc/stream", "avc1", "mp4a", 720, "mp4", 128, NULL));
    json_object_object_add(root, "formats", formats);
    check(s, "stream: non-HTTP fallback URL is rejected",
          ft_api_find_stream_url(root) == NULL);
    FtStreamQualitySet *set = ft_api_parse_stream_qualities(root);
    check(s, "stream: non-HTTP-only formats yield no ladder", set == NULL);
    ft_stream_quality_set_free(set);
    json_object_put(root);

    root = json_object_new_object();
    json_object *adaptive = json_object_new_array();
    json_object_array_add(adaptive, smoke_format(
        "https://cdn.example/v720", "avc1", "none", 720, "mp4", -1, NULL));
    json_object_array_add(adaptive, smoke_format(
        "https://a.example/bn", "none", "mp4a.40.2", 0, "m4a", 50, "bn"));
    json_object_array_add(adaptive, smoke_format(
        "https://a.example/hi", "none", "mp4a.40.2", 0, "m4a", 1100, NULL));
    json_object_object_add(root, "adaptiveFormats", adaptive);
    set = ft_api_parse_stream_qualities(root);
    check(s, "stream: preferred-language audio beats higher bitrate",
          set && g_strcmp0(set->audio_url, "https://a.example/bn") == 0);
    ft_stream_quality_set_free(set);
    json_object_put(root);

    root = json_object_new_object();
    formats = json_object_new_array();
    json_object_array_add(formats, smoke_format(
        "https://cdn.example/720", "avc1", "mp4a", 720, "mp4", 128, NULL));
    json_object_object_add(root, "formats", formats);
    set = ft_api_parse_stream_qualities(root);
    const FtStreamQuality *q720 =
        set ? ft_stream_quality_set_find(set, 720) : NULL;
    check(s, "stream: all-muxed ladder marks quality muxed",
          q720 && q720->muxed && set->audio_url == NULL);
    ft_stream_quality_set_free(set);
    json_object_put(root);
}

static const gchar *
visible_page(FtApp *app)
{
    return app->stack ? gtk_stack_get_visible_child_name(GTK_STACK(app->stack))
                      : NULL;
}

/* True when the highlighted queue row sits at the top of its viewport. */
static gboolean
queue_active_row_at_top(GtkWidget *watch_page)
{
    if (!watch_page)
        return FALSE;

    GPtrArray *lists = g_ptr_array_new();
    collect_css(watch_page, "ft-sidebar-list", lists);
    GtkWidget *list = lists->len > 0 ? g_ptr_array_index(lists, 0) : NULL;
    /* GtkScrolledWindow wraps a non-scrollable list in a viewport. */
    GtkWidget *scrolled = list ? gtk_widget_get_parent(list) : NULL;
    if (scrolled && !GTK_IS_SCROLLED_WINDOW(scrolled))
        scrolled = gtk_widget_get_parent(scrolled);

    GPtrArray *actives = g_ptr_array_new();
    if (list)
        collect_css(list, "ft-queue-active", actives);
    GtkWidget *active = actives->len > 0 ? g_ptr_array_index(actives, 0) : NULL;
    /* The class sits on the row's card button; the scroll tick positions the
     * enclosing GtkListBoxRow. */
    GtkWidget *row = active ? gtk_widget_get_parent(active) : NULL;
    if (!row || !GTK_IS_LIST_BOX_ROW(row))
        row = active;

    gboolean ok = FALSE;
    if (row && list && scrolled && GTK_IS_SCROLLED_WINDOW(scrolled)) {
        GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(
            GTK_SCROLLED_WINDOW(scrolled));
        graphene_rect_t bounds;
        ok = gtk_widget_compute_bounds(row, list, &bounds) &&
             gtk_adjustment_get_upper(adj) >
                 gtk_adjustment_get_page_size(adj) &&
             fabs(gtk_adjustment_get_value(adj) - bounds.origin.y) < 1.5;
    }

    g_ptr_array_unref(actives);
    g_ptr_array_unref(lists);
    return ok;
}

static const gchar *
pick_channel(FtApp *app)
{
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, app->data_cache);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        FtCatalog *cat = value;
        if (cat->videos)
            return key;
    }
    return NULL;
}

static FtPlaylist *
pick_playlist(FtApp *app, guint min_videos)
{
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, app->data_cache);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        FtCatalog *cat = value;
        for (GList *l = cat->playlists; l; l = l->next) {
            FtPlaylist *p = l->data;
            if (g_list_length(p->videos) >= min_videos)
                return p;
        }
    }
    return NULL;
}

static void
finish(Smoke *s)
{
    g_print("SMOKE SUMMARY  checks=%u failures=%u\n", s->checks, s->failures);
    if (s->failures == 0)
        g_print("SMOKE RESULT  PASS\n");
    else
        g_print("SMOKE RESULT  FAIL\n");

    if (s->app && s->app->app)
        g_application_quit(G_APPLICATION(s->app->app));
}

static gboolean search_clear_restores_watch_cb(gpointer user_data);

/* Search opened from Watch floats over the retained player: the video stays
 * and the same page returns when the query disappears. */
static gboolean
search_watch_commit_cb(gpointer user_data)
{
    Smoke *s = user_data;
    FtApp *app = s->app;

    check(s, "search started from watch switched to the search page",
          g_strcmp0(visible_page(app), "search") == 0);
    check(s, "search remembers watch as its origin",
          app->search_origin_valid && app->search_origin == FT_VIEW_WATCH);
    check(s, "watch video survives the search transition",
          app->watch_video != NULL);
    check(s, "retained watch page survives the search transition",
          app->view_pages[FT_VIEW_WATCH] == s->watch_page);

    /* Simulate Backspace clearing the real header entry. */
    if (app->search_entry)
        gtk_editable_set_text(GTK_EDITABLE(app->search_entry), "");
    g_timeout_add(420, search_clear_restores_watch_cb, s);
    return G_SOURCE_REMOVE;
}

static gboolean
search_clear_restores_watch_cb(gpointer user_data)
{
    Smoke *s = user_data;
    FtApp *app = s->app;

    check(s, "clearing the query returns to the watch page",
          g_strcmp0(visible_page(app), "watch") == 0);
    check(s, "active view restored to watch",
          app->active_view == FT_VIEW_WATCH);
    check(s, "watch page pointer retained across the search round trip",
          app->view_pages[FT_VIEW_WATCH] == s->watch_page);
    check(s, "watch video still loaded after the search round trip",
          app->watch_video != NULL);
    check(s, "search origin cleared after restoring",
          !app->search_origin_valid);

    GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(app->window));
    check(s, "focus left the search entry when returning to watch",
          !(focus && (focus == app->search_entry ||
                      gtk_widget_is_ancestor(focus, app->search_entry))));

    /* Shortcuts reach the page through the window's entry point. */
    GtkWidget *vol = find_by_css(s->watch_page, "ft-volume-scale");
    check(s, "watch page exposes its volume scale", vol != NULL);
    if (vol) {
        /* Park the slider mid-range so neither direction clamps at 0/100. */
        gtk_range_set_value(GTK_RANGE(vol), 50.0);
        gdouble before = gtk_range_get_value(GTK_RANGE(vol));
        gboolean consumed = ft_view_watch_handle_key(app, GDK_KEY_Up);
        gdouble after = gtk_range_get_value(GTK_RANGE(vol));
        check(s, "Up is consumed while watching", consumed);
        check(s, "Up raises the volume by 5%",
              fabs(after - (before + 5.0)) < 0.01);

        ft_view_watch_handle_key(app, GDK_KEY_Down);
        check(s, "Down restores the previous volume",
              fabs(gtk_range_get_value(GTK_RANGE(vol)) - before) < 0.01);
    }

    /* The header entry still has focus after typing; shortcuts must defer. */
    if (app->search_entry)
        gtk_widget_grab_focus(app->search_entry);
    check(s, "shortcuts are ignored while the search entry is focused",
          app->search_entry &&
          !ft_view_watch_handle_key(app, GDK_KEY_Up));

    finish(s);
    return G_SOURCE_REMOVE;
}

/* Debounce probe: nothing may switch until the 300 ms timer fires, and the
 * entry keeps focus. */
static gboolean
debounce_commit_cb(gpointer user_data)
{
    Smoke *s = user_data;
    FtApp *app = s->app;

    check(s, "debounced search switched to the search page",
          g_strcmp0(visible_page(app), "search") == 0);
    check(s, "debounced query committed after the pause",
          g_strcmp0(app->search_query, "science") == 0);
    check(s, "search debounce timer cleared after running",
          app->search_debounce_id == 0);
    /* GtkSearchEntry forwards focus to its internal GtkText child, so the
     * focused widget is a descendant of the entry, not the entry itself. */
    GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(app->window));
    check(s, "debounced search kept focus in the header entry",
          app->search_entry && focus != NULL &&
          (focus == app->search_entry ||
           gtk_widget_is_ancestor(focus, app->search_entry)));

    check(s, "search remembers home as its origin",
          app->search_origin_valid && app->search_origin == FT_VIEW_HOME);

    /* Re-enter the retained watch page (its video is still set) and prove a
     * new search reports Watch as the place to return to. */
    if (app->view_pages[FT_VIEW_WATCH] && app->watch_video &&
        app->search_entry) {
        s->watch_page = app->view_pages[FT_VIEW_WATCH];
        app->active_view = FT_VIEW_WATCH;
        ft_app_render(app);
        gtk_widget_grab_focus(app->search_entry);
        gtk_editable_set_text(GTK_EDITABLE(app->search_entry), "nebula");
        g_timeout_add(420, search_watch_commit_cb, s);
        return G_SOURCE_REMOVE;
    }

    check(s, "watch page and video are available for the search round trip",
          FALSE);
    finish(s);
    return G_SOURCE_REMOVE;
}

static gboolean
debounce_scheduled_cb(gpointer user_data)
{
    Smoke *s = user_data;
    FtApp *app = s->app;

    check(s, "typing did not switch pages before the debounce",
          g_strcmp0(visible_page(app), "home") == 0);
    check(s, "typing scheduled the 300 ms search debounce",
          app->search_debounce_id != 0);

    g_timeout_add(420, debounce_commit_cb, s);
    return G_SOURCE_REMOVE;
}

/* Waits for layout, then asserts the grid still has five compact columns. */
static gboolean
home_layout_cb(gpointer user_data)
{
    Smoke *s = user_data;
    FtApp *app = s->app;
    GtkWidget *grid = s->home_grid;
    gint grid_w = grid ? gtk_widget_get_width(grid) : 0;
    GtkWidget *first = grid
        ? GTK_WIDGET(gtk_flow_box_get_child_at_index(GTK_FLOW_BOX(grid), 0))
        : NULL;
    gint card_w = first ? gtk_widget_get_width(first) : 0;
    guint first_row = flow_first_row_count(grid);
    g_print("SMOKE timing  home grid width=%d first-row=%u card-width=%d\n",
            grid_w, first_row, card_w);
    if (first) {
        gint cmin = 0, cnat = 0;
        gtk_widget_measure(first, GTK_ORIENTATION_HORIZONTAL, -1,
                           &cmin, &cnat, NULL, NULL);
        g_print("SMOKE timing  card min=%d natural=%d\n", cmin, cnat);
    }

    check(s, "home grid lays out five compact cards per row",
          grid_w > 0 && first_row == 5 && card_w > 0 &&
          card_w * 5 <= grid_w);

    /* Exercise the real header entry rather than the state fields: text
     * changes must only schedule the debounce, never navigate mid-typing. */
    if (app->search_entry) {
        gtk_widget_grab_focus(app->search_entry);
        gtk_editable_set_text(GTK_EDITABLE(app->search_entry), "science");
        g_timeout_add(40, debounce_scheduled_cb, s);
    } else {
        finish(s);
    }
    return G_SOURCE_REMOVE;
}

static gboolean
player_hover_enter_cb(gpointer user_data)
{
    Smoke *s = user_data;
    GtkWidget *controls = find_by_css(s->watch_page, "ft-controls-bar");
    GtkEventControllerMotion *controls_motion =
        find_motion_controller(controls);
    if (controls_motion)
        g_signal_emit_by_name(controls_motion, "enter", 40.0, 40.0);
    /* Keep real pointer movement from disturbing the hover check. */
    ft_view_watch_debug_set_motion_enabled(FALSE);
    return G_SOURCE_REMOVE;
}

static gboolean
step_cb(gpointer user_data)
{
    Smoke *s = user_data;
    FtApp *app = s->app;
    guint rc = ft_app_debug_render_body_count();

    /* A freshly built watch page can take several frames to allocate the
     * queue.  Wait for the scroll tick before asserting its result. */
    if ((s->step == 7 || s->step == 11) && s->watch_page &&
        !queue_active_row_at_top(s->watch_page) &&
        s->scroll_wait++ < 50) {
        g_timeout_add(100, step_cb, s);
        return G_SOURCE_REMOVE;
    }

    switch (s->step++) {
    case 0: {
        /* Retained home page + incremental data arrival */
        s->home_page = app->view_pages[FT_VIEW_HOME];
        check(s, "home page created", s->home_page != NULL);

        /* The logo and icon set are compiled into the executable so a
         * portable copy still shows the right icon in the launcher. */
        GError *res_err = NULL;
        GBytes *logo = g_resources_lookup_data(
            "/org/openlecture/openlecture-logo.png",
            G_RESOURCE_LOOKUP_FLAGS_NONE, &res_err);
        check(s, "logo is embedded in the binary",
              logo != NULL && g_bytes_get_size(logo) > 1024);
        g_clear_error(&res_err);
        g_clear_pointer(&logo, g_bytes_unref);

        GtkIconTheme *icon_theme =
            gtk_icon_theme_get_for_display(gdk_display_get_default());
        check(s, "embedded icon is visible to the icon theme",
              icon_theme && gtk_icon_theme_has_icon(icon_theme,
                                                    "openlecture"));

        /* Plasma strips .desktop from the entry name before comparing it to
         * the Wayland app_id.  An app_id ending in .desktop never matches and
         * the taskbar falls back to the generic executable icon. */
        const gchar *app_id =
            g_application_get_application_id(G_APPLICATION(app->app));
        check(s, "application id matches the desktop entry name",
              g_strcmp0(app_id, OPENLECTURE_APP_ID) == 0 &&
              !g_str_has_suffix(app_id, ".desktop"));

        smoke_history_storage_roundtrip(s);
        smoke_playlist_and_cache_storage_roundtrip(s);
        smoke_subscription_filter_regression(s);
        smoke_router_regression(s);
        smoke_stream_format_regression(s);
        check(s, "home is the visible page",
              g_strcmp0(visible_page(app), "home") == 0);

        s->home_grid = find_by_type(s->home_page, GTK_TYPE_FLOW_BOX);
        check(s, "home grid exists", s->home_grid != NULL);
        s->home_children_before = count_children(s->home_grid);
        check(s, "home grid has cards", s->home_children_before > 0);
        check(s, "home feed starts with exactly 20 videos",
              s->home_children_before == 20);

        /* The feed must be mixed across channels, not a sequential block. */
        GHashTable *home_channels = g_hash_table_new(g_str_hash, g_str_equal);
        guint home_cards = 0;
        for (GtkWidget *fc = gtk_widget_get_first_child(s->home_grid); fc;
             fc = gtk_widget_get_next_sibling(fc)) {
            GtkWidget *c = gtk_widget_get_first_child(fc);
            if (!c || !FT_IS_VIDEO_CARD(c))
                continue;
            home_cards++;
            FtVideo *hv = ft_video_card_get_video(FT_VIDEO_CARD(c));
            if (hv && hv->channel_name && *hv->channel_name)
                g_hash_table_add(home_channels, hv->channel_name);
        }
        check(s, "home feed renders 20 video cards", home_cards == 20);
        check(s, "home feed mixes at least three channels",
              g_hash_table_size(home_channels) >= 3);
        g_hash_table_destroy(home_channels);

        /* Thumbnail fallback chain for older videos without maxresdefault. */
        gchar **cands = ft_thumb_url_candidates("DWCUCsXoMQc", NULL);
        check(s, "thumbnail candidates fall back maxres -> hq -> mq",
              cands && cands[0] && cands[1] && cands[2] &&
              strstr(cands[0], "maxresdefault.jpg") != NULL &&
              strstr(cands[1], "hqdefault.jpg") != NULL &&
              strstr(cands[2], "mqdefault.jpg") != NULL);
        g_strfreev(cands);

        /* A playlist with no channel or artwork of its own must inherit them
         * from its first valid child. */
        FtPlaylist *synthetic = ft_playlist_new();
        synthetic->id = g_strdup("synthetic-playlist");
        synthetic->title = g_strdup("Synthetic Playlist");
        synthetic->video_count = 1;
        FtVideo *bare_child = ft_video_new();
        bare_child->id = g_strdup("DWCUCsXoMQc");
        synthetic->videos = g_list_append(synthetic->videos, bare_child);
        ft_app_enrich_playlist(app, synthetic);
        check(s, "playlist inherits the channel from its first child",
              g_strcmp0(synthetic->channel_name,
                        "OnnoRokom Pathshala") == 0);
        check(s, "playlist inherits artwork from its first child",
              synthetic->thumbnail != NULL &&
              strstr(synthetic->thumbnail, "DWCUCsXoMQc") != NULL);
        ft_playlist_free(synthetic);

        check(s, "home grid is a 5-column homogeneous grid",
              GTK_IS_FLOW_BOX(s->home_grid) &&
              gtk_flow_box_get_max_children_per_line(
                  GTK_FLOW_BOX(s->home_grid)) == 5 &&
              gtk_flow_box_get_min_children_per_line(
                  GTK_FLOW_BOX(s->home_grid)) == 1 &&
              gtk_flow_box_get_homogeneous(GTK_FLOW_BOX(s->home_grid)) &&
              gtk_widget_get_valign(s->home_grid) == GTK_ALIGN_START);

        /* The card must measure taller as it gets wider and expose a real,
         * wrapping title label. */
        GtkWidget *card = find_by_type(s->home_grid, FT_TYPE_VIDEO_CARD);
        check(s, "home card is a composited widget", card != NULL);
        GtkWidget *title = card ? find_by_css(card, "ft-card-title") : NULL;
        check(s, "card has a title label", title != NULL);
        check(s, "card title is a two-line wrapping label",
              title && gtk_label_get_wrap(GTK_LABEL(title)) &&
              gtk_label_get_lines(GTK_LABEL(title)) == 2);

        /* Pointing-hand cursor on interactive widgets */
        GtkWidget *chip_all = find_button_label(s->home_page, "All");
        check(s, "category pills use the pointing-hand cursor",
              chip_all && gtk_widget_get_cursor(chip_all) != NULL);
        check(s, "video cards use the pointing-hand cursor",
              card && gtk_widget_get_cursor(card) != NULL);
        GtkWidget *flow_child = card ? gtk_widget_get_parent(card) : NULL;
        check(s, "grid cells use the pointing-hand cursor",
              flow_child && GTK_IS_FLOW_BOX_CHILD(flow_child) &&
              gtk_widget_get_cursor(flow_child) != NULL);
        GtkWidget *titlebar =
            gtk_window_get_titlebar(GTK_WINDOW(app->window));
        GtkWidget *header_button =
            titlebar ? find_by_type(titlebar, GTK_TYPE_BUTTON) : NULL;
        check(s, "header buttons use the pointing-hand cursor",
              header_button != NULL &&
              gtk_widget_get_cursor(header_button) != NULL);

        /* The card must reserve its 16:9 cell before the texture arrives, or
         * the flow box collapses to zero-height rows. */
        GtkWidget *thumb = card ? find_by_css(card, "ft-card-thumb") : NULL;
        gint thumb_w = 0, thumb_h = 0;
        if (thumb)
            gtk_widget_get_size_request(thumb, &thumb_w, &thumb_h);
        g_print("SMOKE timing  thumbnail cell request=%dx%d\n",
                thumb_w, thumb_h);
        check(s, "card thumbnail reserves a fixed 16:9 cell",
              thumb != NULL && thumb_w >= 160 && thumb_h >= 90 &&
              thumb_w * 9 == thumb_h * 16);

        /* Cover the cell, show a 16:9 placeholder, and report height-for-width
         * so the card grows with its column. */
        GtkWidget *thumb_picture =
            thumb ? gtk_widget_get_first_child(thumb) : NULL;
        check(s, "thumbnail is a covering GtkPicture",
              thumb_picture != NULL && GTK_IS_PICTURE(thumb_picture) &&
              gtk_picture_get_content_fit(GTK_PICTURE(thumb_picture)) ==
                  GTK_CONTENT_FIT_COVER &&
              gtk_picture_get_can_shrink(GTK_PICTURE(thumb_picture)));
        check(s, "thumbnail has a placeholder before the fetch completes",
              thumb_picture != NULL &&
              gtk_picture_get_paintable(GTK_PICTURE(thumb_picture)) != NULL);

        /* A 960x540 texture must not make the picture report a 960 px natural
         * width. */
        gsize big_stride = 960 * 4;
        gsize big_size = big_stride * 540;
        guint8 *big_pixels = g_malloc0(big_size);
        GBytes *big_bytes = g_bytes_new_take(big_pixels, big_size);
        GdkTexture *big_texture = gdk_memory_texture_new(
            960, 540, GDK_MEMORY_R8G8B8A8, big_bytes, big_stride);
        g_bytes_unref(big_bytes);
        GdkPaintable *wrapped = big_texture
            ? ft_thumb_fixed_paintable_new(GDK_PAINTABLE(big_texture)) : NULL;
        gint wrap_w = wrapped
            ? gdk_paintable_get_intrinsic_width(wrapped) : 0;
        gint wrap_h = wrapped
            ? gdk_paintable_get_intrinsic_height(wrapped) : 0;
        check(s, "960x540 thumbnails report a compact 16:9 intrinsic size",
              wrapped != NULL && wrap_w == 160 && wrap_h == 90);

        if (wrapped) {
            GtkWidget *probe = gtk_picture_new();
            gtk_widget_set_size_request(probe, 160, 90);
            gtk_picture_set_can_shrink(GTK_PICTURE(probe), TRUE);
            gtk_picture_set_content_fit(GTK_PICTURE(probe),
                                        GTK_CONTENT_FIT_COVER);
            gtk_picture_set_paintable(GTK_PICTURE(probe), wrapped);
            gint pmin = 0, pnat = 0;
            gtk_widget_measure(probe, GTK_ORIENTATION_HORIZONTAL, -1,
                               &pmin, &pnat, NULL, NULL);
            g_print("SMOKE timing  HD thumbnail measure min=%d natural=%d\n",
                    pmin, pnat);
            check(s, "HD thumbnail measure does not inflate card width",
                  pnat <= 200);
            g_object_ref_sink(probe);
            g_object_unref(probe);
        }
        g_clear_object(&wrapped);
        g_clear_object(&big_texture);

        /* Dubbed tracks can tie with the original on codec and bitrate; the
         * parser must still pick the original audio. */
        json_object *root = json_object_new_object();
        json_object *formats = json_object_new_array();

        json_object *vfmt = json_object_new_object();
        json_object_object_add(vfmt, "url",
            json_object_new_string("https://example.com/v1080.mp4"));
        json_object_object_add(vfmt, "vcodec",
            json_object_new_string("avc1.640028"));
        json_object_object_add(vfmt, "acodec",
            json_object_new_string("none"));
        json_object_object_add(vfmt, "ext", json_object_new_string("mp4"));
        json_object_object_add(vfmt, "height", json_object_new_int(1080));
        json_object_array_add(formats, vfmt);

        json_object *en = json_object_new_object();
        json_object_object_add(en, "url",
            json_object_new_string("https://example.com/en.m4a"));
        json_object_object_add(en, "vcodec", json_object_new_string("none"));
        json_object_object_add(en, "acodec",
            json_object_new_string("mp4a.40.2"));
        json_object_object_add(en, "ext", json_object_new_string("m4a"));
        json_object_object_add(en, "abr", json_object_new_int(129));
        json_object_object_add(en, "language",
            json_object_new_string("en-US"));
        /* Real yt-dlp output often labels the auto-dubbed English track
         * simply "English (US), medium" and lists it before Bangla. */
        json_object_object_add(en, "format_note",
            json_object_new_string("English (US), medium"));
        json_object_array_add(formats, en);

        json_object *ar = json_object_new_object();
        json_object_object_add(ar, "url",
            json_object_new_string("https://example.com/ar.m4a"));
        json_object_object_add(ar, "vcodec", json_object_new_string("none"));
        json_object_object_add(ar, "acodec",
            json_object_new_string("mp4a.40.2"));
        json_object_object_add(ar, "ext", json_object_new_string("m4a"));
        json_object_object_add(ar, "abr", json_object_new_int(130));
        json_object_object_add(ar, "language", json_object_new_string("ar"));
        json_object_object_add(ar, "format_note",
            json_object_new_string("Arabic - dubbed-auto"));
        json_object_array_add(formats, ar);

        json_object *bn = json_object_new_object();
        json_object_object_add(bn, "url",
            json_object_new_string("https://example.com/bn.m4a"));
        json_object_object_add(bn, "vcodec", json_object_new_string("none"));
        json_object_object_add(bn, "acodec",
            json_object_new_string("mp4a.40.2"));
        json_object_object_add(bn, "ext", json_object_new_string("m4a"));
        json_object_object_add(bn, "abr", json_object_new_int(129));
        json_object_object_add(bn, "language", json_object_new_string("bn"));
        json_object_object_add(bn, "format_note",
            json_object_new_string("Bangla original (default), medium"));
        json_object_array_add(formats, bn);

        json_object_object_add(root, "formats", formats);
        FtStreamQualitySet *audio_set = ft_api_parse_stream_qualities(root);
        const FtStreamQuality *q1080 =
            ft_stream_quality_set_find(audio_set, 1080);
        check(s, "quality parser prefers the original over AI-dubbed audio",
              audio_set &&
              g_strcmp0(audio_set->audio_url,
                        "https://example.com/bn.m4a") == 0);
        check(s, "1080p rung pairs with the original audio track",
              q1080 && !q1080->muxed &&
              g_strcmp0(q1080->audio_url,
                        "https://example.com/bn.m4a") == 0);
        ft_stream_quality_set_free(audio_set);
        json_object_put(root);

        /* Codec preference: H.264 is hardware-decodable everywhere; VP9 is
         * next, and AV1 must not win a rung when either alternative exists. */
        json_object *codec_root = json_object_new_object();
        json_object *codec_formats = json_object_new_array();

        json_object *h264 = json_object_new_object();
        json_object_object_add(h264, "url",
            json_object_new_string("https://example.com/h264-1080.mp4"));
        json_object_object_add(h264, "vcodec",
            json_object_new_string("avc1.640028"));
        json_object_object_add(h264, "acodec", json_object_new_string("none"));
        json_object_object_add(h264, "ext", json_object_new_string("mp4"));
        json_object_object_add(h264, "height", json_object_new_int(1080));
        json_object_object_add(h264, "fps", json_object_new_int(30));
        json_object_array_add(codec_formats, h264);

        json_object *vp9 = json_object_new_object();
        json_object_object_add(vp9, "url",
            json_object_new_string("https://example.com/vp9-1080.webm"));
        json_object_object_add(vp9, "vcodec", json_object_new_string("vp9"));
        json_object_object_add(vp9, "acodec", json_object_new_string("none"));
        json_object_object_add(vp9, "ext", json_object_new_string("webm"));
        json_object_object_add(vp9, "height", json_object_new_int(1080));
        json_object_object_add(vp9, "fps", json_object_new_int(60));
        json_object_array_add(codec_formats, vp9);

        json_object *av1 = json_object_new_object();
        json_object_object_add(av1, "url",
            json_object_new_string("https://example.com/av1-1080.mp4"));
        json_object_object_add(av1, "vcodec",
            json_object_new_string("av01.0.08M.08"));
        json_object_object_add(av1, "acodec", json_object_new_string("none"));
        json_object_object_add(av1, "ext", json_object_new_string("mp4"));
        json_object_object_add(av1, "height", json_object_new_int(1080));
        json_object_object_add(av1, "fps", json_object_new_int(60));
        json_object_array_add(codec_formats, av1);

        json_object *codec_audio = json_object_new_object();
        json_object_object_add(codec_audio, "url",
            json_object_new_string("https://example.com/codec.m4a"));
        json_object_object_add(codec_audio, "vcodec",
            json_object_new_string("none"));
        json_object_object_add(codec_audio, "acodec",
            json_object_new_string("mp4a.40.2"));
        json_object_object_add(codec_audio, "ext",
            json_object_new_string("m4a"));
        json_object_object_add(codec_audio, "abr", json_object_new_int(129));
        json_object_array_add(codec_formats, codec_audio);

        json_object_object_add(codec_root, "formats", codec_formats);
        FtStreamQualitySet *codec_set =
            ft_api_parse_stream_qualities(codec_root);
        const FtStreamQuality *codec_1080 =
            ft_stream_quality_set_find(codec_set, 1080);
        check(s, "resolver prefers H.264 over VP9 and AV1 at 1080p",
              codec_1080 && !codec_1080->muxed &&
              g_strcmp0(codec_1080->video_url,
                        "https://example.com/h264-1080.mp4") == 0);
        ft_stream_quality_set_free(codec_set);
        json_object_put(codec_root);

        /* Without an H.264 rung, VP9 must still beat AV1. */
        json_object *vp9_root = json_object_new_object();
        json_object *vp9_formats = json_object_new_array();
        json_object *vp9_v = json_object_new_object();
        json_object_object_add(vp9_v, "url",
            json_object_new_string("https://example.com/only-vp9.webm"));
        json_object_object_add(vp9_v, "vcodec", json_object_new_string("vp9"));
        json_object_object_add(vp9_v, "acodec", json_object_new_string("none"));
        json_object_object_add(vp9_v, "height", json_object_new_int(1080));
        json_object_object_add(vp9_v, "fps", json_object_new_int(60));
        json_object_array_add(vp9_formats, vp9_v);
        json_object *av1_v = json_object_new_object();
        json_object_object_add(av1_v, "url",
            json_object_new_string("https://example.com/only-av1.mp4"));
        json_object_object_add(av1_v, "vcodec",
            json_object_new_string("av01.0.08M.08"));
        json_object_object_add(av1_v, "acodec", json_object_new_string("none"));
        json_object_object_add(av1_v, "height", json_object_new_int(1080));
        json_object_object_add(av1_v, "fps", json_object_new_int(60));
        json_object_array_add(vp9_formats, av1_v);
        json_object_object_add(vp9_root, "formats", vp9_formats);
        FtStreamQualitySet *vp9_set =
            ft_api_parse_stream_qualities(vp9_root);
        const FtStreamQuality *vp9_1080 =
            ft_stream_quality_set_find(vp9_set, 1080);
        check(s, "resolver falls back to VP9 instead of AV1",
              vp9_1080 && !vp9_1080->muxed &&
              g_strcmp0(vp9_1080->video_url,
                        "https://example.com/only-vp9.webm") == 0);
        ft_stream_quality_set_free(vp9_set);
        json_object_put(vp9_root);

        /* The Invidious parser uses mime types instead of vcodec names. */
        json_object *inv_root = json_object_new_object();
        json_object *inv_formats = json_object_new_array();
        json_object *inv_vp9 = json_object_new_object();
        json_object_object_add(inv_vp9, "url",
            json_object_new_string("https://example.com/inv-vp9.webm"));
        json_object_object_add(inv_vp9, "type",
            json_object_new_string("video/webm; codecs=\"vp9\""));
        json_object_object_add(inv_vp9, "height", json_object_new_int(1080));
        json_object_array_add(inv_formats, inv_vp9);
        json_object *inv_av1 = json_object_new_object();
        json_object_object_add(inv_av1, "url",
            json_object_new_string("https://example.com/inv-av1.mp4"));
        json_object_object_add(inv_av1, "type",
            json_object_new_string("video/mp4; codecs=\"av01.0.08M.08\""));
        json_object_object_add(inv_av1, "height", json_object_new_int(1080));
        json_object_array_add(inv_formats, inv_av1);
        json_object_object_add(inv_root, "adaptiveFormats", inv_formats);
        FtStreamQualitySet *inv_set =
            ft_api_parse_stream_qualities(inv_root);
        const FtStreamQuality *inv_1080 =
            ft_stream_quality_set_find(inv_set, 1080);
        check(s, "Invidious ladder prefers VP9 over AV1",
              inv_1080 && !inv_1080->muxed &&
              g_strcmp0(inv_1080->video_url,
                        "https://example.com/inv-vp9.webm") == 0);
        ft_stream_quality_set_free(inv_set);
        json_object_put(inv_root);

        if (thumb_picture) {
            gint pmin200 = 0, pnat200 = 0, pmin400 = 0, pnat400 = 0;
            gtk_widget_measure(thumb_picture, GTK_ORIENTATION_VERTICAL, 200,
                               &pmin200, &pnat200, NULL, NULL);
            gtk_widget_measure(thumb_picture, GTK_ORIENTATION_VERTICAL, 400,
                               &pmin400, &pnat400, NULL, NULL);
            g_print("SMOKE timing  picture height at 200px=%d at 400px=%d\n",
                    pnat200, pnat400);
            check(s, "thumbnail picture grows as a strict 16:9 box",
                  pnat400 > pnat200 + 90 &&
                  ABS(pnat400 * 16 - 400 * 9) <= 16);
        }

        if (card) {
            gint min220 = 0, nat220 = 0, min500 = 0, nat500 = 0;
            gtk_widget_measure(card, GTK_ORIENTATION_VERTICAL, 220,
                               &min220, &nat220, NULL, NULL);
            gtk_widget_measure(card, GTK_ORIENTATION_VERTICAL, 500,
                               &min500, &nat500, NULL, NULL);
            g_print("SMOKE timing  card height at 220px=%d at 500px=%d\n",
                    nat220, nat500);
            check(s, "card height grows with its width (title stays visible)",
                  nat500 > nat220 + 80);
        }

        if (thumb && thumb_picture) {
            gint cell_w = gtk_widget_get_width(thumb);
            gint pic_w = gtk_widget_get_width(thumb_picture);
            g_print("SMOKE timing  allocated cell width=%d picture width=%d\n",
                    cell_w, pic_w);
            check(s, "thumbnail picture fills the allocated cell width",
                  cell_w > 0 && pic_w >= cell_w - 2);
        }

        ft_app_bump_revision(app);
        ft_app_refresh(app);
        check(s, "data arrival did not rebuild the page",
              ft_app_debug_render_body_count() == rc);
        check(s, "home page pointer retained",
              app->view_pages[FT_VIEW_HOME] == s->home_page);
        check(s, "home grid reused its card widgets",
              s->home_grid == find_by_type(s->home_page, GTK_TYPE_FLOW_BOX) &&
              count_children(s->home_grid) == s->home_children_before);

        /* "Load more" expansion must survive data arriving afterwards. */
        GtkWidget *more = find_button_label(s->home_page, "Load more");
        check(s, "home has a Load more button",
              more != NULL && gtk_widget_get_visible(more));
        if (more) {
            g_signal_emit_by_name(more, "clicked");
            guint expanded = count_children(s->home_grid);
            check(s, "Load more expanded the grid",
                  expanded > s->home_children_before);

            ft_app_bump_revision(app);
            ft_app_refresh(app);
            check(s, "data arrival did not rebuild the page after expansion",
                  ft_app_debug_render_body_count() == rc);
            check(s, "data arrival preserved the Load more expansion",
                  count_children(s->home_grid) == expanded);
            s->home_children_before = expanded;
        }
        break;
    }

    case 1: {
        rc = ft_app_debug_render_body_count();
        g_free(app->search_query);
        app->search_query = g_strdup("science");
        app->active_view = FT_VIEW_SEARCH;
        ft_app_render(app);

        s->search_page = app->view_pages[FT_VIEW_SEARCH];
        check(s, "search page created", s->search_page != NULL);
        check(s, "search is visible", g_strcmp0(visible_page(app), "search") == 0);
        check(s, "navigation called the reconciler once",
              ft_app_debug_render_body_count() == rc + 1);
        break;
    }

    case 2: {
        rc = ft_app_debug_render_body_count();
        g_free(app->search_query);
        app->search_query = g_strdup("tech");
        ft_app_refresh(app);

        check(s, "typing did not rebuild the page",
              ft_app_debug_render_body_count() == rc);
        check(s, "search page pointer retained",
              app->view_pages[FT_VIEW_SEARCH] == s->search_page);

        GtkWidget *heading = find_by_css(s->search_page, "ft-page-title");
        check(s, "search heading updated in place",
              heading != NULL &&
              g_strstr_len(gtk_label_get_text(GTK_LABEL(heading)), -1, "tech"));

        /* Playlist results must be a responsive card grid. */
        GtkWidget *pl_grid =
            find_by_css(s->search_page, "ft-search-playlists");
        check(s, "playlist results use a 5-column flow-box card grid",
              pl_grid != NULL && GTK_IS_FLOW_BOX(pl_grid) &&
              gtk_flow_box_get_max_children_per_line(
                  GTK_FLOW_BOX(pl_grid)) == 5 &&
              gtk_flow_box_get_homogeneous(GTK_FLOW_BOX(pl_grid)));
        if (pl_grid && count_children(pl_grid) > 0) {
            GtkWidget *pl_card = find_by_type(pl_grid, FT_TYPE_VIDEO_CARD);
            check(s, "playlist results are rendered as video cards",
                  pl_card != NULL);

            GtkWidget *badge = pl_card
                ? find_by_css(pl_card, "ft-duration-badge") : NULL;
            check(s, "playlist result card shows the ≡ N Videos badge",
                  badge != NULL && gtk_widget_get_visible(badge) &&
                  g_str_has_prefix(
                      gtk_label_get_text(GTK_LABEL(badge)), "≡") &&
                  g_strstr_len(gtk_label_get_text(GTK_LABEL(badge)),
                               -1, "Video") != NULL);
        }
        break;
    }

    case 3: {
        const gchar *ch = pick_channel(app);
        check(s, "built-in catalog has a channel with videos", ch != NULL);
        if (ch) {
            g_free(app->selected_channel_id);
            app->selected_channel_id = g_strdup(ch);
            s->channel_id = g_strdup(ch);
        }
        app->active_view = FT_VIEW_CHANNEL;
        ft_app_render(app);

        s->channel_page = app->view_pages[FT_VIEW_CHANNEL];
        check(s, "channel page created", s->channel_page != NULL);
        check(s, "channel is visible",
              g_strcmp0(visible_page(app), "channel") == 0);

        rc = ft_app_debug_render_body_count();
        ft_app_bump_revision(app);
        ft_app_refresh(app);
        check(s, "channel data arrival did not rebuild the page",
              ft_app_debug_render_body_count() == rc);
        check(s, "channel page pointer retained",
              app->view_pages[FT_VIEW_CHANNEL] == s->channel_page);

        /* Initials must come from the UTF-8 channel name, not the catalog's
         * stale "??" value. */
        const gchar *channel_name = NULL;
        GList *chans = ft_catalog_get_subscribed_channels();
        for (GList *l = chans; l; l = l->next) {
            FtChannel *c = l->data;
            if (g_strcmp0(c->id, s->channel_id) == 0) {
                channel_name = c->name;
                break;
            }
        }
        GtkWidget *channel_avatar = find_by_css(s->channel_page, "ft-avatar");
        gchar *channel_initials = ft_avatar_initials(channel_name);
        check(s, "channel logo shows UTF-8 initials, not \"??\"",
              channel_avatar && GTK_IS_LABEL(channel_avatar) &&
              g_strcmp0(gtk_label_get_text(GTK_LABEL(channel_avatar)),
                        channel_initials) == 0 &&
              g_strcmp0(gtk_label_get_text(GTK_LABEL(channel_avatar)),
                        "??") != 0);
        g_free(channel_initials);
        g_list_free_full(chans, (GDestroyNotify)ft_channel_free);
        break;
    }

    case 4: {
        app->active_view = FT_VIEW_LIBRARY;
        ft_app_render(app);
        s->library_page = app->view_pages[FT_VIEW_LIBRARY];
        check(s, "library page created", s->library_page != NULL);
        check(s, "library is visible",
              g_strcmp0(visible_page(app), "library") == 0);

        GtkWidget *playlist_grid =
            find_by_name(s->library_page, "library-playlists-grid");
        GtkWidget *history_grid =
            find_by_name(s->library_page, "library-history-grid");
        check(s, "library exposes history and playlist sections",
              history_grid != NULL && playlist_grid != NULL);

        GtkWidget *lib_card =
            find_by_type(playlist_grid, FT_TYPE_VIDEO_CARD);
        check(s, "library playlists render as 16:9 video cards",
              lib_card != NULL);
        if (lib_card) {
            GtkWidget *lib_thumb = find_by_css(lib_card, "ft-card-thumb");
            gint lw = 0, lh = 0;
            if (lib_thumb)
                gtk_widget_get_size_request(lib_thumb, &lw, &lh);
            check(s, "library card reserves the same 16:9 thumbnail cell",
                  lib_thumb != NULL && lw >= 160 && lh >= 90 &&
                  lw * 9 == lh * 16);

            GtkWidget *lib_badge =
                find_by_css(lib_card, "ft-duration-badge");
            check(s, "library playlist card shows the ≡ N Videos badge",
                  lib_badge != NULL && gtk_widget_get_visible(lib_badge) &&
                  g_str_has_prefix(
                      gtk_label_get_text(GTK_LABEL(lib_badge)), "≡") &&
                  g_strstr_len(gtk_label_get_text(GTK_LABEL(lib_badge)),
                               -1, "Video") != NULL);
        }

        /* Saved playlists: Bangla/local educational channels first, known
         * English channels (Khan Academy, MIT OCW, Organic Chemistry Tutor)
         * last.  Check the rendered order, not just the helper. */
        GPtrArray *lib_cards = g_ptr_array_new();
        collect_by_type(playlist_grid, FT_TYPE_VIDEO_CARD, lib_cards);
        gboolean seen_english = FALSE, english_last = TRUE;
        guint local_cards = 0;
        for (guint i = 0; i < lib_cards->len; i++) {
            FtVideo *lv = ft_video_card_get_video(
                FT_VIDEO_CARD(g_ptr_array_index(lib_cards, i)));
            const gchar *cn = lv ? lv->channel_name : NULL;
            gboolean english = cn &&
                (g_strcmp0(cn, "Khan Academy") == 0 ||
                 g_strcmp0(cn, "MIT OCW") == 0 ||
                 g_strcmp0(cn, "The Organic Chemistry Tutor") == 0);
            if (english) {
                seen_english = TRUE;
            } else {
                local_cards++;
                if (seen_english)
                    english_last = FALSE;
            }
        }
        check(s, "saved playlists place English channels last",
              seen_english && english_last && local_cards > 0);
        g_ptr_array_unref(lib_cards);
        break;
    }

    case 5: {
        /* Pick a playlist long enough to overflow the 360 px queue panel so
         * the auto-scroll regression check in step 11 has a real range. */
        FtPlaylist *p = pick_playlist(app, 20);
        check(s, "built-in catalog has a playlist with >= 20 videos", p != NULL);
        if (p) {
            /* Open deep in the playlist so the initial sidebar build has to
             * scroll, not just highlight the first visible row. */
            FtVideo *open = g_list_nth_data(p->videos, 10);
            if (!open)
                open = p->videos->data;
            s->playlist_video_a = g_strdup(open->id);
            s->playlist_video_b = g_strdup(((FtVideo *)p->videos->next->data)->id);
            ft_app_set_selected_playlist(app, ft_playlist_copy(p));
        }
        app->active_view = FT_VIEW_PLAYLIST_DETAIL;
        ft_app_render(app);

        s->playlist_page = app->view_pages[FT_VIEW_PLAYLIST_DETAIL];
        check(s, "playlist page created", s->playlist_page != NULL);
        check(s, "playlist is visible",
              g_strcmp0(visible_page(app), "playlist") == 0);
        GtkWidget *pl_grid = find_by_type(s->playlist_page, GTK_TYPE_FLOW_BOX);
        check(s, "playlist detail uses a 5-column card grid",
              pl_grid != NULL && GTK_IS_FLOW_BOX(pl_grid) &&
              gtk_flow_box_get_max_children_per_line(
                  GTK_FLOW_BOX(pl_grid)) == 5 &&
              gtk_flow_box_get_homogeneous(GTK_FLOW_BOX(pl_grid)) &&
              count_by_type(pl_grid, FT_TYPE_VIDEO_CARD) >= 2);
        break;
    }

    case 6: {
        FtPlaylist *sel = app->selected_playlist;
        check(s, "playlist context survives navigation", sel != NULL &&
              g_strcmp0(visible_page(app), "playlist") == 0);

        if (sel && sel->videos) {
            FtVideo *a = NULL;
            for (GList *l = sel->videos; l; l = l->next) {
                if (g_strcmp0(((FtVideo *)l->data)->id,
                              s->playlist_video_a) == 0) {
                    a = l->data;
                    break;
                }
            }
            if (!a)
                a = sel->videos->data;
            ft_app_set_watch_video(app, ft_video_copy(a));
        }
        app->active_view = FT_VIEW_WATCH;
        ft_app_render(app);

        s->watch_page = app->view_pages[FT_VIEW_WATCH];
        check(s, "watch page created", s->watch_page != NULL);
        check(s, "watch is visible", g_strcmp0(visible_page(app), "watch") == 0);

        s->queue_rows_before = count_css(s->watch_page, "ft-queue-row");
        check(s, "playlist queue rendered in the sidebar",
              s->queue_rows_before >= 2);

        /* M-8: playlist playback controls live in the queue panel. */
        GtkWidget *autoplay_btn = find_button_label(s->watch_page, "Autoplay");
        GtkWidget *repeat_btn = find_button_label(s->watch_page, "Repeat");
        GtkWidget *shuffle_btn = find_button_label(s->watch_page, "Shuffle");
        check(s, "playlist queue exposes autoplay/repeat/shuffle controls",
              autoplay_btn != NULL && repeat_btn != NULL &&
              shuffle_btn != NULL &&
              GTK_IS_TOGGLE_BUTTON(autoplay_btn) &&
              GTK_IS_TOGGLE_BUTTON(repeat_btn) &&
              GTK_IS_TOGGLE_BUTTON(shuffle_btn));
        if (repeat_btn && shuffle_btn &&
            GTK_IS_TOGGLE_BUTTON(repeat_btn) &&
            GTK_IS_TOGGLE_BUTTON(shuffle_btn)) {
            gboolean old_repeat = app->playlist_repeat;
            gboolean old_shuffle = app->playlist_shuffle;
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(repeat_btn),
                                         !old_repeat);
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(shuffle_btn),
                                         !old_shuffle);
            check(s, "repeat/shuffle toggles update playlist flags",
                  app->playlist_repeat == !old_repeat &&
                  app->playlist_shuffle == !old_shuffle);
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(repeat_btn),
                                         old_repeat);
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(shuffle_btn),
                                         old_shuffle);
        }

        /* The sidebar must be a non-expanding 360 px column with compact
         * rows. */
        GtkWidget *watch_sidebar = find_by_css(s->watch_page, "ft-sidebar");
        gint sidebar_w = 0, sidebar_h = 0;
        if (watch_sidebar)
            gtk_widget_get_size_request(watch_sidebar,
                                        &sidebar_w, &sidebar_h);
        check(s, "watch sidebar is fixed at 360 px",
              watch_sidebar != NULL && sidebar_w == 360 &&
              !gtk_widget_get_hexpand(watch_sidebar));

        GtkWidget *queue_row = find_by_css(s->watch_page, "ft-queue-row");
        check(s, "Up Next rows use the pointing-hand cursor",
              queue_row && gtk_widget_get_cursor(queue_row) != NULL);
        GtkWidget *queue_thumb = queue_row
            ? find_by_css(queue_row, "ft-thumb") : NULL;
        gint qtw = 0, qth = 0;
        if (queue_thumb)
            gtk_widget_get_size_request(queue_thumb, &qtw, &qth);
        check(s, "sidebar rows use 120x68 thumbnails",
              queue_thumb != NULL && qtw == 120 && qth == 68);

        /* Playlist-aware "Up next": playlist order, active row */
        GPtrArray *qrows = g_ptr_array_new();
        collect_css(s->watch_page, "ft-queue-row", qrows);
        guint active_rows = 0;
        gboolean order_ok = sel != NULL &&
            qrows->len == g_list_length(sel->videos);
        gboolean active_ok = FALSE;
        GList *plv = sel ? sel->videos : NULL;
        for (guint i = 0; i < qrows->len; i++, plv = plv ? plv->next : NULL) {
            GtkWidget *row = g_ptr_array_index(qrows, i);
            const gchar *qid = g_object_get_data(G_OBJECT(row), "queue-id");
            gboolean active = gtk_widget_has_css_class(row, "ft-queue-active");
            if (active)
                active_rows++;
            if (!plv || g_strcmp0(qid, ((FtVideo *)plv->data)->id) != 0)
                order_ok = FALSE;
            if (qid && app->watch_video &&
                g_strcmp0(qid, app->watch_video->id) == 0)
                active_ok = active;
        }
        check(s, "playlist queue keeps the playlist video order", order_ok);
        check(s, "exactly one queue row is highlighted", active_rows == 1);
        check(s, "the highlighted queue row is the playing video", active_ok);
        g_ptr_array_unref(qrows);

        GtkWidget *video_overlay =
            find_by_css(s->watch_page, "ft-player-overlay");
        GtkWidget *watch_title = find_by_css(s->watch_page, "ft-watch-title");
        GtkWidget *channel_row = find_by_css(s->watch_page, "ft-channel-row");
        GtkWidget *watch_desc = find_by_css(s->watch_page, "ft-desc");
        check(s, "description toggle uses the pointing-hand cursor",
              watch_desc && gtk_widget_get_cursor(watch_desc) != NULL);
        GtkWidget *main_box = watch_title
            ? gtk_widget_get_parent(watch_title) : NULL;
        check(s, "watch page stacks player, title, channel row, description",
              video_overlay && watch_title && channel_row && watch_desc &&
              main_box &&
              gtk_widget_get_parent(video_overlay) == main_box &&
              gtk_widget_get_parent(channel_row) == main_box &&
              gtk_widget_get_parent(watch_desc) == main_box &&
              child_index(main_box, video_overlay) <
                  child_index(main_box, watch_title) &&
              child_index(main_box, watch_title) <
                  child_index(main_box, channel_row) &&
              child_index(main_box, channel_row) <
                  child_index(main_box, watch_desc));

        /* Only the channel name is shown, centred beside the avatar. */
        check(s, "watch channel row has no Subscribed label",
              channel_row &&
              find_button_label(channel_row, "Subscribed") == NULL);
        GtkWidget *watch_channel_name = NULL;
        for (GtkWidget *c = channel_row
                 ? gtk_widget_get_first_child(channel_row) : NULL;
             c; c = gtk_widget_get_next_sibling(c)) {
            if (GTK_IS_LABEL(c) &&
                !gtk_widget_has_css_class(c, "ft-avatar")) {
                watch_channel_name = c;
                break;
            }
        }
        check(s, "watch channel name is vertically centred beside the avatar",
              watch_channel_name != NULL &&
              gtk_widget_get_valign(watch_channel_name) == GTK_ALIGN_CENTER &&
              app->watch_video &&
              g_strcmp0(gtk_label_get_text(GTK_LABEL(watch_channel_name)),
                        app->watch_video->channel_name) == 0);

        gchar *initials = ft_avatar_initials("OnnoRokom Pathshala");
        check(s, "avatar initials use the first two words", 
              g_strcmp0(initials, "OP") == 0);
        g_free(initials);

        initials = ft_avatar_initials("লিমিটের অস্তিত্ব");
        check(s, "Bengali channel names produce valid UTF-8 initials",
              initials && *initials &&
              g_utf8_validate(initials, -1, NULL) &&
              g_strcmp0(initials, "??") != 0);
        g_free(initials);

        GtkWidget *watch_avatar = find_by_css(s->watch_page, "ft-avatar");
        gchar *want_initials = ft_avatar_initials(
            app->watch_video ? app->watch_video->channel_name : NULL);
        check(s, "watch avatar matches the channel name, not \"??\"",
              watch_avatar && GTK_IS_LABEL(watch_avatar) &&
              g_strcmp0(gtk_label_get_text(GTK_LABEL(watch_avatar)),
                        want_initials) == 0 &&
              g_strcmp0(gtk_label_get_text(GTK_LABEL(watch_avatar)),
                        "??") != 0);
        g_free(want_initials);

        GtkWidget *quality_btn = find_by_css(s->watch_page, "ft-quality-btn");
        GPtrArray *quality_rows = g_ptr_array_new();
        if (quality_btn && GTK_IS_MENU_BUTTON(quality_btn)) {
            GtkWidget *pop = GTK_WIDGET(
                gtk_menu_button_get_popover(GTK_MENU_BUTTON(quality_btn)));
            collect_css(pop, "ft-quality-row", quality_rows);
        }
        static const gchar *quality_labels[4] = {
            "1080p", "720p", "480p", "360p",
        };
        gboolean labels_ok = quality_rows->len == 4;
        for (guint i = 0; labels_ok && i < quality_rows->len; i++) {
            GtkWidget *lbl =
                find_first_label(g_ptr_array_index(quality_rows, i));
            labels_ok = lbl && GTK_IS_LABEL(lbl) &&
                g_strcmp0(gtk_label_get_text(GTK_LABEL(lbl)),
                          quality_labels[i]) == 0;
        }
        check(s, "quality menu exposes 1080p/720p/480p/360p rows",
              quality_btn != NULL && quality_rows->len == 4 && labels_ok);

        gboolean quality_cursors =
            quality_btn && gtk_widget_get_cursor(quality_btn) != NULL;
        for (guint i = 0; i < quality_rows->len; i++)
            quality_cursors = quality_cursors &&
                gtk_widget_get_cursor(g_ptr_array_index(quality_rows, i)) !=
                    NULL;
        check(s, "quality menu and rows use the pointing-hand cursor",
              quality_cursors);
        g_ptr_array_unref(quality_rows);

        /* Thumbnails request the sharpest available source */
        gchar *t_mq = ft_thumb_best_url(
            "DWCUCsXoMQc",
            "https://i.ytimg.com/vi/DWCUCsXoMQc/mqdefault.jpg");
        gchar *t_def = ft_thumb_best_url(
            "DWCUCsXoMQc",
            "https://i.ytimg.com/vi/DWCUCsXoMQc/default.jpg");
        gchar *t_missing = ft_thumb_best_url("DWCUCsXoMQc", NULL);
        check(s, "mqdefault/default thumbnails upgrade to maxresdefault",
              g_strcmp0(t_mq,
                  "https://i.ytimg.com/vi/DWCUCsXoMQc/maxresdefault.jpg") == 0 &&
              g_strcmp0(t_def,
                  "https://i.ytimg.com/vi/DWCUCsXoMQc/maxresdefault.jpg") == 0);
        check(s, "thumbnails without a URL resolve to maxresdefault",
              g_strcmp0(t_missing,
                  "https://i.ytimg.com/vi/DWCUCsXoMQc/maxresdefault.jpg") == 0);
        g_free(t_mq);
        g_free(t_def);
        g_free(t_missing);

        /* YouTube answers a missing maxresdefault with a 200 OK 120x90 grey
         * placeholder.  The loader must reject it by source dimensions and
         * delete it from the cache, otherwise the real hqdefault is never
         * fetched and the card stays grey forever. */
        gchar *thumb_dir = g_dir_make_tmp("ft-thumb-test-XXXXXX", NULL);
        gchar *tiny_path = thumb_dir
            ? g_build_filename(thumb_dir, "tiny.jpg", NULL) : NULL;
        gchar *mq_path = thumb_dir
            ? g_build_filename(thumb_dir, "mq.jpg", NULL) : NULL;
        gchar *real_path = thumb_dir
            ? g_build_filename(thumb_dir, "real.jpg", NULL) : NULL;
        GdkPixbuf *tiny = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, 120, 90);
        GdkPixbuf *mq = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, 320, 180);
        GdkPixbuf *real = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, 480, 360);
        gboolean tiny_saved = FALSE, mq_saved = FALSE, real_saved = FALSE;
        if (tiny_path && mq_path && real_path && tiny && mq && real) {
            gdk_pixbuf_fill(tiny, 0x808080ff);
            gdk_pixbuf_fill(mq, 0x228855ff);
            gdk_pixbuf_fill(real, 0x336699ff);
            tiny_saved = gdk_pixbuf_save(tiny, tiny_path, "jpeg", NULL,
                                         "quality", "80", NULL);
            mq_saved = gdk_pixbuf_save(mq, mq_path, "jpeg", NULL,
                                       "quality", "80", NULL);
            real_saved = gdk_pixbuf_save(real, real_path, "jpeg", NULL,
                                         "quality", "80", NULL);
        }
        check(s, "cached 120x90 placeholder is rejected",
              tiny_saved && !ft_thumb_cache_entry_usable(tiny_path));
        check(s, "cached mqdefault fallback is accepted",
              mq_saved && ft_thumb_cache_entry_usable(mq_path));
        check(s, "cached hqdefault artwork is accepted",
              real_saved && ft_thumb_cache_entry_usable(real_path));
        if (tiny) g_object_unref(tiny);
        if (mq) g_object_unref(mq);
        if (real) g_object_unref(real);
        if (tiny_path) g_unlink(tiny_path);
        if (mq_path) g_unlink(mq_path);
        if (real_path) g_unlink(real_path);
        if (thumb_dir) g_rmdir(thumb_dir);
        g_free(tiny_path);
        g_free(mq_path);
        g_free(real_path);
        g_free(thumb_dir);

        GtkWidget *controls = find_by_css(s->watch_page, "ft-controls-bar");
        check(s, "player has a centre play button",
              find_by_css(s->watch_page, "ft-center-play") != NULL);
        GtkWidget *volume_scale =
            find_by_css(s->watch_page, "ft-volume-scale");
        check(s, "player has a volume slider", volume_scale != NULL);
        check(s, "volume slider uses the pointing-hand cursor",
              volume_scale && gtk_widget_get_cursor(volume_scale) != NULL);
        check(s, "player transport has CC and quality menu buttons",
              controls != NULL &&
              count_by_type(controls, GTK_TYPE_MENU_BUTTON) >= 2);
        GtkWidget *speed_btn = find_by_css(s->watch_page, "ft-speed-btn");
        check(s, "player exposes a playback speed menu",
              speed_btn && GTK_IS_MENU_BUTTON(speed_btn) &&
              gtk_menu_button_get_child(GTK_MENU_BUTTON(speed_btn)) != NULL);
        check(s, "player exposes a subtitles menu",
              find_by_css(s->watch_page, "ft-cc-btn") != NULL);
        GtkWidget *retry_btn = find_by_css(s->watch_page, "ft-retry-btn");
        check(s, "player has a hidden retry control for failed loads",
              retry_btn != NULL && !gtk_widget_get_visible(retry_btn));

        /* Seek while paused (no stream loaded yet -> player ignores it). */
        rc = ft_app_debug_render_body_count();
        FtSeekbar *bar = FT_SEEKBAR(find_by_type(s->watch_page, FT_TYPE_SEEKBAR));
        check(s, "seekbar exists", bar != NULL);
        check(s, "seekbar uses the pointing-hand cursor",
              bar && gtk_widget_get_cursor(GTK_WIDGET(bar)) != NULL);
        gint64 t0 = g_get_monotonic_time();
        if (bar)
            g_signal_emit_by_name(bar, "seek-requested", 30.0);
        gint64 seek_us = g_get_monotonic_time() - t0;
        g_print("SMOKE timing  seek-requested handler %" G_GINT64_FORMAT " us\n",
                seek_us);
        check(s, "seek handler did not rebuild the page",
              ft_app_debug_render_body_count() == rc);
        check(s, "seek handler returned promptly on the main thread",
              seek_us < 50000);
        check(s, "watch page pointer retained after seek",
              app->view_pages[FT_VIEW_WATCH] == s->watch_page);

        /* Description toggle through the real gesture handler. */
        rc = ft_app_debug_render_body_count();
        GtkWidget *desc_box = find_by_css(s->watch_page, "ft-desc");
        check(s, "description box exists", desc_box != NULL);
        GtkWidget *desc_label = desc_box
            ? gtk_widget_get_first_child(desc_box) : NULL;
        check(s, "description label exists",
              desc_label != NULL && GTK_IS_LABEL(desc_label));
        if (desc_label)
            s->desc_lines_before = gtk_label_get_lines(GTK_LABEL(desc_label));

        gboolean emitted = FALSE;
        gint64 desc_t0 = g_get_monotonic_time();
        if (desc_box) {
            GListModel *controllers = gtk_widget_observe_controllers(desc_box);
            guint n = g_list_model_get_n_items(controllers);
            for (guint i = 0; i < n; i++) {
                GObject *o = g_list_model_get_item(controllers, i);
                if (GTK_IS_GESTURE_CLICK(o)) {
                    g_signal_emit_by_name(o, "pressed", 1, 4.0, 4.0);
                    emitted = TRUE;
                    g_object_unref(o);
                    break;
                }
                g_object_unref(o);
            }
            g_object_unref(controllers);
        }
        gint64 desc_us = g_get_monotonic_time() - desc_t0;
        g_print("SMOKE timing  description toggle %" G_GINT64_FORMAT " us\n",
                desc_us);
        check(s, "description gesture emitted", emitted);
        check(s, "description toggle did not rebuild the page",
              ft_app_debug_render_body_count() == rc);
        check(s, "description toggle returned promptly on the main thread",
              desc_us < 50000);
        if (desc_label && GTK_IS_LABEL(desc_label))
            check(s, "description label expanded in place",
                  gtk_label_get_lines(GTK_LABEL(desc_label)) !=
                  s->desc_lines_before);
        break;
    }

    case 7: {
        s->scroll_wait = 0;
        check(s, "queue auto-scrolls the initially opened video to the top",
              queue_active_row_at_top(s->watch_page));

        FtSeekbar *scrub_bar = FT_SEEKBAR(
            find_by_type(s->watch_page, FT_TYPE_SEEKBAR));
        check(s, "seekbar survives until the page is laid out",
              scrub_bar != NULL);

        if (scrub_bar) {
            guint marks = smoke_seek_emissions;
            gulong seek_handler = g_signal_connect(
                scrub_bar, "seek-requested",
                G_CALLBACK(smoke_count_seek), NULL);

            ft_seekbar_set_duration(scrub_bar, 100.0);
            ft_seekbar_set_position(scrub_bar, 10.0);

            GtkGestureClick *click = NULL;
            GtkEventControllerMotion *motion = NULL;
            GListModel *controllers =
                gtk_widget_observe_controllers(GTK_WIDGET(scrub_bar));
            guint n = g_list_model_get_n_items(controllers);
            for (guint i = 0; i < n; i++) {
                GObject *o = g_list_model_get_item(controllers, i);
                if (!click && GTK_IS_GESTURE_CLICK(o))
                    click = GTK_GESTURE_CLICK(o);
                else if (!motion && GTK_IS_EVENT_CONTROLLER_MOTION(o))
                    motion = GTK_EVENT_CONTROLLER_MOTION(o);
                g_object_unref(o);
            }
            g_object_unref(controllers);
            check(s, "seekbar has click and motion controllers",
                  click != NULL && motion != NULL);

            gint bar_w = gtk_widget_get_width(GTK_WIDGET(scrub_bar));
            g_print("SMOKE timing  seekbar allocated width=%d\n", bar_w);
            check(s, "seekbar is allocated in the visible watch page",
                  bar_w > 40);

            if (click && motion && bar_w > 40) {
                g_signal_emit_by_name(motion, "leave");
                check(s, "leaving the seekbar does not seek",
                      smoke_seek_emissions == marks);

                gdouble pad = 6, usable = bar_w - 12;
                gdouble x75 = pad + usable * 0.75;
                gdouble x25 = pad + usable * 0.25;
                gdouble x60 = pad + usable * 0.60;

                /* Hover timestamp: an overlay pill, not text drawn inside the
                 * 40 px seekbar (that text was clipped at the top edge). */
                GtkWidget *pill = find_by_css(s->watch_page,
                                              "ft-seek-hover-pill");
                GtkWidget *bar = find_by_css(s->watch_page,
                                             "ft-controls-bar");
                GtkWidget *overlay = find_by_css(s->watch_page,
                                                 "ft-player-overlay");
                check(s, "seek hover pill exists", pill != NULL);

                g_signal_emit_by_name(motion, "motion", x75, 20.0);
                check(s, "hovering reveals the seek timestamp pill",
                      pill && gtk_widget_get_visible(pill));
                check(s, "seek timestamp pill shows the hovered time",
                      pill && g_strcmp0(
                          gtk_label_get_text(GTK_LABEL(pill)), "1:15") == 0);
                if (pill && bar && overlay) {
                    gint min_w = 0, nat_w = 0;
                    gtk_widget_measure(pill, GTK_ORIENTATION_HORIZONTAL, -1,
                                       &min_w, &nat_w, NULL, NULL);
                    /* measure() includes the pill's own placement margins. */
                    gint pill_w = MAX(min_w, nat_w) -
                        gtk_widget_get_margin_start(pill) -
                        gtk_widget_get_margin_end(pill);
                    gint x = gtk_widget_get_margin_start(pill);
                    gint overlay_w = gtk_widget_get_width(overlay);
                    gint overlay_h = gtk_widget_get_height(overlay);
                    check(s, "seek timestamp pill fits inside the player",
                          x >= 0 && pill_w > 0 && x + pill_w <= overlay_w);

                    graphene_point_t bar_pt;
                    if (gtk_widget_compute_point(
                            bar, overlay,
                            &GRAPHENE_POINT_INIT(0.0f, 0.0f), &bar_pt)) {
                        gint pill_bottom = overlay_h -
                            gtk_widget_get_margin_bottom(pill);
                        check(s, "seek timestamp pill floats above the bar",
                              pill_bottom <= (gint)bar_pt.y);
                    }
                }
                g_signal_emit_by_name(motion, "leave");
                check(s, "leaving hides the seek timestamp pill",
                      pill && !gtk_widget_get_visible(pill));

                g_signal_emit_by_name(click, "pressed", 1, x75, 20.0);
                check(s, "pressing previews the playhead without seeking",
                      smoke_seek_emissions == marks);
                check(s, "press moves the previewed playhead to 75%",
                      fabs(ft_seekbar_get_position(scrub_bar) - 75.0) < 2.0);

                g_signal_emit_by_name(click, "released", 1, x75, 20.0);
                check(s, "releasing commits exactly one seek",
                      smoke_seek_emissions == marks + 1);
                check(s, "release seek lands near 75% of the duration",
                      fabs(smoke_last_seek_seconds - 75.0) < 2.0);

                g_signal_emit_by_name(click, "pressed", 1, x25, 20.0);
                guint after_press = smoke_seek_emissions;
                check(s, "second press still does not seek",
                      after_press == marks + 1);
                g_signal_emit_by_name(motion, "motion", x60, 20.0);
                check(s, "dragging previews without emitting seeks",
                      smoke_seek_emissions == after_press);
                check(s, "dragging moves the drawn playhead locally",
                      fabs(ft_seekbar_get_position(scrub_bar) - 60.0) < 2.0);
                g_signal_emit_by_name(click, "released", 1, x60, 20.0);
                check(s, "release after a drag emits exactly one seek",
                      smoke_seek_emissions == after_press + 1);
                check(s, "drag seek lands near the release position",
                      fabs(smoke_last_seek_seconds - 60.0) < 2.0);

                guint before_cancel = smoke_seek_emissions;
                g_signal_emit_by_name(click, "pressed", 1, x25, 20.0);
                guint after_cancel_press = smoke_seek_emissions;
                g_signal_emit_by_name(motion, "motion", x75, 20.0);
                g_signal_emit_by_name(motion, "leave");
                check(s, "leaving mid-scrub does not seek",
                      smoke_seek_emissions == after_cancel_press);
                g_signal_emit_by_name(click, "released", 1, x75, 20.0);
                check(s, "release after leaving still commits one seek",
                      after_cancel_press == before_cancel &&
                      smoke_seek_emissions == after_cancel_press + 1);
                check(s, "seek after leaving lands near the drag position",
                      fabs(smoke_last_seek_seconds - 75.0) < 2.0);
            }

            g_signal_handler_disconnect(scrub_bar, seek_handler);
            ft_seekbar_set_position(scrub_bar, 0.0);
        }

        GtkWidget *fs_btn = find_by_css(s->watch_page, "ft-fullscreen-btn");
        GtkWidget *watch_sidebar = find_by_css(s->watch_page, "ft-sidebar");
        GtkWidget *revealer = find_by_type(s->watch_page, GTK_TYPE_REVEALER);
        GtkWidget *player_overlay =
            find_by_css(s->watch_page, "ft-player-overlay");
        GtkWidget *controls = find_by_css(s->watch_page, "ft-controls-bar");
        check(s, "fullscreen button exists", fs_btn != NULL);
        check(s, "watch sidebar exists", watch_sidebar != NULL);
        check(s, "player controls live in a revealer over the video",
              revealer != NULL && player_overlay != NULL);
        check(s, "floating control bar is inside the player overlay",
              controls && player_overlay &&
              gtk_widget_is_ancestor(controls, player_overlay));
        check(s, "normal window keeps the floating controls visible",
              revealer && gtk_revealer_get_reveal_child(
                               GTK_REVEALER(revealer)));
        gint normal_overlay_w = player_overlay
            ? gtk_widget_get_width(player_overlay) : 0;
        gint normal_controls_w = controls ? gtk_widget_get_width(controls) : 0;
        check(s, "normal floating controls span the player width",
              normal_overlay_w > 0 &&
              normal_controls_w > normal_overlay_w / 2);
        if (fs_btn) {
            GtkWidget *titlebar =
                gtk_window_get_titlebar(GTK_WINDOW(app->window));

            g_signal_emit_by_name(fs_btn, "clicked");
            check(s, "fullscreen button enters media fullscreen",
                  app->media_fullscreen);
            check(s, "fullscreen hides the window titlebar",
                  titlebar && !gtk_widget_get_visible(titlebar));
            check(s, "fullscreen hides the watch sidebar",
                  watch_sidebar && !gtk_widget_get_visible(watch_sidebar));
            check(s, "fullscreen reveals the floating controls",
                  revealer && gtk_revealer_get_reveal_child(
                                   GTK_REVEALER(revealer)));
            check(s, "watch page pointer retained after entering fullscreen",
                  app->view_pages[FT_VIEW_WATCH] == s->watch_page);

            ft_view_watch_debug_set_motion_enabled(FALSE);
            GtkEventControllerMotion *controls_motion =
                find_motion_controller(controls);
            if (controls_motion)
                g_signal_emit_by_name(controls_motion, "leave");
        }
        break;
    }

    case 8: {
        GtkWidget *revealer = find_by_type(s->watch_page, GTK_TYPE_REVEALER);
        GtkWidget *player_overlay =
            find_by_css(s->watch_page, "ft-player-overlay");

        check(s, "fullscreen controls auto-hide after pointer inactivity",
              revealer && !gtk_revealer_get_reveal_child(
                                GTK_REVEALER(revealer)));
        check(s, "auto-hide also hides the pointer cursor",
              player_overlay &&
              gtk_widget_get_cursor(player_overlay) != NULL);

        /* Pointer motion over the video must bring them straight back. */
        ft_view_watch_debug_set_motion_enabled(TRUE);
        GtkEventControllerMotion *motion =
            find_motion_controller(player_overlay);
        check(s, "player overlay has a motion controller", motion != NULL);
        if (motion) {
            g_signal_emit_by_name(motion, "motion", 40.0, 40.0);
            check(s, "pointer motion reveals the fullscreen controls",
                  revealer && gtk_revealer_get_reveal_child(
                                   GTK_REVEALER(revealer)));
            check(s, "pointer motion restores the cursor",
                  player_overlay &&
                  gtk_widget_get_cursor(player_overlay) == NULL);

            GtkWidget *controls =
                find_by_css(s->watch_page, "ft-controls-bar");
            GtkWidget *seekbar =
                find_by_type(s->watch_page, FT_TYPE_SEEKBAR);
            gint overlay_w = player_overlay
                ? gtk_widget_get_width(player_overlay) : 0;
            gint controls_w = controls ? gtk_widget_get_width(controls) : 0;
            check(s, "floating controls span the player width",
                  overlay_w > 0 && controls_w > overlay_w / 2);
            check(s, "seekbar is inside the floating control bar",
                  seekbar && controls &&
                  gtk_widget_is_ancestor(seekbar, controls));
        }

        /* Hovering the floating bar must keep it up past the timeout.
         * Let the just-revealed bar settle first so a queued pointer-leave
         * from the hidden state cannot cancel the synthetic hover, then keep
         * it hovered longer than the 120 ms smoke auto-hide timeout. */
        GtkWidget *controls = find_by_css(s->watch_page, "ft-controls-bar");
        GtkEventControllerMotion *controls_motion =
            find_motion_controller(controls);
        check(s, "floating control bar has a motion controller",
              controls_motion != NULL);
        g_timeout_add(60, player_hover_enter_cb, s);
        g_timeout_add(350, step_cb, s);
        return G_SOURCE_REMOVE;
    }

    case 9: {
        /* Hover keeps the controls up; leaving restarts the countdown */
        GtkWidget *revealer = find_by_type(s->watch_page, GTK_TYPE_REVEALER);
        GtkWidget *controls = find_by_css(s->watch_page, "ft-controls-bar");
        GtkEventControllerMotion *controls_motion =
            find_motion_controller(controls);

        check(s, "hovering the floating bar keeps the controls visible",
              revealer && gtk_revealer_get_reveal_child(
                               GTK_REVEALER(revealer)));
        if (controls_motion)
            g_signal_emit_by_name(controls_motion, "leave");
        /* Allow extra time for the auto-hide timer under slow sanitizer
         * builds; the normal cadence is 220 ms. */
        g_timeout_add(450, step_cb, s);
        return G_SOURCE_REMOVE;
    }

    case 10: {
        GtkWidget *revealer = find_by_type(s->watch_page, GTK_TYPE_REVEALER);
        GtkWidget *fs_btn = find_by_css(s->watch_page, "ft-fullscreen-btn");
        GtkWidget *watch_sidebar = find_by_css(s->watch_page, "ft-sidebar");

        check(s, "controls hide again after the pointer leaves",
              revealer && !gtk_revealer_get_reveal_child(
                                GTK_REVEALER(revealer)));

        ft_view_watch_debug_set_motion_enabled(TRUE);
        if (fs_btn) {
            GtkWidget *titlebar =
                gtk_window_get_titlebar(GTK_WINDOW(app->window));
            g_signal_emit_by_name(fs_btn, "clicked");
            check(s, "fullscreen button exits media fullscreen",
                  !app->media_fullscreen);
            check(s, "exiting fullscreen restores the titlebar",
                  titlebar && gtk_widget_get_visible(titlebar));
            check(s, "exiting fullscreen restores the watch sidebar",
                  watch_sidebar && gtk_widget_get_visible(watch_sidebar));
            check(s, "exiting fullscreen keeps the controls visible",
                  revealer && gtk_revealer_get_reveal_child(
                                   GTK_REVEALER(revealer)));
            check(s, "watch page pointer retained after fullscreen toggle",
                  app->view_pages[FT_VIEW_WATCH] == s->watch_page);
        }

        rc = ft_app_debug_render_body_count();
        if (s->playlist_video_b) {
            FtVideo *found = NULL;
            if (app->selected_playlist) {
                for (GList *l = app->selected_playlist->videos; l; l = l->next) {
                    FtVideo *v = l->data;
                    if (g_strcmp0(v->id, s->playlist_video_b) == 0) {
                        found = v;
                        break;
                    }
                }
            }
            if (found) {
                gchar *want_title = g_strdup(found->title);
                ft_app_set_watch_video(app, ft_video_copy(found));
                ft_app_refresh(app);

                check(s, "queue switch did not rebuild the page",
                      ft_app_debug_render_body_count() == rc);
                check(s, "watch page pointer retained after switch",
                      app->view_pages[FT_VIEW_WATCH] == s->watch_page);
                GtkWidget *title = find_by_css(s->watch_page, "ft-watch-title");
                check(s, "watch title patched to the new video",
                      title && g_strcmp0(gtk_label_get_text(GTK_LABEL(title)),
                                         want_title) == 0);
                check(s, "queue rows were reused, not duplicated",
                      count_css(s->watch_page, "ft-queue-row") ==
                      s->queue_rows_before);
                g_free(want_title);
            } else {
                check(s, "second playlist video found", FALSE);
            }
        }
        break;
    }

    case 11: {
        s->scroll_wait = 0;
        check(s, "queue auto-scrolls the switched video to the top",
              queue_active_row_at_top(s->watch_page));

        s->isolated_id = app->watch_video && app->watch_video->id
            ? g_strdup(app->watch_video->id) : g_strdup("dQw4w9WgXcQ");
        g_free(app->isolated_video_id);
        app->isolated_video_id = g_strdup(s->isolated_id);
        app->active_view = FT_VIEW_ISOLATED;
        ft_app_render(app);

        s->isolated_page = app->view_pages[FT_VIEW_ISOLATED];
        check(s, "isolated page created", s->isolated_page != NULL);
        check(s, "isolated is visible",
              g_strcmp0(visible_page(app), "isolated") == 0);

        rc = ft_app_debug_render_body_count();
        ft_app_refresh(app);
        check(s, "isolated refresh did not rebuild the page",
              ft_app_debug_render_body_count() == rc);
        break;
    }

    case 12: {
        rc = ft_app_debug_render_body_count();
        app->active_view = FT_VIEW_HOME;
        ft_app_render(app);
        check(s, "return home called the reconciler once",
              ft_app_debug_render_body_count() == rc + 1);
        check(s, "home page pointer retained across the tour",
              app->view_pages[FT_VIEW_HOME] == s->home_page);

        guint pages = 0;
        for (guint i = 0; i <= FT_VIEW_ISOLATED; i++)
            if (app->view_pages[i])
                pages++;
        check(s, "all seven view pages retained", pages == 7);
        check(s, "home grid still has its original cards",
              count_children(s->home_grid) == s->home_children_before);

        g_timeout_add(120, home_layout_cb, s);
        return G_SOURCE_REMOVE;
    }

    default:
        finish(s);
        return G_SOURCE_REMOVE;
    }

    g_timeout_add(220, step_cb, s);
    return G_SOURCE_REMOVE;
}

/* OPENLECTURE_PLAYER_TEST=<video-id>: end-to-end playback check.  The watch
 * page resolves a live stream, the player starts, position advances, pause
 * holds the clock, a real seekbar request moves while paused, and playback
 * resumes. */

typedef struct {
    FtApp *app;
    guint checks;
    guint failures;
    gint64 started_us;
    gint64 last_poll_us;
    gint64 max_poll_gap_us;
    GdkFrameClock *frame_clock;
    gulong frame_paint_id;
    gboolean frame_ready;
    gdouble progress_start;
    gdouble pause_pos;
    gdouble seek_target;
    gdouble switch_pos;
    guint quality_polls;
    guint seek_polls;
    guint resume_polls;
    gint64 seek_started_us;
    gint64 resume_started_us;
    gchar *video_id;
    gint64 cache_probe_us;
    GtkWidget *watch_page;
} PlayerTest;

static gboolean player_test_ready(gpointer user_data);
static gboolean player_test_progress(gpointer user_data);
static gboolean player_test_paused(gpointer user_data);
static gboolean player_test_seeked(gpointer user_data);
static gboolean player_test_resumed(gpointer user_data);
static gboolean player_test_quality_switched(gpointer user_data);

static gboolean
player_check(PlayerTest *s, const gchar *label, gboolean ok)
{
    s->checks++;
    if (!ok)
        s->failures++;
    g_print("PLAYER %s  %s\n", ok ? "PASS" : "FAIL", label);
    return ok;
}

/* Second request for a video that was just resolved must be served from the
 * four-hour memory cache, on an idle, without spawning yt-dlp again. */
static void
player_cache_hit_cb(json_object *result, const gchar *error, gpointer user_data)
{
    PlayerTest *s = user_data;
    gint64 elapsed = g_get_monotonic_time() - s->cache_probe_us;

    player_check(s, "cached resolver returned a format ladder",
                 result != NULL && error == NULL);
    /* The callback runs from a main-loop idle, so this measures scheduling
     * latency too.  A yt-dlp run takes seconds; half a second still proves
     * the answer came from the memory cache. */
    gchar *label = g_strdup_printf(
        "cached resolver answered in %" G_GINT64_FORMAT " us", elapsed);
    player_check(s, label, elapsed < 500000);
    g_free(label);
}

/* The first frame of the newly built watch page includes one-time layout,
 * CSS, text shaping and (on software renderers) pipeline compilation.  Those
 * startup costs are not stream-resolution latency, so start measuring
 * main-loop stalls once the window has actually presented that frame. */
static void
player_first_frame_painted(GdkFrameClock *clock, gpointer user_data)
{
    (void)clock;
    PlayerTest *s = user_data;
    if (s->frame_ready)
        return;
    s->frame_ready = TRUE;
    s->last_poll_us = g_get_monotonic_time();
    s->max_poll_gap_us = 0;
}

static void
player_test_finish(PlayerTest *s)
{
    if (s->checks > 0 && s->failures == 0)
        g_print("PLAYER RESULT  PASS\n");
    else
        g_print("PLAYER RESULT  FAIL\n");
    g_print("PLAYER SUMMARY  checks=%u failures=%u\n", s->checks, s->failures);

    if (s->app && s->app->player)
        ft_player_stop(s->app->player);
    if (s->frame_clock && s->frame_paint_id > 0)
        g_signal_handler_disconnect(s->frame_clock, s->frame_paint_id);
    g_clear_object(&s->frame_clock);
    if (s->app && s->app->app)
        g_application_quit(G_APPLICATION(s->app->app));
    g_free(s->video_id);
    g_free(s);
}

static void
ft_smoke_player_start(FtApp *app, const gchar *video_id)
{
    PlayerTest *s = g_new0(PlayerTest, 1);
    s->app = app;
    s->video_id = g_strdup(video_id);
    s->started_us = g_get_monotonic_time();
    s->last_poll_us = s->started_us;
    if (app->window) {
        GdkFrameClock *clock =
            gtk_widget_get_frame_clock(GTK_WIDGET(app->window));
        if (clock) {
            s->frame_clock = g_object_ref(clock);
            s->frame_paint_id = g_signal_connect(
                clock, "after-paint",
                G_CALLBACK(player_first_frame_painted), s);
        }
    }

    FtVideo *v = ft_video_new();
    v->id = g_strdup(video_id);
    v->title = g_strdup("Player end-to-end check");
    v->channel_name = g_strdup("YouTube");

    ft_app_clear_selected_playlist(app);
    ft_app_set_watch_video(app, v);
    app->active_view = FT_VIEW_WATCH;
    ft_app_render(app);

    s->watch_page = app->view_pages[FT_VIEW_WATCH];
    player_check(s, "watch page built for the player test",
                 s->watch_page != NULL);
    g_print("PLAYER resolving stream for %s\n", video_id);

    g_timeout_add(500, player_test_ready, s);
}

static gboolean
player_test_ready(gpointer user_data)
{
    PlayerTest *s = user_data;
    FtPlayer *p = s->app->player;

    gint64 now = g_get_monotonic_time();
    if (!s->frame_ready &&
        now - s->started_us < 60 * G_USEC_PER_SEC)
        return G_SOURCE_CONTINUE;
    if (!s->frame_ready) {
        s->frame_ready = TRUE;
        s->last_poll_us = now;
        s->max_poll_gap_us = 0;
    }
    gint64 gap = now - s->last_poll_us;
    s->last_poll_us = now;
    if (gap > s->max_poll_gap_us)
        s->max_poll_gap_us = gap;
    if (!p) {
        player_check(s, "player object exists", FALSE);
        player_test_finish(s);
        return G_SOURCE_REMOVE;
    }

    FtPlayerState st = ft_player_get_state(p);
    if (st == FT_PLAYER_ERROR) {
        player_check(s, "stream resolved and player opened", FALSE);
        player_test_finish(s);
        return G_SOURCE_REMOVE;
    }

    if (st != FT_PLAYER_PLAYING) {
        gint64 elapsed = (now - s->started_us) / G_USEC_PER_SEC;
        if (elapsed > 60) {
            player_check(s, "stream resolved and player opened", FALSE);
            player_test_finish(s);
            return G_SOURCE_REMOVE;
        }
        return G_SOURCE_CONTINUE;
    }

    player_check(s, "stream resolved and player is playing", TRUE);

    g_print("PLAYER timing  largest main-loop gap while resolving %" G_GINT64_FORMAT
            " ms\n", s->max_poll_gap_us / 1000);
    player_check(s, "main loop stayed responsive while resolving the stream",
                 s->max_poll_gap_us < (gint64)1500 * 1000);

    player_check(s, "resolved stream is stored in the memory cache",
                 ft_api_stream_cache_has(s->video_id));
    player_check(s, "resolver cache reports at least one entry",
                 ft_api_stream_cache_size() >= 1);

    /* Re-request the same video: this must complete on an idle from the
     * cache callback rather than waiting for another yt-dlp run. */
    s->cache_probe_us = g_get_monotonic_time();
    ft_api_extract_stream_url(s->app, s->video_id, player_cache_hit_cb, s);

    gdouble duration = ft_player_get_duration(p);
    gchar *label = g_strdup_printf("player reports a real duration (%.1fs)",
                                   duration);
    player_check(s, label, duration > 0);
    g_free(label);

    s->progress_start = ft_player_get_position(p);
    const gchar *hold = g_getenv("OPENLECTURE_PLAYER_HOLD");
    guint hold_ms = hold ? (guint)MAX(1000, atoi(hold) * 1000) : 2500;
    g_timeout_add(hold_ms, player_test_progress, s);
    return G_SOURCE_REMOVE;
}

static gboolean
player_test_progress(gpointer user_data)
{
    PlayerTest *s = user_data;
    FtPlayer *p = s->app->player;

    gdouble pos = ft_player_get_position(p);
    gchar *label = g_strdup_printf(
        "position advanced while playing (%.1fs -> %.1fs)",
        s->progress_start, pos);
    player_check(s, label, pos > s->progress_start + 0.5);
    g_free(label);

    ft_player_pause(p);
    s->pause_pos = ft_player_get_position(p);
    s->seek_target = CLAMP(ft_player_get_duration(p) * 0.25, 5.0, 30.0);

    g_timeout_add(700, player_test_paused, s);
    return G_SOURCE_REMOVE;
}

static gboolean
player_test_paused(gpointer user_data)
{
    PlayerTest *s = user_data;
    FtPlayer *p = s->app->player;

    player_check(s, "player is paused",
                 ft_player_get_state(p) == FT_PLAYER_PAUSED);

    gdouble pos = ft_player_get_position(p);
    gchar *label = g_strdup_printf(
        "paused position is stable (%.1fs vs %.1fs)", s->pause_pos, pos);
    player_check(s, label, fabs(pos - s->pause_pos) < 0.5);
    g_free(label);

    guint rc = ft_app_debug_render_body_count();
    FtSeekbar *bar = FT_SEEKBAR(find_by_type(s->watch_page, FT_TYPE_SEEKBAR));
    player_check(s, "watch page exposes its seekbar", bar != NULL);
    gint64 t0 = g_get_monotonic_time();
    if (bar)
        g_signal_emit_by_name(bar, "seek-requested", s->seek_target);
    gint64 seek_us = g_get_monotonic_time() - t0;
    g_print("PLAYER timing  paused seek handler %" G_GINT64_FORMAT " us\n",
            seek_us);
    player_check(s, "paused seek handler returned promptly",
                 seek_us < 50000);
    player_check(s, "seek while paused did not rebuild the page",
                 ft_app_debug_render_body_count() == rc);
    player_check(s, "watch page pointer retained after paused seek",
                 s->app->view_pages[FT_VIEW_WATCH] == s->watch_page);

    s->seek_polls = 0;
    s->seek_started_us = g_get_monotonic_time();
    g_timeout_add(150, player_test_seeked, s);
    return G_SOURCE_REMOVE;
}

static gboolean
player_test_seeked(gpointer user_data)
{
    PlayerTest *s = user_data;
    FtPlayer *p = s->app->player;

    gdouble pos = ft_player_get_position(p);

    /* A paused seek still has to negotiate a fresh HTTP range with the CDN,
     * so poll for it instead of assuming a fixed deadline. */
    if (fabs(pos - s->seek_target) >= 0.8 && s->seek_polls++ < 50) {
        g_timeout_add(100, player_test_seeked, s);
        return G_SOURCE_REMOVE;
    }

    gint64 settle_ms = (g_get_monotonic_time() - s->seek_started_us) / 1000;
    g_print("PLAYER timing  paused seek settled after %" G_GINT64_FORMAT
            " ms at %.1fs\n", settle_ms, pos);
    gchar *label = g_strdup_printf("paused seek moved to %.1fs (wanted %.1fs)",
                                   pos, s->seek_target);
    player_check(s, label, fabs(pos - s->seek_target) < 0.8);
    g_free(label);

    player_check(s, "player is still paused after seeking",
                 ft_player_get_state(p) == FT_PLAYER_PAUSED);

    s->resume_started_us = g_get_monotonic_time();
    ft_player_play(p);
    g_timeout_add(1800, player_test_resumed, s);
    return G_SOURCE_REMOVE;
}

static gboolean
player_test_resumed(gpointer user_data)
{
    PlayerTest *s = user_data;
    FtPlayer *p = s->app->player;

    if (s->resume_polls == 0) {
        player_check(s, "playback resumed",
                     ft_player_get_state(p) == FT_PLAYER_PLAYING);
        gint64 resumed_ms =
            (g_get_monotonic_time() - s->resume_started_us) / 1000;
        g_print("PLAYER timing  resumed callback after %" G_GINT64_FORMAT
                " ms\n", resumed_ms);
    }

    /* A backward seek starts at the preceding keyframe and the decoder skips
     * to the requested time.  On a CDN that delivers near real time that
     * pre-roll can take several seconds, so poll for the first advanced
     * position instead of failing on a fixed 1.8 s deadline. */
    gdouble pos = ft_player_get_position(p);
    if (pos <= s->seek_target + 0.2 && s->resume_polls++ < 150) {
        g_timeout_add(100, player_test_resumed, s);
        return G_SOURCE_REMOVE;
    }

    gint64 observed_ms = (g_get_monotonic_time() - s->resume_started_us) / 1000;
    g_print("PLAYER timing  resume advanced after %" G_GINT64_FORMAT
            " ms\n", observed_ms);
    gchar *label = g_strdup_printf(
        "position advances after resuming from %.1fs (now %.1fs)",
        s->seek_target, pos);
    player_check(s, label, pos > s->seek_target + 0.2);
    g_free(label);

    ft_view_watch_focus_player(s->app);
    gboolean key_ok = ft_view_watch_handle_key(s->app, GDK_KEY_k);
    player_check(s, "k is consumed while watching", key_ok);
    player_check(s, "k pauses playback",
                 ft_player_get_state(p) == FT_PLAYER_PAUSED);

    key_ok = ft_view_watch_handle_key(s->app, GDK_KEY_space);
    player_check(s, "Space is consumed while watching", key_ok);
    player_check(s, "Space resumes playback",
                 ft_player_get_state(p) == FT_PLAYER_PLAYING);

    /* Live quality switch: 1080p -> 720p, no restart from 0:00 */
    GtkWidget *quality_btn = find_by_css(s->watch_page, "ft-quality-btn");
    GtkWidget *row_720 = NULL;
    if (quality_btn && GTK_IS_MENU_BUTTON(quality_btn)) {
        GtkWidget *pop = GTK_WIDGET(
            gtk_menu_button_get_popover(GTK_MENU_BUTTON(quality_btn)));
        GPtrArray *rows = g_ptr_array_new();
        collect_css(pop, "ft-quality-row", rows);
        for (guint i = 0; i < rows->len; i++) {
            GtkWidget *btn = g_ptr_array_index(rows, i);
            if (GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn),
                                                  "quality-height")) == 720 &&
                gtk_widget_get_sensitive(btn)) {
                row_720 = btn;
                break;
            }
        }
        g_ptr_array_unref(rows);
    }
    player_check(s, "720p quality option is available", row_720 != NULL);
    if (row_720) {
        s->switch_pos = ft_player_get_position(p);
        g_print("PLAYER switching quality at %.1fs\n", s->switch_pos);
        g_signal_emit_by_name(row_720, "clicked");
        s->quality_polls = 0;
        g_timeout_add(700, player_test_quality_switched, s);
        return G_SOURCE_REMOVE;
    }

    player_test_finish(s);
    return G_SOURCE_REMOVE;
}

static gboolean
player_test_quality_switched(gpointer user_data)
{
    PlayerTest *s = user_data;
    FtPlayer *p = s->app->player;
    s->quality_polls++;

    FtPlayerState st = ft_player_get_state(p);
    if (st == FT_PLAYER_PLAYING && p->video_height == 720) {
        gdouble pos = ft_player_get_position(p);
        /* The seek back to the pre-switch position is handed to the decode
         * thread by on_player_ready(); give it a few polls to run so this
         * check cannot race the first frame of the new stream. */
        if (pos > s->switch_pos - 1.0) {
            gchar *label = g_strdup_printf(
                "quality switch kept the position (%.1fs -> %.1fs)",
                s->switch_pos, pos);
            player_check(s, label, TRUE);
            g_free(label);
            player_check(s, "quality switch selected the 720p stream",
                         p->video_height == 720 && p->video_width > 0);
            player_check(s, "720p playback still uses split audio",
                         p->audio_fmt_ctx != NULL);
            player_test_finish(s);
            return G_SOURCE_REMOVE;
        }
        if (s->quality_polls >= 8) {
            gchar *label = g_strdup_printf(
                "quality switch kept the position (%.1fs -> %.1fs)",
                s->switch_pos, pos);
            player_check(s, label, FALSE);
            g_free(label);
            player_test_finish(s);
            return G_SOURCE_REMOVE;
        }
        return G_SOURCE_CONTINUE;
    }

    if (st == FT_PLAYER_ERROR || s->quality_polls >= 40) {
        gchar *label = g_strdup_printf(
            "quality switch reached 720p (state=%d, %dx%d)",
            (gint)st, p->video_width, p->video_height);
        player_check(s, label, FALSE);
        g_free(label);
        player_test_finish(s);
        return G_SOURCE_REMOVE;
    }

    return G_SOURCE_CONTINUE;
}

/* OPENLECTURE_EARLY_PLAY_TEST=1: presses play before the stream has opened. */

typedef struct {
    FtApp *app;
    guint checks;
    guint failures;
    gint64 started_us;
    gboolean pressed;
    gdouble start_pos;
} EarlyPlayTest;

static gboolean early_play_poll(gpointer user_data);
static gboolean early_play_progress(gpointer user_data);

static void
early_play_check(EarlyPlayTest *t, const gchar *label, gboolean ok)
{
    t->checks++;
    if (!ok)
        t->failures++;
    g_print("EARLY %s  %s\n", ok ? "PASS" : "FAIL", label);
}

static void
early_play_finish(EarlyPlayTest *t)
{
    g_print("EARLY RESULT  %s\n", t->failures == 0 ? "PASS" : "FAIL");
    g_print("EARLY SUMMARY  checks=%u failures=%u\n", t->checks, t->failures);
    if (t->app && t->app->player)
        ft_player_stop(t->app->player);
    if (t->app && t->app->app)
        g_application_quit(G_APPLICATION(t->app->app));
    g_free(t);
}

static gboolean
early_play_poll(gpointer user_data)
{
    EarlyPlayTest *t = user_data;
    FtPlayer *p = t->app->player;
    gint64 elapsed_ms = (g_get_monotonic_time() - t->started_us) / 1000;

    if (!p) {
        early_play_check(t, "player object exists", FALSE);
        early_play_finish(t);
        return G_SOURCE_REMOVE;
    }

    if (!t->pressed) {
        if (elapsed_ms < 250)
            return G_SOURCE_CONTINUE;

        if (p->fmt_ctx != NULL) {
            early_play_check(t, "early-play window still open", FALSE);
            early_play_finish(t);
            return G_SOURCE_REMOVE;
        }

        t->pressed = TRUE;
        g_print("EARLY pressing play while the stream is still unresolved\n");
        early_play_check(t, "no media is open when play is pressed",
                         p->fmt_ctx == NULL);
        ft_player_play(p);
        /* The player must not spawn a decode thread until a format context
         * exists; otherwise that thread calls av_read_frame(NULL, ...). */
        early_play_check(t, "play without media started no decode thread",
                         p->thread == NULL);
        early_play_check(t, "play without media did not report playing",
                         ft_player_get_state(p) != FT_PLAYER_PLAYING);
        return G_SOURCE_CONTINUE;
    }

    FtPlayerState st = ft_player_get_state(p);
    if (st == FT_PLAYER_ERROR) {
        early_play_check(t, "stream still resolves after early play", FALSE);
        early_play_finish(t);
        return G_SOURCE_REMOVE;
    }

    if (st != FT_PLAYER_PLAYING) {
        if (elapsed_ms > 60000) {
            early_play_check(t, "stream resolved and reached playback", FALSE);
            early_play_finish(t);
            return G_SOURCE_REMOVE;
        }
        return G_SOURCE_CONTINUE;
    }

    early_play_check(t, "stream resolved and reached playback", TRUE);
    early_play_check(t, "playback started with real media open",
                     p->fmt_ctx != NULL && p->packet != NULL);
    t->start_pos = ft_player_get_position(p);
    g_timeout_add(2000, early_play_progress, t);
    return G_SOURCE_REMOVE;
}

static gboolean
early_play_progress(gpointer user_data)
{
    EarlyPlayTest *t = user_data;
    FtPlayer *p = t->app->player;
    gdouble pos = ft_player_get_position(p);
    gchar *label = g_strdup_printf("position advances after early play (%.1fs -> %.1fs)",
                                   t->start_pos, pos);
    early_play_check(t, label, pos > t->start_pos + 0.2);
    g_free(label);
    early_play_finish(t);
    return G_SOURCE_REMOVE;
}

static void
ft_smoke_early_play_start(FtApp *app)
{
    EarlyPlayTest *t = g_new0(EarlyPlayTest, 1);
    t->app = app;
    t->started_us = g_get_monotonic_time();

    FtVideo *v = ft_video_new();
    v->id = g_strdup("dQw4w9WgXcQ");
    v->title = g_strdup("Early play check");
    v->channel_name = g_strdup("YouTube");

    ft_app_clear_selected_playlist(app);
    ft_app_set_watch_video(app, v);
    app->active_view = FT_VIEW_WATCH;
    ft_app_render(app);

    g_print("EARLY watch page rendered, stream resolution starting\n");
    g_timeout_add(50, early_play_poll, t);
}

/* OPENLECTURE_CARD_TEST=1: clicks the first home card through its real gesture
 * and waits for the watch page to play, covering the open_watch() path. */

typedef struct {
    FtApp *app;
    guint checks;
    guint failures;
    gint64 started_us;
    gchar *video_id;
    gchar *video_title;
} CardTest;

static gboolean card_test_ready(gpointer user_data);

static gboolean
card_check(CardTest *t, const gchar *label, gboolean ok)
{
    t->checks++;
    if (!ok)
        t->failures++;
    g_print("CARD %s  %s\n", ok ? "PASS" : "FAIL", label);
    return ok;
}

static void
card_test_finish(CardTest *t)
{
    if (t->checks > 0 && t->failures == 0)
        g_print("CARD RESULT  PASS\n");
    else
        g_print("CARD RESULT  FAIL\n");
    g_print("CARD SUMMARY  checks=%u failures=%u\n", t->checks, t->failures);

    if (t->app && t->app->player)
        ft_player_stop(t->app->player);
    if (t->app && t->app->app)
        g_application_quit(G_APPLICATION(t->app->app));
    g_free(t->video_id);
    g_free(t->video_title);
    g_free(t);
}

static gboolean
card_test_click(gpointer user_data)
{
    CardTest *t = user_data;
    FtApp *app = t->app;

    GtkWidget *home = app->view_pages[FT_VIEW_HOME];
    GtkWidget *card = find_by_type(home, FT_TYPE_VIDEO_CARD);
    card_check(t, "home has a rendered video card", card != NULL);

    FtVideo *v = card ? ft_video_card_get_video(FT_VIDEO_CARD(card)) : NULL;
    if (v) {
        t->video_id = g_strdup(v->id);
        t->video_title = g_strdup(v->title);
    }
    g_print("CARD clicking video %s (%s)\n",
            t->video_id ? t->video_id : "?",
            t->video_title ? t->video_title : "?");

    gboolean clicked = FALSE;
    if (card && v && v->id) {
        GListModel *controllers = gtk_widget_observe_controllers(card);
        guint n = g_list_model_get_n_items(controllers);
        for (guint i = 0; i < n; i++) {
            GObject *o = g_list_model_get_item(controllers, i);
            if (GTK_IS_GESTURE_CLICK(o)) {
                g_signal_emit_by_name(o, "pressed", 1, 10.0, 10.0);
                clicked = TRUE;
                g_object_unref(o);
                break;
            }
            g_object_unref(o);
        }
        g_object_unref(controllers);
    }

    card_check(t, "card click gesture fired", clicked);
    card_check(t, "card click navigated to watch",
               app->active_view == FT_VIEW_WATCH);
    card_check(t, "watch page was created",
               app->view_pages[FT_VIEW_WATCH] != NULL);

    g_timeout_add(500, card_test_ready, t);
    return G_SOURCE_REMOVE;
}

static gboolean
card_test_ready(gpointer user_data)
{
    CardTest *t = user_data;
    FtPlayer *p = t->app->player;

    if (!p) {
        card_check(t, "player object exists", FALSE);
        card_test_finish(t);
        return G_SOURCE_REMOVE;
    }

    FtPlayerState st = ft_player_get_state(p);
    if (st == FT_PLAYER_ERROR) {
        card_check(t, "clicked video resolved and plays", FALSE);
        card_test_finish(t);
        return G_SOURCE_REMOVE;
    }

    if (st != FT_PLAYER_PLAYING) {
        gint64 elapsed = (g_get_monotonic_time() - t->started_us) /
                         G_USEC_PER_SEC;
        if (elapsed > 60) {
            card_check(t, "clicked video resolved and plays", FALSE);
            card_test_finish(t);
            return G_SOURCE_REMOVE;
        }
        return G_SOURCE_CONTINUE;
    }

    card_check(t, "clicked video resolved and plays", TRUE);

    GtkWidget *title = find_by_css(t->app->view_pages[FT_VIEW_WATCH],
                                   "ft-watch-title");
    card_check(t, "watch title matches the clicked card",
               title != NULL && t->video_title &&
               g_strcmp0(gtk_label_get_text(GTK_LABEL(title)),
                         t->video_title) == 0);

    card_test_finish(t);
    return G_SOURCE_REMOVE;
}

static void
ft_smoke_card_test_start(FtApp *app)
{
    CardTest *t = g_new0(CardTest, 1);
    t->app = app;
    t->started_us = g_get_monotonic_time();
    g_print("CARD start\n");
    g_timeout_add(500, card_test_click, t);
}

/* OPENLECTURE_CARD_STRESS=<cycles>: clicks successive home cards and immediately
 * returns home, exercising the open/close race in the decode thread. */

typedef struct {
    FtApp *app;
    guint cycles_left;
    guint cycle;
    guint checks;
    guint failures;
    gint64 started_us;
} StressTest;

static gboolean stress_next(gpointer user_data);
static gboolean stress_wait_playing(gpointer user_data);

static void
stress_check(StressTest *s, const gchar *label, gboolean ok)
{
    s->checks++;
    if (!ok)
        s->failures++;
    g_print("STRESS %s  %s\n", ok ? "PASS" : "FAIL", label);
}

static void
stress_finish(StressTest *s)
{
    g_print("STRESS SUMMARY  checks=%u failures=%u\n", s->checks, s->failures);
    g_print("STRESS RESULT  %s\n", s->failures == 0 ? "PASS" : "FAIL");

    if (s->app && s->app->player)
        ft_player_stop(s->app->player);
    if (s->app && s->app->app)
        g_application_quit(G_APPLICATION(s->app->app));
    g_free(s);
}

static GtkWidget *
home_card_at(GtkWidget *home, guint index)
{
    GtkWidget *grid = find_by_type(home, GTK_TYPE_FLOW_BOX);
    guint i = 0;
    for (GtkWidget *child = grid ? gtk_widget_get_first_child(grid) : NULL;
         child; child = gtk_widget_get_next_sibling(child)) {
        GtkWidget *inner = GTK_IS_FLOW_BOX_CHILD(child)
            ? gtk_flow_box_child_get_child(GTK_FLOW_BOX_CHILD(child)) : child;
        if (!FT_IS_VIDEO_CARD(inner))
            continue;
        if (i == index)
            return inner;
        i++;
    }
    return NULL;
}

static gboolean
stress_next(gpointer user_data)
{
    StressTest *s = user_data;
    FtApp *app = s->app;

    if (s->cycles_left == 0) {
        stress_finish(s);
        return G_SOURCE_REMOVE;
    }

    if (app->active_view != FT_VIEW_HOME) {
        app->active_view = FT_VIEW_HOME;
        ft_app_render(app);
    }

    GtkWidget *card = home_card_at(app->view_pages[FT_VIEW_HOME], s->cycle % 20);
    if (!card) {
        stress_check(s, "home card available for the cycle", FALSE);
        stress_finish(s);
        return G_SOURCE_REMOVE;
    }

    FtVideo *v = ft_video_card_get_video(FT_VIDEO_CARD(card));
    g_print("STRESS cycle %u  opening %s\n", s->cycle + 1,
            v && v->id ? v->id : "?");

    gboolean clicked = FALSE;
    GListModel *controllers = gtk_widget_observe_controllers(card);
    guint n = g_list_model_get_n_items(controllers);
    for (guint i = 0; i < n; i++) {
        GObject *o = g_list_model_get_item(controllers, i);
        if (GTK_IS_GESTURE_CLICK(o)) {
            g_signal_emit_by_name(o, "pressed", 1, 10.0, 10.0);
            clicked = TRUE;
            g_object_unref(o);
            break;
        }
        g_object_unref(o);
    }
    g_object_unref(controllers);

    stress_check(s, "card click fired", clicked);
    s->started_us = g_get_monotonic_time();
    g_timeout_add(300, stress_wait_playing, s);
    return G_SOURCE_REMOVE;
}

static gboolean
stress_wait_playing(gpointer user_data)
{
    StressTest *s = user_data;
    FtPlayer *p = s->app->player;

    if (!p) {
        stress_check(s, "player exists", FALSE);
        stress_finish(s);
        return G_SOURCE_REMOVE;
    }

    FtPlayerState st = ft_player_get_state(p);
    if (st == FT_PLAYER_ERROR) {
        stress_check(s, "card stream started", FALSE);
        stress_finish(s);
        return G_SOURCE_REMOVE;
    }

    if (st != FT_PLAYER_PLAYING) {
        gint64 elapsed = (g_get_monotonic_time() - s->started_us) /
                         G_USEC_PER_SEC;
        if (elapsed > 30) {
            stress_check(s, "card stream started within 30s", FALSE);
            stress_finish(s);
            return G_SOURCE_REMOVE;
        }
        return G_SOURCE_CONTINUE;
    }

    stress_check(s, "card stream started", TRUE);

    /* Navigate home immediately: ft_app_render_body() stops the player while
     * the decode thread is actively reading the stream. */
    s->app->active_view = FT_VIEW_HOME;
    ft_app_render(s->app);
    stress_check(s, "returned home while the player was active", TRUE);

    s->cycle++;
    s->cycles_left--;
    g_timeout_add(250, stress_next, s);
    return G_SOURCE_REMOVE;
}

static void
ft_smoke_stress_start(FtApp *app, guint cycles)
{
    StressTest *s = g_new0(StressTest, 1);
    s->app = app;
    s->cycles_left = cycles;
    g_print("STRESS start  cycles=%u\n", cycles);
    g_timeout_add(500, stress_next, s);
}

void
ft_smoke_maybe_start(FtApp *app)
{
    /* CI captures stdout through a pipe; line buffering keeps the last test
     * visible if the process aborts during teardown. */
    setvbuf(stdout, NULL, _IOLBF, 0);

    if (g_getenv("OPENLECTURE_SMOKE"))
        g_setenv("OPENLECTURE_CONTROLS_HIDE_MS", "120", TRUE);

    if (g_getenv("OPENLECTURE_CARD_STRESS")) {
        guint cycles = (guint)atoi(g_getenv("OPENLECTURE_CARD_STRESS"));
        if (cycles == 0)
            cycles = 24;
        if (cycles > 48)
            cycles = 48;
        ft_smoke_stress_start(app, cycles);
        return;
    }

    if (g_getenv("OPENLECTURE_EARLY_PLAY_TEST")) {
        ft_smoke_early_play_start(app);
        return;
    }

    if (g_getenv("OPENLECTURE_CARD_TEST")) {
        ft_smoke_card_test_start(app);
        return;
    }

    const gchar *player_video = g_getenv("OPENLECTURE_PLAYER_TEST");
    if (player_video && *player_video) {
        ft_smoke_player_start(app, player_video);
        return;
    }

    if (!g_getenv("OPENLECTURE_SMOKE"))
        return;

    Smoke *s = g_new0(Smoke, 1);
    s->app = app;

    g_print("SMOKE start\n");
    g_timeout_add(350, step_cb, s);
}
