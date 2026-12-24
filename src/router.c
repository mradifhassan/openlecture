/*
 * Hash-style deep links:
 *
 *   #/                                   home
 *   #/v/VIDEO_ID                         isolated single video
 *   #/channel/SLUG                       channel
 *   #/channel/SLUG/playlist/ID           playlist detail
 *   #/channel/SLUG/playlist/ID/video/N   playlist video (N is 1-based)
 *   #/channel/SLUG/video/VIDEO_ID        channel video
 *   #/library                            library
 *   #/search/QUERY                       search
 */

#include <string.h>

#include "router.h"
#include "app.h"
#include "config.h"

FtRoute *
ft_router_parse_route(const gchar *hash)
{
    FtRoute *r = g_new0(FtRoute, 1);
    if (!hash) { r->type = FT_ROUTE_HOME; return r; }

    if (g_str_has_prefix(hash, "#/v/")) {
        r->type = FT_ROUTE_ISOLATED;
        r->video_id = g_strdup(hash + 4);
        return r;
    }

    /* Fixed routes must be checked before the channel prefix so they can
     * never be consumed as a bare channel key. */
    if (g_strcmp0(hash, "#/") == 0 || g_strcmp0(hash, "#") == 0 ||
        g_strcmp0(hash, "") == 0) {
        r->type = FT_ROUTE_HOME;
        return r;
    }

    if (g_strcmp0(hash, "#/library") == 0) {
        r->type = FT_ROUTE_LIBRARY;
        return r;
    }

    if (g_strcmp0(hash, "#/subscriptions") == 0 ||
        g_strcmp0(hash, "#/subs") == 0 ||
        g_strcmp0(hash, "#/sub") == 0) {
        r->type = FT_ROUTE_HOME;
        return r;
    }

    if (g_strcmp0(hash, "#/search") == 0 ||
        g_str_has_prefix(hash, "#/search/")) {
        r->type = FT_ROUTE_SEARCH;
        const gchar *q = hash + strlen("#/search");
        if (*q == '/') q++;
        gchar *decoded = *q ? g_uri_unescape_string(q, NULL) : NULL;
        r->search_query = decoded ? decoded : g_strdup(q);
        return r;
    }

    if (g_str_has_prefix(hash, "#/channel/")) {
        const gchar *p = hash + strlen("#/channel/");
        if (*p == '\0') {
            r->type = FT_ROUTE_HOME;
            return r;
        }

        gchar *key = NULL, *plid = NULL;
        guint idx = 0;
        if (sscanf(p, "%m[^/]/playlist/%m[^/]/video/%u", &key, &plid, &idx) == 3) {
            r->type = FT_ROUTE_PLAYLIST_VIDEO;
            r->channel_key = key;
            r->playlist_id = plid;
            r->playlist_index = idx;
            return r;
        }
        g_free(key); g_free(plid);
        key = plid = NULL;

        if (sscanf(p, "%m[^/]/playlist/%m[^/]", &key, &plid) == 2) {
            r->type = FT_ROUTE_PLAYLIST;
            r->channel_key = key;
            r->playlist_id = plid;
            return r;
        }
        g_free(key); g_free(plid);
        key = plid = NULL;

        gchar *vid = NULL;
        if (sscanf(p, "%m[^/]/video/%m[^/]", &key, &vid) == 2) {
            r->type = FT_ROUTE_CHANNEL_VIDEO;
            r->channel_key = key;
            r->video_id = vid;
            return r;
        }
        g_free(key); g_free(vid);

        gchar *ch_key = g_strdup(p);
        gchar *slash = strchr(ch_key, '/');
        if (slash) *slash = '\0';
        if (!*ch_key) {
            g_free(ch_key);
            r->type = FT_ROUTE_HOME;
            return r;
        }
        r->type = FT_ROUTE_CHANNEL;
        r->channel_key = ch_key;
        return r;
    }

    r->type = FT_ROUTE_HOME;
    return r;
}

void
ft_router_free_route(FtRoute *route)
{
    if (!route) return;
    g_clear_pointer(&route->video_id, g_free);
    g_clear_pointer(&route->channel_key, g_free);
    g_clear_pointer(&route->playlist_id, g_free);
    g_clear_pointer(&route->search_query, g_free);
    g_free(route);
}

void
ft_router_apply_route(FtApp *app, FtRoute *route, gboolean initial)
{
    g_return_if_fail(app && route);

    if (!initial)
        ft_router_push_history(app);

    if (route->type == FT_ROUTE_ISOLATED) {
        g_clear_pointer(&app->isolated_video_id, g_free);
        app->isolated_video_id = g_strdup(route->video_id);
        g_clear_pointer(&app->isolated_video_data, ft_video_free);
        ft_app_set_watch_video(app, NULL);
        app->active_view = FT_VIEW_ISOLATED;
        ft_app_render(app);
        return;
    }

    g_clear_pointer(&app->isolated_video_id, g_free);
    g_clear_pointer(&app->isolated_video_data, ft_video_free);

    if (route->type == FT_ROUTE_HOME) {
        ft_app_set_watch_video(app, NULL);
        app->active_view = FT_VIEW_HOME;
        g_clear_pointer(&app->feed_filter, g_free);
        app->feed_filter = g_strdup("all");
        g_clear_pointer(&app->search_query, g_free);
        app->search_query = g_strdup("");
        g_clear_pointer(&app->selected_channel_id, g_free);
        app->selected_channel_id = NULL;
        ft_app_clear_selected_playlist(app);
        ft_app_render(app);
        return;
    }

    if (route->type == FT_ROUTE_LIBRARY) {
        ft_app_set_watch_video(app, NULL);
        app->active_view = FT_VIEW_LIBRARY;
        g_clear_pointer(&app->selected_channel_id, g_free);
        app->selected_channel_id = NULL;
        ft_app_clear_selected_playlist(app);
        ft_app_render(app);
        return;
    }

    if (route->type == FT_ROUTE_SEARCH) {
        ft_app_set_watch_video(app, NULL);
        app->active_view = FT_VIEW_SEARCH;
        g_clear_pointer(&app->search_query, g_free);
        app->search_query = g_strdup(route->search_query ? route->search_query : "");
        g_clear_pointer(&app->selected_channel_id, g_free);
        app->selected_channel_id = NULL;
        ft_app_clear_selected_playlist(app);
        ft_app_render(app);
        return;
    }

    FtChannel *ch = ft_router_resolve_channel(app, route->channel_key);
    if (!ch) {
        app->active_view = FT_VIEW_HOME;
        ft_app_render(app);
        return;
    }
    gchar *channel_id = g_strdup(ch->id);
    ft_channel_free(ch);
    g_clear_pointer(&app->selected_channel_id, g_free);
    app->selected_channel_id = channel_id;

    if (route->type == FT_ROUTE_CHANNEL) {
        ft_app_set_watch_video(app, NULL);
        app->active_view = FT_VIEW_CHANNEL;
        ft_app_clear_selected_playlist(app);
        g_free(app->channel_tab);
        app->channel_tab = g_strdup("videos");
        ft_app_render(app);
        return;
    }

    if (route->type == FT_ROUTE_PLAYLIST || route->type == FT_ROUTE_PLAYLIST_VIDEO) {
        GList *pls = ft_app_get_all_cached_playlists(app);
        FtPlaylist *pl = NULL;
        for (GList *l = pls; l && !pl; l = l->next) {
            FtPlaylist *p = l->data;
            if (g_strcmp0(p->id, route->playlist_id) == 0 &&
                g_strcmp0(p->channel_id, channel_id) == 0) { pl = p; break; }
        }
        if (!pl) {
            for (GList *l = pls; l && !pl; l = l->next) {
                FtPlaylist *p = l->data;
                if (g_strcmp0(p->id, route->playlist_id) == 0) { pl = p; break; }
            }
        }
        if (!pl) {
            g_list_free_full(pls, (GDestroyNotify)ft_playlist_free);
            app->active_view = FT_VIEW_CHANNEL;
            ft_app_render(app);
            return;
        }

        FtPlaylist *pl_copy = ft_playlist_copy(pl);
        g_list_free_full(pls, (GDestroyNotify)ft_playlist_free);
        ft_app_set_selected_playlist(app, pl_copy);

        if (route->type == FT_ROUTE_PLAYLIST) {
            ft_app_set_watch_video(app, NULL);
            app->active_view = FT_VIEW_PLAYLIST_DETAIL;
        } else {
            guint idx = route->playlist_index;
            ft_app_set_watch_video(app, NULL);
            if (idx > 0 && idx <= g_list_length(app->selected_playlist->videos)) {
                GList *link = g_list_nth(app->selected_playlist->videos, idx - 1);
                FtVideo *vid = link ? link->data : NULL;
                if (vid) {
                    GList *all = ft_app_get_all_cached_videos(app);
                    FtVideo *found = NULL;
                    for (GList *a = all; a; a = a->next) {
                        FtVideo *av = a->data;
                        if (g_strcmp0(av->id, vid->id) == 0) { found = av; break; }
                    }
                    ft_app_set_watch_video(app, found ? ft_video_copy(found) : NULL);
                    g_list_free_full(all, (GDestroyNotify)ft_video_free);
                }
            }
            app->active_view = FT_VIEW_WATCH;
        }
        ft_app_render(app);
        return;
    }

    if (route->type == FT_ROUTE_CHANNEL_VIDEO) {
        GList *all = ft_app_get_all_cached_videos(app);
        FtVideo *found = NULL;
        for (GList *a = all; a; a = a->next) {
            FtVideo *av = a->data;
            if (g_strcmp0(av->id, route->video_id) == 0) { found = av; break; }
        }
        ft_app_set_watch_video(app, found ? ft_video_copy(found) : NULL);
        g_list_free_full(all, (GDestroyNotify)ft_video_free);

        ft_app_set_selected_playlist(app,
            ft_app_find_playlist_for_video(app, route->video_id));
        app->active_view = FT_VIEW_WATCH;
        ft_app_render(app);
        return;
    }
}

gchar *
ft_router_build_route_hash(FtApp *app)
{
    g_return_val_if_fail(app != NULL, g_strdup("#/"));

    if (app->isolated_video_id)
        return g_strdup_printf("#/v/%s", app->isolated_video_id);

    if (app->watch_video) {
        GList *chans = ft_catalog_get_subscribed_channels();
        FtChannel *ch = NULL;
        for (GList *l = chans; l; l = l->next) {
            FtChannel *c = l->data;
            if (g_strcmp0(c->id, app->watch_video->channel_id) == 0) { ch = c; break; }
        }
        gchar *ch_key = ch
            ? ft_router_slugify(ch->name)
            : g_strdup(app->watch_video->channel_id ? app->watch_video->channel_id
                                                    : "channel");
        g_list_free_full(chans, (GDestroyNotify)ft_channel_free);

        if (app->selected_playlist && app->selected_playlist->videos) {
            gint idx = -1;
            gint i = 0;
            for (GList *l = app->selected_playlist->videos; l; l = l->next, i++) {
                FtVideo *v = l->data;
                if (g_strcmp0(v->id, app->watch_video->id) == 0) { idx = i; break; }
            }
            if (idx >= 0) {
                gchar *hash = g_strdup_printf("#/channel/%s/playlist/%s/video/%d",
                                              ch_key, app->selected_playlist->id, idx + 1);
                g_free(ch_key);
                return hash;
            }
        }
        gchar *hash = g_strdup_printf("#/channel/%s/video/%s",
                                      ch_key, app->watch_video->id);
        g_free(ch_key);
        return hash;
    }

    if (app->active_view == FT_VIEW_PLAYLIST_DETAIL && app->selected_playlist) {
        GList *chans = ft_catalog_get_subscribed_channels();
        FtChannel *ch = NULL;
        for (GList *l = chans; l; l = l->next) {
            FtChannel *c = l->data;
            if (g_strcmp0(c->id, app->selected_playlist->channel_id) == 0) { ch = c; break; }
        }
        gchar *ch_key = ch
            ? ft_router_slugify(ch->name)
            : g_strdup(app->selected_playlist->channel_id
                           ? app->selected_playlist->channel_id : "channel");
        g_list_free_full(chans, (GDestroyNotify)ft_channel_free);

        gchar *hash = g_strdup_printf("#/channel/%s/playlist/%s",
                                      ch_key, app->selected_playlist->id);
        g_free(ch_key);
        return hash;
    }

    if (app->active_view == FT_VIEW_CHANNEL && app->selected_channel_id) {
        GList *chans = ft_catalog_get_subscribed_channels();
        FtChannel *ch = NULL;
        for (GList *l = chans; l; l = l->next) {
            FtChannel *c = l->data;
            if (g_strcmp0(c->id, app->selected_channel_id) == 0) { ch = c; break; }
        }
        gchar *ch_key = ch
            ? ft_router_slugify(ch->name)
            : g_strdup(app->selected_channel_id);
        g_list_free_full(chans, (GDestroyNotify)ft_channel_free);

        gchar *hash = g_strdup_printf("#/channel/%s", ch_key);
        g_free(ch_key);
        return hash;
    }

    if (app->active_view == FT_VIEW_LIBRARY) return g_strdup("#/library");
    if (app->active_view == FT_VIEW_HOME) return g_strdup("#/");
    if (app->active_view == FT_VIEW_SEARCH) {
        if (app->search_query && *app->search_query) {
            gchar *escaped = g_uri_escape_string(app->search_query, NULL,
                                                 FALSE);
            gchar *hash = g_strdup_printf("#/search/%s", escaped);
            g_free(escaped);
            return hash;
        }
        return g_strdup("#/search");
    }

    return g_strdup("#/");
}

void
ft_router_sync_hash(FtApp *app)
{
    gchar *hash = ft_router_build_route_hash(app);
    /* There is no location bar, so the route is persisted as a setting. */
    FtStorage storage;
    gchar *db_path = ft_storage_default_path();
    if (ft_storage_open(db_path, &storage)) {
        ft_storage_save_last_route(&storage, hash);
        ft_storage_close(&storage);
    }
    g_free(db_path);
    g_free(hash);
}

static void
nav_snapshot_free(FtNavSnapshot *snap)
{
    if (!snap)
        return;
    g_free(snap->selected_channel_id);
    if (snap->selected_playlist)
        ft_playlist_free(snap->selected_playlist);
    if (snap->watch_video)
        ft_video_free(snap->watch_video);
    g_free(snap->channel_tab);
    g_free(snap->search_query);
    g_free(snap->isolated_video_id);
    if (snap->isolated_video_data)
        ft_video_free(snap->isolated_video_data);
    g_free(snap->feed_filter);
    g_free(snap);
}

void
ft_router_clear_history(FtApp *app)
{
    if (!app)
        return;
    g_list_free_full(app->nav_back_stack, (GDestroyNotify)nav_snapshot_free);
    app->nav_back_stack = NULL;
}

void
ft_router_push_history(FtApp *app)
{
    if (!app)
        return;

    FtNavSnapshot *snap = g_new0(FtNavSnapshot, 1);
    snap->active_view = app->active_view;
    snap->selected_channel_id = g_strdup(app->selected_channel_id);
    snap->selected_playlist = app->selected_playlist
        ? ft_playlist_copy(app->selected_playlist) : NULL;
    snap->watch_video = app->watch_video ? ft_video_copy(app->watch_video)
                                         : NULL;
    snap->channel_tab = g_strdup(app->channel_tab);
    snap->search_query = g_strdup(app->search_query);
    snap->isolated_video_id = g_strdup(app->isolated_video_id);
    snap->isolated_video_data = app->isolated_video_data
        ? ft_video_copy(app->isolated_video_data) : NULL;
    snap->feed_filter = g_strdup(app->feed_filter);
    snap->search_origin = app->search_origin;
    snap->search_origin_valid = app->search_origin_valid;

    app->nav_back_stack = g_list_append(app->nav_back_stack, snap);
    while (g_list_length(app->nav_back_stack) > 32) {
        GList *first = app->nav_back_stack;
        FtNavSnapshot *old = first->data;
        app->nav_back_stack = g_list_delete_link(app->nav_back_stack, first);
        nav_snapshot_free(old);
    }
}

static void
nav_restore_snapshot(FtApp *app, FtNavSnapshot *snap)
{
    g_clear_pointer(&app->selected_channel_id, g_free);
    app->selected_channel_id = snap->selected_channel_id;
    snap->selected_channel_id = NULL;

    g_clear_pointer(&app->selected_playlist, ft_playlist_free);
    app->selected_playlist = snap->selected_playlist;
    snap->selected_playlist = NULL;

    g_clear_pointer(&app->watch_video, ft_video_free);
    app->watch_video = snap->watch_video;
    snap->watch_video = NULL;

    g_clear_pointer(&app->channel_tab, g_free);
    app->channel_tab = snap->channel_tab;
    snap->channel_tab = NULL;

    g_clear_pointer(&app->search_query, g_free);
    app->search_query = snap->search_query;
    snap->search_query = NULL;

    g_clear_pointer(&app->isolated_video_id, g_free);
    app->isolated_video_id = snap->isolated_video_id;
    snap->isolated_video_id = NULL;

    g_clear_pointer(&app->isolated_video_data, ft_video_free);
    app->isolated_video_data = snap->isolated_video_data;
    snap->isolated_video_data = NULL;

    g_clear_pointer(&app->feed_filter, g_free);
    app->feed_filter = snap->feed_filter;
    snap->feed_filter = NULL;

    app->search_origin = snap->search_origin;
    app->search_origin_valid = snap->search_origin_valid;
    app->active_view = snap->active_view;
    app->watch_rev++;
    nav_snapshot_free(snap);

    ft_app_render(app);
    ft_router_sync_hash(app);
}

void
ft_router_go_back(FtApp *app)
{
    if (app->nav_back_stack) {
        GList *last = g_list_last(app->nav_back_stack);
        FtNavSnapshot *snap = last->data;
        app->nav_back_stack = g_list_delete_link(app->nav_back_stack, last);
        nav_restore_snapshot(app, snap);
        return;
    }

    if (app->watch_history_stack) {
        GList *last = g_list_last(app->watch_history_stack);
        if (last) {
            ft_app_set_watch_video(app, ft_video_copy(last->data));
            app->watch_history_stack = g_list_delete_link(app->watch_history_stack, last);
            app->active_view = FT_VIEW_WATCH;
            /* Same watch page: patch it in place. */
            ft_app_refresh(app);
            ft_router_sync_hash(app);
            return;
        }
    }
    ft_app_set_watch_video(app, NULL);
    app->active_view = FT_VIEW_HOME;
    g_clear_pointer(&app->selected_channel_id, g_free);
    app->selected_channel_id = NULL;
    g_clear_pointer(&app->isolated_video_id, g_free);
    g_clear_pointer(&app->isolated_video_data, ft_video_free);
    ft_app_clear_selected_playlist(app);
    ft_app_render(app);
    ft_router_sync_hash(app);
}

gchar *
ft_router_slugify(const gchar *str)
{
    if (!str) return g_strdup("channel");
    GString *gs = g_string_new(NULL);
    gboolean prev_dash = FALSE;
    for (const gchar *p = str; *p; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);
        if (c == 0)
            break;
        if (g_unichar_isalnum(c) || g_unichar_ismark(c)) {
            g_string_append_unichar(gs, g_unichar_tolower(c));
            prev_dash = FALSE;
        } else {
            if (!prev_dash && gs->len > 0) {
                g_string_append_c(gs, '-');
                prev_dash = TRUE;
            }
        }
    }
    gchar *s = g_strdup(gs->str);
    g_string_free(gs, TRUE);
    while (*s == '-') s++;
    gchar *end = s + strlen(s) - 1;
    while (end > s && *end == '-') { *end = '\0'; end--; }
    if (*s == '\0') { g_free(s); return g_strdup("channel"); }
    return s;
}

FtChannel *
ft_router_resolve_channel(FtApp *app, const gchar *key)
{
    (void)app;
    if (!key) return NULL;
    GList *chans = ft_catalog_get_subscribed_channels();

    FtChannel *match = NULL;
    for (GList *l = chans; l && !match; l = l->next) {
        FtChannel *c = l->data;
        if (g_strcmp0(c->id, key) == 0) match = c;
    }
    if (!match) {
        gchar *slug = ft_router_slugify(key);
        for (GList *l = chans; l && !match; l = l->next) {
            FtChannel *c = l->data;
            gchar *cslug = ft_router_slugify(c->name);
            if (g_strcmp0(cslug, slug) == 0) match = c;
            g_free(cslug);
        }
        g_free(slug);
    }

    /* Caller owns the returned copy. */
    FtChannel *copy = ft_channel_copy(match);
    g_list_free_full(chans, (GDestroyNotify)ft_channel_free);
    return copy;
}
