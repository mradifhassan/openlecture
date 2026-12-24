#ifndef OPENLECTURE_VIEW_ISOLATED_H
#define OPENLECTURE_VIEW_ISOLATED_H

#include <gtk/gtk.h>
#include "app.h"

/* Builds the isolated single-video page (player only, no recommendations). */
GtkWidget *ft_view_isolated_new(FtApp *app, const gchar *video_id);
void ft_view_isolated_update(GtkWidget *view, FtApp *app);

/* Persist the isolated video's position before the player is stopped. */
void ft_view_isolated_save_progress(FtApp *app);

#endif /* OPENLECTURE_VIEW_ISOLATED_H */
