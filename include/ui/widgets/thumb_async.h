#ifndef OPENLECTURE_THUMB_ASYNC_H
#define OPENLECTURE_THUMB_ASYNC_H

#include <gtk/gtk.h>

/*
 * Thumbnails are loaded from the disk cache or over HTTPS on a GTask worker
 * thread and applied as a GdkTexture on the main thread; no disk or network
 * I/O happens on the GTK main thread.  A request token stored on the picture
 * makes stale results harmless when it is reused for another video.
 */

void ft_thumb_async_load_picture(GtkWidget *picture,
                                 const gchar *video_id,
                                 const gchar *url);

/* TRUE when the picture already has a live request token (pending or loaded).
 * A failed fetch clears the token so the next load retries. */
gboolean ft_thumb_async_picture_has_request(GtkWidget *picture);

/* Best thumbnail URL for a video, without a network request.  Caller frees. */
gchar *ft_thumb_best_url(const gchar *video_id, const gchar *url);

/* Best-first NULL-terminated fallback list (maxresdefault, hqdefault,
 * mqdefault).  Caller frees with g_strfreev(). */
gchar **ft_thumb_url_candidates(const gchar *video_id, const gchar *url);

/* TRUE when a cached file is large enough to be real artwork, not YouTube's
 * 120x90 "maxres unavailable" placeholder. */
gboolean ft_thumb_cache_entry_usable(const gchar *path);

/* Wrap a large thumbnail texture so GtkPicture reports a compact 16:9
 * intrinsic size (160x90) rather than the texture's pixel width, which would
 * make homogeneous FlowBox columns enormous.  Rendering still uses the
 * full-resolution texture. */
GdkPaintable *ft_thumb_fixed_paintable_new(GdkPaintable *child);

/* Shared 16:9 solid-colour paintable shown while a thumbnail loads.  It also
 * gives GtkPicture a usable height-for-width measurement, so cards grow taller
 * as they widen instead of keeping a fixed 90 px strip. */
GdkPaintable *ft_thumb_placeholder(void);

#endif /* OPENLECTURE_THUMB_ASYNC_H */
