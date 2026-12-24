/*
 * Application state, window shell, and the retained-view router.
 * All UI updates happen on the GLib main thread.
 */

#include <string.h>

#include "app.h"
#include "config.h"
#include "storage.h"
#include "catalog.h"
#include "router.h"
#include "player.h"
#include "api.h"

#include "ui/views/home.h"
#include "ui/views/watch.h"
#include "ui/views/search.h"
#include "ui/views/channel.h"
#include "ui/views/playlist.h"
#include "ui/views/library.h"
#include "ui/views/isolated.h"

void
ft_app_init(FtApp *app)
{
    app->active_view = FT_VIEW_HOME;
    app->shell_built = FALSE;
    app->watch_rev = 0;
    app->selected_channel_id = NULL;
    app->selected_channel_catalog = NULL;
    app->selected_playlist = NULL;
    app->channel_tab = g_strdup("videos");
    app->search_query = g_strdup("");
    app->search_debounce_id = 0;
    app->search_origin = FT_VIEW_HOME;
    app->search_origin_valid = FALSE;
    app->feed_filter = g_strdup("all");

    app->sidebar_expanded = TRUE;
    app->is_mobile = FALSE;

    app->watch_video = NULL;
    app->watch_history_stack = NULL;
    app->nav_back_stack = NULL;
    app->user_playlists = NULL;
    app->description_expanded = FALSE;

    app->playlist_autoplay = TRUE;
    app->playlist_repeat = FALSE;
    app->playlist_shuffle = FALSE;

    app->data_cache = g_hash_table_new_full(g_str_hash, g_str_equal,
                                            g_free, (GDestroyNotify)ft_catalog_free);
    app->data_revision = 0;
    app->history_revision = 0;
    app->all_videos_cache = NULL;
    app->all_videos_rev = G_MAXUINT;
    app->all_playlists_cache = NULL;
    app->all_playlists_rev = G_MAXUINT;
    app->related_engines = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                 g_free, (GDestroyNotify)ft_related_engine_free);

    app->grid_rendered = 0;
    app->grid_get_list = NULL;

    app->player = ft_player_new();

    app->yt_dlp_pid = 0;
    app->yt_dlp_stdout_fd = -1;
    app->yt_dlp_source = NULL;

    app->isolated_video_id = NULL;
    app->isolated_video_data = NULL;

    app->show_user_modal = FALSE;
    app->user_name = NULL;
    app->privacy_shield = TRUE;

    GHashTable *builtin = ft_catalog_get_builtin_catalog();
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, builtin);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        g_hash_table_insert(app->data_cache, g_strdup(key), value);
    }
    /* The builtin table itself is intentionally leaked once; its values are
     * now owned by data_cache. */

    gchar *saved_route = NULL;
    FtStorage storage;
    gchar *db_path = ft_storage_default_path();
    if (ft_storage_open(db_path, &storage)) {
        GList *channel_ids = NULL;
        if (ft_storage_load_channels(&storage, &channel_ids) && channel_ids)
            ft_catalog_set_subscribed_channel_ids(channel_ids);
        else
            ft_catalog_set_subscribed_channel_ids(NULL);
        g_list_free_full(channel_ids, g_free);

        GHashTable *cached = NULL;
        if (ft_storage_load_catalog_cache(&storage, &cached) && cached) {
            GHashTableIter citer;
            gpointer ckey, cvalue;
            g_hash_table_iter_init(&citer, cached);
            while (g_hash_table_iter_next(&citer, &ckey, &cvalue)) {
                FtCatalog *cat = cvalue;
                FtCatalog *existing = g_hash_table_lookup(app->data_cache,
                                                          cat->channel_id);
                if (!existing) {
                    FtCatalog *copy = ft_catalog_new(cat->channel_id);
                    for (GList *l = cat->videos; l; l = l->next)
                        copy->videos = g_list_append(copy->videos,
                                                    ft_video_copy(l->data));
                    for (GList *l = cat->playlists; l; l = l->next)
                        copy->playlists = g_list_append(copy->playlists,
                                                       ft_playlist_copy(l->data));
                    g_hash_table_insert(app->data_cache,
                                        g_strdup(cat->channel_id), copy);
                    continue;
                }
                for (GList *l = cat->videos; l; l = l->next) {
                    FtVideo *v = l->data;
                    gboolean found = FALSE;
                    for (GList *e = existing->videos; e; e = e->next) {
                        FtVideo *ev = e->data;
                        if (g_strcmp0(ev->id, v->id) == 0) { found = TRUE; break; }
                    }
                    if (!found)
                        existing->videos = g_list_prepend(existing->videos,
                                                          ft_video_copy(v));
                }
                for (GList *l = cat->playlists; l; l = l->next) {
                    FtPlaylist *p = l->data;
                    gboolean found = FALSE;
                    for (GList *e = existing->playlists; e; e = e->next) {
                        FtPlaylist *ep = e->data;
                        if (g_strcmp0(ep->id, p->id) == 0) { found = TRUE; break; }
                    }
                    if (!found)
                        existing->playlists = g_list_append(
                            existing->playlists, ft_playlist_copy(p));
                }
            }
            g_hash_table_destroy(cached);
        }

        app->user_playlists = ft_storage_load_playlists(&storage);
        ft_storage_load_last_route(&storage, &saved_route);
        ft_storage_close(&storage);
    }
    g_free(db_path);

    if (saved_route && *saved_route) {
        FtRoute *route = ft_router_parse_route(saved_route);
        if (route) {
            ft_router_apply_route(app, route, TRUE);
            ft_router_free_route(route);
        }
    }
    g_free(saved_route);
}

/* Flush channel subscriptions and cached catalog data before teardown. */
static void
save_app_persistence(FtApp *app)
{
    if (!app)
        return;
    gchar *db_path = ft_storage_default_path();
    FtStorage storage;
    if (ft_storage_open(db_path, &storage)) {
        GList *chans = ft_catalog_get_subscribed_channels();
        ft_storage_save_channels(&storage, chans);
        g_list_free_full(chans, (GDestroyNotify)ft_channel_free);
        ft_storage_save_catalog_cache(&storage, app->data_cache);
        ft_storage_close(&storage);
    }
    g_free(db_path);
}

void
ft_app_free(FtApp *app)
{
    if (app->search_debounce_id > 0) {
        g_source_remove(app->search_debounce_id);
        app->search_debounce_id = 0;
    }
    save_app_persistence(app);

    g_clear_pointer(&app->selected_channel_id, g_free);
    g_clear_pointer(&app->channel_tab, g_free);
    g_clear_pointer(&app->search_query, g_free);
    g_clear_pointer(&app->feed_filter, g_free);
    g_clear_pointer(&app->isolated_video_id, g_free);

    g_clear_pointer(&app->watch_video, ft_video_free);
    g_clear_pointer(&app->selected_playlist, ft_playlist_free);
    g_list_free(app->watch_history_stack); /* borrowed refs only */
    ft_router_clear_history(app);
    g_list_free_full(app->user_playlists, (GDestroyNotify)ft_playlist_free);
    app->user_playlists = NULL;

    if (app->isolated_video_data) ft_video_free(app->isolated_video_data);

    g_hash_table_destroy(app->data_cache);
    g_hash_table_destroy(app->related_engines);

    g_list_free_full(app->all_videos_cache, (GDestroyNotify)ft_video_free);
    g_list_free_full(app->all_playlists_cache, (GDestroyNotify)ft_playlist_free);

    if (app->player) ft_player_free(app->player);
}

void
ft_app_quit(FtApp *app)
{
    if (app->app)
        g_application_quit(G_APPLICATION(app->app));
}

/* Counter used by the smoke harness to prove that in-view changes never
 * rebuild a page. */
static guint render_body_calls = 0;

void
ft_app_debug_render_body_count_inc(void)
{
    render_body_calls++;
}

guint
ft_app_debug_render_body_count(void)
{
    return render_body_calls;
}

/*
 * GTK 4.14 does not implement the CSS "cursor" property, so pointing cursors
 * are set on the live widget tree instead.  The walk runs after every render
 * so dynamically created widgets are covered as well.
 */
static gboolean
widget_uses_pointer_cursor(GtkWidget *widget)
{
    if (GTK_IS_BUTTON(widget) ||
        GTK_IS_MENU_BUTTON(widget) ||
        GTK_IS_CHECK_BUTTON(widget) ||
        GTK_IS_SCALE(widget) ||
        GTK_IS_SWITCH(widget) ||
        GTK_IS_FLOW_BOX_CHILD(widget))
        return TRUE;

    static const gchar *classes[] = {
        "pill-btn", "nav-btn", "playlist-item",
        "ft-chip", "ft-tab", "ft-pill", "ft-nav-btn",
        "ft-playlist-item", "ft-video-card", "ft-queue-row",
        "ft-related-row", "ft-quality-row", "ft-desc", "ft-seekbar",
    };
    for (guint i = 0; i < G_N_ELEMENTS(classes); i++)
        if (gtk_widget_has_css_class(widget, classes[i]))
            return TRUE;

    return FALSE;
}

static void
apply_pointer_cursors(GtkWidget *widget)
{
    if (!widget)
        return;

    if (widget_uses_pointer_cursor(widget) &&
        !g_object_get_data(G_OBJECT(widget), "ft-pointer-cursor")) {
        gtk_widget_set_cursor_from_name(widget, "pointer");
        g_object_set_data(G_OBJECT(widget), "ft-pointer-cursor",
                          GINT_TO_POINTER(1));
    }

    /* Popovers are native surfaces and may not appear in child iteration. */
    if (GTK_IS_MENU_BUTTON(widget)) {
        GtkWidget *popover = GTK_WIDGET(
            gtk_menu_button_get_popover(GTK_MENU_BUTTON(widget)));
        apply_pointer_cursors(popover);
    }

    for (GtkWidget *child = gtk_widget_get_first_child(widget); child;
         child = gtk_widget_get_next_sibling(child))
        apply_pointer_cursors(child);
}

static void
apply_app_pointer_cursors(FtApp *app)
{
    if (!app || !app->window)
        return;

    apply_pointer_cursors(GTK_WIDGET(app->window));
    GtkWidget *titlebar = gtk_window_get_titlebar(GTK_WINDOW(app->window));
    if (titlebar)
        apply_pointer_cursors(titlebar);
}

static void
install_app_css(void)
{
    static gboolean installed = FALSE;
    if (installed)
        return;
    installed = TRUE;

    GtkCssProvider *css = gtk_css_provider_new();
    gtk_css_provider_load_from_string(css,
        ".dim-label { opacity: 0.7; }"
        ".heading { font-weight: bold; font-size: 1.2rem; }"
        ".ft-page-title { font-weight: bold; font-size: 1.4rem; }"
        ".ft-player-surface { background-color: #000000; border-radius: 12px; }"
        "button.circular { border-radius: 999px; padding: 6px 18px; }");
    gtk_style_context_add_provider_for_display(
        gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);
}

/* Returning to the view that opened the search.  The watch page stays alive
 * under the search page, so the player resumes at the same frame. */
static void
restore_search_origin(FtApp *app)
{
    FtView target = app->search_origin_valid ? app->search_origin
                                             : FT_VIEW_HOME;
    app->search_origin_valid = FALSE;

    if (app->active_view == target) {
        ft_app_refresh(app);
    } else {
        app->active_view = target;
        ft_app_render(app);
        ft_router_sync_hash(app);
    }

    if (target == FT_VIEW_WATCH)
        ft_view_watch_focus_player(app);
}

/* Runs 300 ms after the last keystroke, or immediately on Enter. */
static gboolean
execute_search_cb(gpointer user_data)
{
    FtApp *app = user_data;
    app->search_debounce_id = 0;

    const gchar *text = app->search_entry
        ? gtk_editable_get_text(GTK_EDITABLE(app->search_entry))
        : (app->search_query ? app->search_query : "");

    g_clear_pointer(&app->search_query, g_free);
    app->search_query = g_strdup(text ? text : "");

    if (app->search_query[0] == '\0') {
        /* GTK may emit an empty search-changed while the entry is being set
         * up; navigating then would kick a playing video back to Home. */
        if (!app->search_origin_valid && app->active_view != FT_VIEW_SEARCH)
            return G_SOURCE_REMOVE;

        restore_search_origin(app);
        return G_SOURCE_REMOVE;
    }

    /* Typing more characters on the search page must not overwrite the
     * recorded origin with FT_VIEW_SEARCH. */
    if (app->active_view != FT_VIEW_SEARCH) {
        app->search_origin = app->active_view;
        app->search_origin_valid = TRUE;
        app->active_view = FT_VIEW_SEARCH;
        ft_app_render(app);
        ft_router_sync_hash(app);
    } else {
        /* Patch in place so the header entry keeps focus while typing. */
        ft_app_refresh(app);
    }

    /* The stack transition must not steal focus from the header entry. */
    if (app->search_entry)
        gtk_widget_grab_focus(app->search_entry);

    return G_SOURCE_REMOVE;
}

static void
on_header_search_changed(GtkSearchEntry *entry, gpointer user_data)
{
    (void)entry;
    FtApp *app = user_data;

    if (app->search_debounce_id > 0) {
        g_source_remove(app->search_debounce_id);
        app->search_debounce_id = 0;
    }
    app->search_debounce_id = g_timeout_add(300, execute_search_cb, app);
}

static void
on_header_search_activate(GtkSearchEntry *entry, gpointer user_data)
{
    (void)entry;
    FtApp *app = user_data;

    if (app->search_debounce_id > 0) {
        g_source_remove(app->search_debounce_id);
        app->search_debounce_id = 0;
    }
    execute_search_cb(app);
}

/* Escape in the search entry clears the query at once, bypassing the debounce.
 * A no-op when the entry is empty, so Escape can still leave fullscreen. */
static void
on_header_search_stop_search(GtkSearchEntry *entry, gpointer user_data)
{
    (void)entry;
    FtApp *app = user_data;

    gboolean had_query = app->search_query && app->search_query[0] != '\0';
    gboolean on_search = (app->active_view == FT_VIEW_SEARCH);
    if (!had_query && !on_search)
        return;

    if (app->search_debounce_id > 0) {
        g_source_remove(app->search_debounce_id);
        app->search_debounce_id = 0;
    }

    if (app->search_entry) {
        g_signal_handlers_block_by_func(app->search_entry,
                                        on_header_search_changed, app);
        gtk_editable_set_text(GTK_EDITABLE(app->search_entry), "");
        g_signal_handlers_unblock_by_func(app->search_entry,
                                          on_header_search_changed, app);
    }
    g_clear_pointer(&app->search_query, g_free);
    app->search_query = g_strdup("");

    restore_search_origin(app);
}

static void
on_home_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    FtApp *app = user_data;

    if (app->search_debounce_id > 0) {
        g_source_remove(app->search_debounce_id);
        app->search_debounce_id = 0;
    }

    if (app->search_entry) {
        g_signal_handlers_block_by_func(app->search_entry,
                                        on_header_search_changed, app);
        gtk_editable_set_text(GTK_EDITABLE(app->search_entry), "");
        g_signal_handlers_unblock_by_func(app->search_entry,
                                          on_header_search_changed, app);
    }

    ft_app_set_watch_video(app, NULL);
    ft_app_clear_selected_playlist(app);
    g_clear_pointer(&app->selected_channel_id, g_free);
    g_clear_pointer(&app->search_query, g_free);
    app->search_query = g_strdup("");
    app->search_origin_valid = FALSE;
    g_clear_pointer(&app->feed_filter, g_free);
    app->feed_filter = g_strdup("all");
    app->active_view = FT_VIEW_HOME;

    ft_app_render(app);
    ft_router_sync_hash(app);
}

/*
 * Playback shortcuts are handled in the capture phase so focused buttons
 * cannot consume arrow keys.  They are ignored while a text entry has focus.
 */
static gboolean
on_window_key_pressed(GtkEventControllerKey *controller, guint keyval,
                      guint keycode, GdkModifierType state, gpointer user_data)
{
    (void)controller; (void)keycode;
    FtApp *app = user_data;

    /* Leave desktop shortcuts (Ctrl+C, Super, Alt+Tab...) alone. */
    if (state & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK))
        return GDK_EVENT_PROPAGATE;

    GtkWidget *focus = app->window
        ? gtk_root_get_focus(GTK_ROOT(app->window)) : NULL;
    if (focus && (GTK_IS_EDITABLE(focus) || GTK_IS_TEXT(focus)))
        return GDK_EVENT_PROPAGATE;

    if (ft_view_watch_handle_key(app, keyval))
        return GDK_EVENT_STOP;
    return GDK_EVENT_PROPAGATE;
}

/*
 * Pages are retained for the lifetime of the window: navigation swaps the
 * visible stack page, and state changes are applied by each view's update()
 * function mutating live widgets.  No page is destroyed before the window.
 */

static const gchar *
view_page_name(FtView view)
{
    switch (view) {
    case FT_VIEW_HOME:            return "home";
    case FT_VIEW_CHANNEL:         return "channel";
    case FT_VIEW_LIBRARY:         return "library";
    case FT_VIEW_PLAYLIST_DETAIL: return "playlist";
    case FT_VIEW_SEARCH:          return "search";
    case FT_VIEW_WATCH:           return "watch";
    case FT_VIEW_ISOLATED:        return "isolated";
    }
    return "home";
}

static GtkWidget *
view_create(FtApp *app, FtView view)
{
    switch (view) {
    case FT_VIEW_HOME:            return ft_view_home_new(app);
    case FT_VIEW_CHANNEL:         return ft_view_channel_new(app, NULL);
    case FT_VIEW_LIBRARY:         return ft_view_library_new(app);
    case FT_VIEW_PLAYLIST_DETAIL: return ft_view_playlist_new(app, app->selected_playlist);
    case FT_VIEW_SEARCH:          return ft_view_search_new(app);
    case FT_VIEW_WATCH:           return ft_view_watch_new(app);
    case FT_VIEW_ISOLATED:        return ft_view_isolated_new(app, app->isolated_video_id);
    }
    return NULL;
}

static void
view_update(FtApp *app, FtView view)
{
    GtkWidget *page = app->view_pages[view];
    if (!page)
        return;

    switch (view) {
    case FT_VIEW_HOME:            ft_view_home_update(page, app); break;
    case FT_VIEW_CHANNEL:         ft_view_channel_update(page, app); break;
    case FT_VIEW_LIBRARY:         ft_view_library_update(page, app); break;
    case FT_VIEW_PLAYLIST_DETAIL: ft_view_playlist_update(page, app); break;
    case FT_VIEW_SEARCH:          ft_view_search_update(page, app); break;
    case FT_VIEW_WATCH:           ft_view_watch_update(page, app); break;
    case FT_VIEW_ISOLATED:        ft_view_isolated_update(page, app); break;
    }
}

void
ft_app_render_body(FtApp *app)
{
    ft_app_debug_render_body_count_inc();
    if (!app || !app->stack)
        return;

    FtView view = app->active_view;

    /* Leaving a media page stops playback but keeps the page.  Search is the
     * exception: it floats over the watch page, so playback continues. */
    const gchar *current = gtk_stack_get_visible_child_name(GTK_STACK(app->stack));
    const gchar *want = view_page_name(view);
    if (current && g_strcmp0(current, want) != 0) {
        /* A search result becomes the new origin, so clearing the still
         * populated query returns here rather than to the first page. */
        if (g_strcmp0(current, "search") == 0 &&
            view != FT_VIEW_SEARCH &&
            app->search_query && app->search_query[0] != '\0') {
            app->search_origin = view;
            app->search_origin_valid = TRUE;
        }

        if (g_strcmp0(current, "watch") == 0 ||
            g_strcmp0(current, "isolated") == 0) {
            if (app->media_fullscreen) {
                if (app->view_pages[FT_VIEW_WATCH])
                    ft_view_watch_exit_fullscreen(
                        app->view_pages[FT_VIEW_WATCH]);
                else {
                    app->media_fullscreen = FALSE;
                    gtk_window_unfullscreen(GTK_WINDOW(app->window));
                    GtkWidget *titlebar =
                        gtk_window_get_titlebar(GTK_WINDOW(app->window));
                    if (titlebar)
                        gtk_widget_set_visible(titlebar, TRUE);
                }
            }
            if (app->player && view != FT_VIEW_SEARCH) {
                if (g_strcmp0(current, "isolated") == 0)
                    ft_view_isolated_save_progress(app);
                else
                    ft_view_watch_save_progress(app);
                ft_player_stop(app->player);
            }
        }
    }

    if (!app->view_pages[view]) {
        GtkWidget *page = view_create(app, view);
        if (!page)
            return;
        app->view_pages[view] = page;
        gtk_stack_add_named(GTK_STACK(app->stack), page, want);
    }

    gtk_stack_set_visible_child_name(GTK_STACK(app->stack), want);
    view_update(app, view);
    apply_app_pointer_cursors(app);
}

void
ft_app_refresh(FtApp *app)
{
    if (!app || !app->stack)
        return;
    view_update(app, app->active_view);
    apply_app_pointer_cursors(app);
}

void
ft_app_render(FtApp *app)
{
    if (!app || !app->window) return;

    gboolean created_shell = FALSE;

    if (!app->shell_built) {
        install_app_css();
        app->stack = gtk_stack_new();
        gtk_stack_set_transition_type(GTK_STACK(app->stack),
                                      GTK_STACK_TRANSITION_TYPE_CROSSFADE);
        gtk_stack_set_transition_duration(GTK_STACK(app->stack), 180);

        GtkWidget *header = gtk_header_bar_new();
        gtk_header_bar_set_show_title_buttons(GTK_HEADER_BAR(header), TRUE);

        GtkWidget *home_btn = gtk_button_new_from_icon_name("go-home-symbolic");
        g_signal_connect(home_btn, "clicked", G_CALLBACK(on_home_clicked), app);
        gtk_header_bar_pack_start(GTK_HEADER_BAR(header), home_btn);

        GtkWidget *search = gtk_search_entry_new();
        gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(search),
                                              "Search Open Lecture");
        gtk_widget_set_size_request(search, 300, -1);
        /* GtkSearchEntry's own delay would stack on top of ours. */
        gtk_search_entry_set_search_delay(GTK_SEARCH_ENTRY(search), 0);
        if (app->search_query && *app->search_query)
            gtk_editable_set_text(GTK_EDITABLE(search), app->search_query);
        /* Connect after setting the text so it does not switch views. */
        g_signal_connect(search, "search-changed",
                         G_CALLBACK(on_header_search_changed), app);
        g_signal_connect(search, "activate",
                         G_CALLBACK(on_header_search_activate), app);
        g_signal_connect(search, "stop-search",
                         G_CALLBACK(on_header_search_stop_search), app);
        app->search_entry = search;
        gtk_header_bar_set_title_widget(GTK_HEADER_BAR(header), search);
        gtk_window_set_titlebar(GTK_WINDOW(app->window), header);

        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_window_set_child(GTK_WINDOW(app->window), box);
        gtk_box_append(GTK_BOX(box), app->stack);

        /* Capture phase, so arrow keys reach the player even when a button
         * elsewhere on the page has focus. */
        GtkEventController *key_ctrl = gtk_event_controller_key_new();
        gtk_event_controller_set_propagation_phase(key_ctrl,
                                                   GTK_PHASE_CAPTURE);
        g_signal_connect(key_ctrl, "key-pressed",
                         G_CALLBACK(on_window_key_pressed), app);
        gtk_widget_add_controller(GTK_WIDGET(app->window), key_ctrl);

        app->shell_built = TRUE;
        created_shell = TRUE;
    } else if (app->search_entry &&
               !gtk_widget_has_focus(app->search_entry)) {
        /* Sync the entry with programmatic changes (Home/Back clear the
         * query), but never overwrite text the user is editing. */
        const gchar *want = app->search_query ? app->search_query : "";
        const gchar *have = gtk_editable_get_text(GTK_EDITABLE(app->search_entry));
        if (g_strcmp0(want, have) != 0) {
            g_signal_handlers_block_by_func(app->search_entry,
                                            on_header_search_changed, app);
            gtk_editable_set_text(GTK_EDITABLE(app->search_entry), want);
            g_signal_handlers_unblock_by_func(app->search_entry,
                                              on_header_search_changed, app);
        }
    }

    ft_app_render_body(app);
    if (created_shell)
        gtk_window_present(GTK_WINDOW(app->window));
}

void
ft_app_scroll_main_to_top(FtApp *app, gboolean instant)
{
    (void)app; (void)instant;
}

void
ft_app_bump_revision(FtApp *app)
{
    app->data_revision++;
    app->all_videos_rev = G_MAXUINT;   /* invalidate caches */
    app->all_playlists_rev = G_MAXUINT;
}

FtVideo *
ft_app_lookup_video_copy(FtApp *app, const gchar *video_id)
{
    if (!app || !video_id)
        return NULL;

    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, app->data_cache);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        FtCatalog *cat = value;
        for (GList *l = cat->videos; l; l = l->next) {
            FtVideo *v = l->data;
            if (g_strcmp0(v->id, video_id) != 0)
                continue;

            FtVideo *copy = ft_video_copy(v);
            if (copy) {
                if (!copy->avatar_color)
                    copy->avatar_color = g_strdup("bg-red-600");
                if (!copy->initials)
                    copy->initials = g_strdup("YT");
            }
            return copy;
        }
    }
    return NULL;
}

/* Built-in playlists store bare video ids; merge in the full catalog copy so
 * every consumer sees a title, thumbnail and channel. */
void
ft_app_enrich_playlist(FtApp *app, FtPlaylist *pl)
{
    if (!app || !pl)
        return;

    for (GList *l = pl->videos; l; l = l->next) {
        FtVideo *pv = l->data;
        if (!pv || !pv->id)
            continue;

        FtVideo *full = ft_app_lookup_video_copy(app, pv->id);
        if (!full)
            continue;

        if ((!pv->title || !*pv->title) && full->title)
            pv->title = g_strdup(full->title);
        if ((!pv->duration || !*pv->duration) && full->duration)
            pv->duration = g_strdup(full->duration);
        if ((!pv->thumbnail || !g_str_has_prefix(pv->thumbnail, "http")) &&
            full->thumbnail) {
            g_free(pv->thumbnail);
            pv->thumbnail = g_strdup(full->thumbnail);
        }
        if ((!pv->channel_id || !*pv->channel_id) && full->channel_id) {
            g_free(pv->channel_id);
            pv->channel_id = g_strdup(full->channel_id);
        }
        if (ft_channel_name_is_placeholder(pv->channel_name) &&
            !ft_channel_name_is_placeholder(full->channel_name)) {
            g_free(pv->channel_name);
            pv->channel_name = g_strdup(full->channel_name);
        }
        if ((!pv->description || !*pv->description) && full->description)
            pv->description = g_strdup(full->description);
        if ((!pv->avatar_color || !*pv->avatar_color) && full->avatar_color) {
            g_free(pv->avatar_color);
            pv->avatar_color = g_strdup(full->avatar_color);
        }
        if ((!pv->initials || !*pv->initials ||
             g_strcmp0(pv->initials, "??") == 0) && full->initials) {
            g_free(pv->initials);
            pv->initials = g_strdup(full->initials);
        }

        ft_video_free(full);
    }

    /* Older hand-written catalogs omit playlist-level metadata even though
     * the children have it; inherit it from the first valid child. */
    if (ft_channel_name_is_placeholder(pl->channel_name)) {
        for (GList *l = pl->videos; l; l = l->next) {
            FtVideo *pv = l->data;
            if (pv && !ft_channel_name_is_placeholder(pv->channel_name)) {
                g_free(pl->channel_name);
                pl->channel_name = g_strdup(pv->channel_name);
                break;
            }
        }
    }
    if (!pl->thumbnail || !g_str_has_prefix(pl->thumbnail, "http")) {
        for (GList *l = pl->videos; l; l = l->next) {
            FtVideo *pv = l->data;
            if (pv && pv->thumbnail &&
                g_str_has_prefix(pv->thumbnail, "http")) {
                g_free(pl->thumbnail);
                pl->thumbnail = g_strdup(pv->thumbnail);
                break;
            }
        }
    }
}

void
ft_app_foreach_cached_video(FtApp *app, FtVideoVisitFunc func,
                            gpointer user_data)
{
    if (!app || !func)
        return;

    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, app->data_cache);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        FtCatalog *cat = value;
        for (GList *l = cat->videos; l; l = l->next) {
            if (!func(l->data, user_data))
                return;
        }
    }
}

void
ft_app_foreach_cached_playlist(FtApp *app, FtPlaylistVisitFunc func,
                               gpointer user_data)
{
    if (!app || !func)
        return;

    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, app->data_cache);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        FtCatalog *cat = value;
        for (GList *l = cat->playlists; l; l = l->next) {
            if (!func(l->data, user_data))
                return;
        }
    }
    for (GList *l = app->user_playlists; l; l = l->next) {
        if (!func(l->data, user_data))
            return;
    }
}

/* These are not cached: callers free the returned lists, and handing out
 * shared storage caused use-after-free crashes. */
GList *
ft_app_get_all_cached_videos(FtApp *app)
{
    GList *all = NULL;
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, app->data_cache);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        FtCatalog *cat = value;
        for (GList *l = cat->videos; l; l = l->next) {
            FtVideo *v = l->data;
            FtVideo *copy = ft_video_copy(v);
            if (!copy) continue;
            if (!copy->avatar_color)
                copy->avatar_color = g_strdup("bg-red-600");
            if (!copy->initials)
                copy->initials = g_strdup("YT");
            all = g_list_append(all, copy);
        }
    }
    return all;
}

GList *
ft_app_get_all_cached_playlists(FtApp *app)
{
    GList *all = NULL;
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, app->data_cache);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        FtCatalog *cat = value;
        for (GList *l = cat->playlists; l; l = l->next) {
            FtPlaylist *copy = ft_playlist_copy(l->data);
            ft_app_enrich_playlist(app, copy);
            all = g_list_append(all, copy);
        }
    }
    for (GList *l = app->user_playlists; l; l = l->next) {
        FtPlaylist *copy = ft_playlist_copy(l->data);
        ft_app_enrich_playlist(app, copy);
        all = g_list_append(all, copy);
    }
    return all;
}

gboolean
ft_app_is_user_playlist(FtApp *app, const gchar *playlist_id)
{
    if (!app || !playlist_id)
        return FALSE;
    for (GList *l = app->user_playlists; l; l = l->next) {
        FtPlaylist *p = l->data;
        if (p && g_strcmp0(p->id, playlist_id) == 0)
            return TRUE;
    }
    return FALSE;
}

gboolean
ft_app_save_user_playlist(FtApp *app, FtPlaylist *playlist)
{
    g_return_val_if_fail(app != NULL, FALSE);
    if (!playlist || !playlist->id || !*playlist->id)
        return FALSE;

    FtPlaylist *copy = ft_playlist_copy(playlist);
    if (!copy)
        return FALSE;

    gboolean replaced = FALSE;
    for (GList *l = app->user_playlists; l; l = l->next) {
        FtPlaylist *existing = l->data;
        if (existing && g_strcmp0(existing->id, copy->id) == 0) {
            ft_playlist_free(existing);
            l->data = copy;
            replaced = TRUE;
            break;
        }
    }
    if (!replaced)
        app->user_playlists = g_list_append(app->user_playlists, copy);

    gboolean saved = FALSE;
    gchar *path = ft_storage_default_path();
    FtStorage storage;
    if (ft_storage_open(path, &storage)) {
        saved = ft_storage_save_playlist(&storage, copy);
        ft_storage_close(&storage);
    }
    g_free(path);
    ft_app_bump_revision(app);
    return saved;
}

gboolean
ft_app_delete_user_playlist(FtApp *app, const gchar *playlist_id)
{
    g_return_val_if_fail(app != NULL && playlist_id != NULL, FALSE);

    gboolean removed = FALSE;
    for (GList *l = app->user_playlists; l; l = l->next) {
        FtPlaylist *p = l->data;
        if (p && g_strcmp0(p->id, playlist_id) == 0) {
            app->user_playlists = g_list_delete_link(app->user_playlists, l);
            ft_playlist_free(p);
            removed = TRUE;
            break;
        }
    }

    gboolean deleted = FALSE;
    gchar *path = ft_storage_default_path();
    FtStorage storage;
    if (ft_storage_open(path, &storage)) {
        deleted = ft_storage_delete_playlist(&storage, playlist_id);
        ft_storage_close(&storage);
    }
    g_free(path);
    if (removed || deleted)
        ft_app_bump_revision(app);
    return removed || deleted;
}

FtPlaylist *
ft_app_find_playlist_for_video(FtApp *app, const gchar *video_id)
{
    if (!video_id) return NULL;

    FtPlaylist *found = NULL;
    GList *pls = ft_app_get_all_cached_playlists(app);
    for (GList *l = pls; l && !found; l = l->next) {
        FtPlaylist *p = l->data;
        for (GList *v = p->videos; v; v = v->next) {
            FtVideo *vid = v->data;
            if (g_strcmp0(vid->id, video_id) == 0) { found = ft_playlist_copy(p); break; }
        }
    }
    g_list_free_full(pls, (GDestroyNotify)ft_playlist_free);
    return found;
}

void
ft_app_set_watch_video(FtApp *app, FtVideo *owned)
{
    g_return_if_fail(app != NULL);
    g_clear_pointer(&app->watch_video, ft_video_free);
    app->watch_video = owned;
    app->watch_rev++;
}

void
ft_app_clear_selected_playlist(FtApp *app)
{
    g_return_if_fail(app != NULL);
    g_clear_pointer(&app->selected_playlist, ft_playlist_free);
    app->watch_rev++;
}

void
ft_app_set_selected_playlist(FtApp *app, FtPlaylist *owned)
{
    g_return_if_fail(app != NULL);
    ft_app_enrich_playlist(app, owned);
    g_clear_pointer(&app->selected_playlist, ft_playlist_free);
    app->selected_playlist = owned;
    app->watch_rev++;
}

const gchar *
ft_app_classify_video_subject(FtApp *app, FtVideo *video)
{
    (void)app;
    return ft_classify_subject(video ? video->description : NULL);
}
