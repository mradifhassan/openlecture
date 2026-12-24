#ifndef OPENLECTURE_ROUTER_H
#define OPENLECTURE_ROUTER_H

#include <glib.h>
#include <gtk/gtk.h>

/* Forward declared because app.h includes this header. */
struct _FtApp;
typedef struct _FtApp FtApp;

struct _FtChannel;
typedef struct _FtChannel FtChannel;

typedef enum {
    FT_ROUTE_HOME,
    FT_ROUTE_ISOLATED,
    FT_ROUTE_CHANNEL,
    FT_ROUTE_PLAYLIST,
    FT_ROUTE_PLAYLIST_VIDEO,
    FT_ROUTE_CHANNEL_VIDEO,
    FT_ROUTE_LIBRARY,
    FT_ROUTE_SEARCH,
} FtRouteType;

typedef struct {
    FtRouteType type;
    gchar *video_id;          /* isolated, channel_video */
    gchar *channel_key;       /* channel, playlist, channel_video */
    gchar *playlist_id;       /* playlist, playlist_video */
    guint  playlist_index;    /* playlist_video, 1-based */
    gchar *search_query;      /* search */
} FtRoute;

FtRoute *ft_router_parse_route(const gchar *hash);
void ft_router_free_route(FtRoute *route);

void ft_router_apply_route(FtApp *app, FtRoute *route, gboolean initial);

/* Canonical shareable hash for the current app state. */
gchar *ft_router_build_route_hash(FtApp *app);

/* Write the hash back to the UI without triggering a re-render. */
void ft_router_sync_hash(FtApp *app);

void ft_router_go_back(FtApp *app);

/* Navigation history snapshots used by the Back buttons. */
void ft_router_push_history(FtApp *app);
void ft_router_clear_history(FtApp *app);

gchar *ft_router_slugify(const gchar *str);
FtChannel *ft_router_resolve_channel(FtApp *app, const gchar *key);

#endif /* OPENLECTURE_ROUTER_H */
