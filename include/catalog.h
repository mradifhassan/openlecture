#ifndef OPENLECTURE_CATALOG_H
#define OPENLECTURE_CATALOG_H

#include <glib.h>

typedef struct {
    gchar *id;            /* YouTube video id */
    gchar *title;
    gchar *duration;      /* "M:SS" */
    gchar *thumbnail;
    gchar *channel_id;
    gchar *channel_name;
    gchar *description;   /* may carry a "Subject: ..." line */
    gchar *avatar_color;  /* palette class, e.g. "bg-emerald-600" */
    gchar *initials;
} FtVideo;

typedef struct {
    gchar *id;
    gchar *title;
    gchar *thumbnail;
    gchar *channel_id;
    gchar *channel_name;
    guint video_count;
    GList *videos;        /* list of FtVideo* (borrowed) */
} FtPlaylist;

typedef struct _FtChannel {
    gchar *id;
    gchar *url;
    gchar *name;
    gchar *handle;
    gchar *avatar_color;
    gchar *initials;
    gchar *subscriber_count;
    gchar *description;
} FtChannel;

void ft_channel_free(FtChannel *ch);
FtChannel *ft_channel_copy(const FtChannel *src);

typedef struct {
    gchar *channel_id;
    GList *videos;        /* list of FtVideo* (owned) */
    GList *playlists;     /* list of FtPlaylist* (owned) */
} FtCatalog;

/* Adjacency graph used to pick related videos. */
typedef struct {
    gchar *channel_id;
    guint video_count;
    GHashTable *adjacency;  /* video_id -> GList of neighbour video_ids */
} FtRelatedEngine;

/* Both return newly allocated containers the caller must free.  The catalog is
 * a channel_id -> FtCatalog* hash table. */
GList *ft_catalog_get_subscribed_channels(void);
GHashTable *ft_catalog_get_builtin_catalog(void);

/* Optional persisted subscription filter: when a non-empty list of channel
 * ids is set, only matching built-in channels are returned (with a fallback
 * to the full seed list if none match).  Pass NULL/empty to clear. */
void ft_catalog_set_subscribed_channel_ids(GList *channel_ids);

FtRelatedEngine *ft_related_engine_new(FtCatalog *catalog);
void ft_related_engine_free(FtRelatedEngine *engine);
/* Returns up to max_nodes borrowed FtVideo*.  Free the list, not the videos. */
GList *ft_related_engine_get_up_next(FtRelatedEngine *engine, const gchar *start_id, guint max_nodes);

/* TRUE for missing names and legacy placeholders such as "CHANNEL_NAME" or
 * the generic "YouTube Channel" fallback. */
gboolean ft_channel_name_is_placeholder(const gchar *name);

FtVideo *ft_video_new(void);
FtVideo *ft_video_copy(const FtVideo *src);   /* deep copy, caller frees */
void ft_video_free(FtVideo *v);
FtPlaylist *ft_playlist_new(void);
FtPlaylist *ft_playlist_copy(const FtPlaylist *src);  /* deep copy incl. videos, caller frees */
void ft_playlist_free(FtPlaylist *p);
FtCatalog *ft_catalog_new(const gchar *channel_id);
void ft_catalog_free(FtCatalog *c);

/* Subject classification from a video description. */
const gchar *ft_classify_subject(const gchar *description);

/* Formats seconds as "M:SS" or "H:MM:SS".  Caller frees. */
gchar *ft_format_duration(gint64 seconds);

#endif /* OPENLECTURE_CATALOG_H */
