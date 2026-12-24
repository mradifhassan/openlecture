#ifndef OPENLECTURE_APP_H
#define OPENLECTURE_APP_H

#include <gtk/gtk.h>
#include <glib.h>

struct _FtPlayer;
typedef struct _FtPlayer FtPlayer;

#include "config.h"
#include "storage.h"
#include "catalog.h"
#include "router.h"
#include "api.h"

typedef enum {
    FT_VIEW_HOME,
    FT_VIEW_CHANNEL,
    FT_VIEW_LIBRARY,
    FT_VIEW_PLAYLIST_DETAIL,
    FT_VIEW_SEARCH,
    FT_VIEW_WATCH,
    FT_VIEW_ISOLATED,
} FtView;

typedef struct {
    FtView active_view;
    gchar *selected_channel_id;
    FtPlaylist *selected_playlist;   /* owned copy */
    FtVideo *watch_video;            /* owned copy */
    gchar *channel_tab;
    gchar *search_query;
    gchar *isolated_video_id;
    FtVideo *isolated_video_data;    /* owned copy */
    gchar *feed_filter;
    FtView search_origin;
    gboolean search_origin_valid;
} FtNavSnapshot;

typedef struct _FtApp {
    GtkApplication *app;
    GtkApplicationWindow *window;
    GtkWidget *stack;
    GtkWidget *search_entry;
    GtkWidget *body_scrolled;
    GtkWidget *main_box;
    gboolean sidebar_expanded;
    gboolean is_mobile;
    gboolean media_fullscreen;  /* watch page owns a fullscreen window */

    FtView active_view;

    /* One page per view type, created lazily and kept alive for the lifetime
     * of the window.  Views are patched in place, never rebuilt. */
    GtkWidget *view_pages[FT_VIEW_ISOLATED + 1];
    gboolean shell_built;
    guint watch_rev;            /* bumped when watch_video/meta changes */

    gchar *selected_channel_id;
    FtCatalog *selected_channel_catalog;   /* borrowed, not owned */
    FtPlaylist *selected_playlist;         /* borrowed */
    gchar *channel_tab;   /* "videos" | "playlists" | "about" */
    gchar *search_query;
    guint search_debounce_id;   /* 300 ms GtkSearchEntry debounce */
    /* View to return to when the search entry is cleared. */
    FtView search_origin;
    gboolean search_origin_valid;
    gchar *feed_filter;   /* "all" | "playlists" | "science" | "tech" */

    FtVideo *watch_video;           /* owned */
    GList *watch_history_stack;     /* list of FtVideo* (borrowed refs) */
    GList *nav_back_stack;          /* list of FtNavSnapshot* (owned) */
    GList *user_playlists;          /* list of FtPlaylist* (owned, persisted) */
    gboolean description_expanded;

    gboolean playlist_autoplay;
    gboolean playlist_repeat;
    gboolean playlist_shuffle;

    GHashTable *data_cache;         /* channel_id (gchar*) -> FtCatalog* (owned) */
    guint data_revision;
    guint history_revision;         /* bumped when watch history is written */
    GList *all_videos_cache;        /* list of FtVideo* (borrowed) */
    guint all_videos_rev;
    GList *all_playlists_cache;     /* list of FtPlaylist* (borrowed) */
    guint all_playlists_rev;

    gboolean show_user_modal;
    gchar *user_name;
    gboolean privacy_shield;

    gchar *isolated_video_id;
    FtVideo *isolated_video_data;   /* owned */

    /* channel id -> FtRelatedEngine* */
    GHashTable *related_engines;

    guint grid_rendered;
    GList *(*grid_get_list)(void);  /* returns the list the grid is paginating */

    GPid yt_dlp_pid;
    gint yt_dlp_stdout_fd;
    GSource *yt_dlp_source;

    FtPlayer *player;
} FtApp;

gint ft_app_run(int argc, char **argv);
void ft_app_quit(FtApp *app);

/* Builds the window shell once, then reconciles the active view. */
void ft_app_render(FtApp *app);

/* Makes active_view's page exist and be visible, then patches it.  Only this
 * function manipulates the GtkStack. */
void ft_app_render_body(FtApp *app);

/* Re-runs the active view's incremental update without touching the stack. */
void ft_app_refresh(FtApp *app);
void ft_app_scroll_main_to_top(FtApp *app, gboolean instant);

/* Diagnostics for the OPENLECTURE_SMOKE harness. */
void ft_app_debug_render_body_count_inc(void);
guint ft_app_debug_render_body_count(void);

void ft_app_bump_revision(FtApp *app);

/* Both return a new list of deep copies; the caller owns the list and every
 * element (ft_video_free / ft_playlist_free). */
GList *ft_app_get_all_cached_videos(FtApp *app);
GList *ft_app_get_all_cached_playlists(FtApp *app);

/* Borrowed iteration over the cache for filtering and scanning; avoids deep
 * copying the whole catalog.  Return FALSE from the callback to stop.  The
 * callback must not modify the catalog. */
typedef gboolean (*FtVideoVisitFunc)(FtVideo *video, gpointer user_data);
typedef gboolean (*FtPlaylistVisitFunc)(FtPlaylist *playlist, gpointer user_data);
void ft_app_foreach_cached_video(FtApp *app, FtVideoVisitFunc func,
                                 gpointer user_data);
void ft_app_foreach_cached_playlist(FtApp *app, FtPlaylistVisitFunc func,
                                    gpointer user_data);

/* Owned deep copies, or NULL when not found. */
FtVideo *ft_app_lookup_video_copy(FtApp *app, const gchar *video_id);
FtPlaylist *ft_app_find_playlist_for_video(FtApp *app, const gchar *video_id);

/* User playlist persistence: save (insert/replace), delete and query.  All
 * update the in-memory user_playlists list and the on-disk store. */
gboolean ft_app_save_user_playlist(FtApp *app, FtPlaylist *playlist);
gboolean ft_app_delete_user_playlist(FtApp *app, const gchar *playlist_id);
gboolean ft_app_is_user_playlist(FtApp *app, const gchar *playlist_id);

/* Fills a playlist's child entries from the catalog, inheriting any missing
 * playlist-level channel or artwork from the first valid child.  Idempotent. */
void ft_app_enrich_playlist(FtApp *app, FtPlaylist *playlist);

/* Setters that free the previous value first. */
void ft_app_set_watch_video(FtApp *app, FtVideo *owned);
void ft_app_clear_selected_playlist(FtApp *app);
void ft_app_set_selected_playlist(FtApp *app, FtPlaylist *owned);
const gchar *ft_app_classify_video_subject(FtApp *app, FtVideo *video);

void ft_app_init(FtApp *app);
void ft_app_free(FtApp *app);

extern FtApp *g_app;

#endif /* OPENLECTURE_APP_H */
