/*
 * Thumbnail overlay with a duration badge, then avatar and two text lines.
 * Everything is a real widget so it measures itself; the earlier Cairo card
 * painted at fixed offsets and clipped its title once maximized.
 */

#include <string.h>

#include "ui/widgets/video_card.h"
#include "ui/widgets/avatar.h"
#include "ui/widgets/thumb_async.h"

struct _FtVideoCard {
    GtkBox parent_instance;

    FtVideo *video;             /* owned deep copy */

    GtkWidget *picture;         /* thumbnail GtkPicture */
    GtkWidget *duration_label;  /* duration / playlist badge */
    GtkWidget *title_label;
    GtkWidget *channel_label;
    GtkWidget *avatar_label;
    GtkWidget *remove_button;
    gboolean removable;
    gchar *thumb_key;           /* owned: video id + thumbnail URL */
};

G_DEFINE_TYPE(FtVideoCard, ft_video_card, GTK_TYPE_BOX)

enum {
    VIDEO_ACTIVATED,
    VIDEO_REMOVE_REQUESTED,
    LAST_SIGNAL
};

static guint video_card_signals[LAST_SIGNAL] = { 0 };

static void
card_css(void)
{
    static GtkCssProvider *css = NULL;
    if (css)
        return;

    css = gtk_css_provider_new();
    gtk_css_provider_load_from_string(css,
        ".ft-video-card {"
        "  background-color: transparent;"
        "  border-radius: 14px;"
        "  padding: 4px;"
        "}"
        ".ft-video-card:hover {"
        "  background-color: rgba(127,127,127,0.10);"
        "}"
        ".ft-card-thumb {"
        "  background-color: #1f1f1f;"
        "  border-radius: 10px;"
        "}"
        ".ft-card-thumb-image {"
        "  background-color: #1f1f1f;"
        "  border-radius: 10px;"
        "}"
        ".ft-duration-badge {"
        "  background-color: rgba(0,0,0,0.82);"
        "  color: #ffffff;"
        "  font-weight: 700;"
        "  font-size: 0.76rem;"
        "  border-radius: 4px;"
        "  padding: 1px 6px;"
        "}"
        ".ft-card-title {"
        "  color: #f1f1f1;"
        "  font-weight: 700;"
        "  font-size: 0.98rem;"
        "}"
        ".ft-card-channel {"
        "  color: #aaaaaa;"
        "  font-size: 0.85rem;"
        "}"
        ".ft-card-avatar {"
        "  border-radius: 999px;"
        "  color: #ffffff;"
        "  font-weight: 700;"
        "  font-size: 0.72rem;"
        "}"
        ".ft-av-red { background-color: #dc2626; }"
        ".ft-av-emerald { background-color: #059669; }"
        ".ft-av-amber { background-color: #d97706; }"
        ".ft-av-indigo { background-color: #4f46e5; }"
        ".ft-av-default { background-color: #0f766e; }"
        ".ft-card-remove {"
        "  min-width: 24px;"
        "  min-height: 24px;"
        "  padding: 0;"
        "  border-radius: 999px;"
        "  opacity: 0.55;"
        "}"
        ".ft-card-remove:hover {"
        "  opacity: 1;"
        "  background-color: rgba(255,255,255,0.12);"
        "}");

    gtk_style_context_add_provider_for_display(
        gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
}

static void
set_label_text(GtkWidget *label, const gchar *text, const gchar *fallback)
{
    gtk_label_set_text(GTK_LABEL(label),
                       (text && *text) ? text : fallback);
}

static gchar *
initials_from_name(const gchar *name)
{
    if (!name || !*name)
        return g_strdup("PL");

    gunichar first = g_utf8_get_char(name);
    gunichar second = 0;
    const gchar *space = strchr(name, ' ');
    if (space) {
        const gchar *p = space;
        while (*p == ' ')
            p++;
        if (*p)
            second = g_utf8_get_char(p);
    }

    gchar buf[12] = { 0 };
    gint n = g_unichar_to_utf8(g_unichar_toupper(first), buf);
    if (second)
        n += g_unichar_to_utf8(g_unichar_toupper(second), buf + n);
    buf[n] = '\0';
    return g_strdup(buf);
}

FtVideo *
ft_video_card_item_from_playlist(const FtPlaylist *playlist)
{
    if (!playlist)
        return NULL;

    FtVideo *v = ft_video_new();
    v->id = g_strdup(playlist->id ? playlist->id : "");
    v->title = g_strdup(playlist->title ? playlist->title : "Playlist");

    /* Older playlists omit their channel name; inherit it from a child. */
    const gchar *channel = playlist->channel_name;
    if (ft_channel_name_is_placeholder(channel)) {
        for (GList *l = playlist->videos; l; l = l->next) {
            FtVideo *child = l->data;
            if (child && !ft_channel_name_is_placeholder(child->channel_name)) {
                channel = child->channel_name;
                break;
            }
        }
    }
    v->channel_name = g_strdup(ft_channel_name_is_placeholder(channel)
                                   ? "YouTube Channel" : channel);
    v->initials = initials_from_name(v->channel_name);
    v->avatar_color = g_strdup("bg-indigo-600");

    guint count = playlist->video_count;
    if (count == 0)
        count = g_list_length(playlist->videos);
    v->duration = g_strdup_printf("≡ %u Video%s", count,
                                  count == 1 ? "" : "s");

    /* Fall back to a child's thumbnail, then to a synthesized URL, so the
     * card never shows a blank cell. */
    const gchar *thumb = playlist->thumbnail;
    gchar *synthesized = NULL;
    if (!thumb || !*thumb || !g_str_has_prefix(thumb, "http")) {
        thumb = NULL;
        for (GList *l = playlist->videos; l; l = l->next) {
            FtVideo *child = l->data;
            if (child && child->thumbnail &&
                g_str_has_prefix(child->thumbnail, "http")) {
                thumb = child->thumbnail;
                break;
            }
        }
        if (!thumb) {
            for (GList *l = playlist->videos; l; l = l->next) {
                FtVideo *child = l->data;
                if (child && child->id && strlen(child->id) == 11) {
                    synthesized = g_strdup_printf(
                        "https://i.ytimg.com/vi/%s/maxresdefault.jpg",
                        child->id);
                    thumb = synthesized;
                    break;
                }
            }
        }
    }
    v->thumbnail = g_strdup(thumb);
    g_free(synthesized);

    return v;
}

void
ft_video_card_set_video(FtVideoCard *card, FtVideo *video)
{
    g_return_if_fail(FT_IS_VIDEO_CARD(card));

    g_clear_pointer(&card->video, ft_video_free);
    card->video = video ? ft_video_copy(video) : NULL;

    FtVideo *v = card->video;
    set_label_text(card->title_label,
                   v ? v->title : NULL, "Untitled video");
    gtk_widget_set_tooltip_text(card->title_label,
                                v && v->title ? v->title : NULL);
    set_label_text(card->channel_label,
                   v ? v->channel_name : NULL, "");

    if (v && v->duration && *v->duration) {
        gtk_label_set_text(GTK_LABEL(card->duration_label), v->duration);
        gtk_widget_set_visible(card->duration_label, TRUE);
    } else {
        gtk_label_set_text(GTK_LABEL(card->duration_label), "");
        gtk_widget_set_visible(card->duration_label, FALSE);
    }

    set_label_text(card->avatar_label,
                   v ? v->initials : NULL, "YT");

    ft_avatar_apply(card->avatar_label,
                    v ? v->channel_name : NULL,
                    v ? v->initials : NULL);

    /* Disk cache, network and decode all happen on a worker; the picture's
     * request token drops stale results.  Missing catalog URLs are synthesized
     * from the video id inside the loader.  Metadata-only updates leave the
     * thumbnail request untouched; a failed request clears its token so this
     * check lets the next update retry. */
    gchar *thumb_key = g_strdup_printf("%s|%s",
                                       v && v->id ? v->id : "",
                                       v && v->thumbnail ? v->thumbnail : "");
    if (g_strcmp0(card->thumb_key, thumb_key) != 0 ||
        !ft_thumb_async_picture_has_request(card->picture)) {
        g_free(card->thumb_key);
        card->thumb_key = thumb_key;
        ft_thumb_async_load_picture(card->picture,
                                    v ? v->id : NULL,
                                    v ? v->thumbnail : NULL);
    } else {
        g_free(thumb_key);
    }
}

FtVideo *
ft_video_card_get_video(FtVideoCard *card)
{
    g_return_val_if_fail(FT_IS_VIDEO_CARD(card), NULL);
    return card->video;
}

static gboolean
ft_video_card_click(GtkGestureClick *gesture, gint n_press, gdouble x, gdouble y,
                    gpointer user_data)
{
    (void)gesture; (void)n_press;
    FtVideoCard *card = FT_VIDEO_CARD(user_data);

    /* The remove button sits inside the clickable card.  Its own click
     * handler emits the removal; do not also open the video. */
    if (card->remove_button && gtk_widget_get_visible(card->remove_button) &&
        gtk_widget_get_mapped(GTK_WIDGET(card))) {
        GtkWidget *picked = gtk_widget_pick(GTK_WIDGET(card), x, y,
                                            GTK_PICK_DEFAULT);
        for (GtkWidget *w = picked; w; w = gtk_widget_get_parent(w)) {
            if (w == card->remove_button)
                return TRUE;
        }
    }

    if (card->video && card->video->id)
        g_signal_emit(card, video_card_signals[VIDEO_ACTIVATED], 0,
                      card->video->id);
    return TRUE;
}

static void
ft_video_card_remove_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    FtVideoCard *card = FT_VIDEO_CARD(user_data);
    if (card->video && card->video->id)
        g_signal_emit(card, video_card_signals[VIDEO_REMOVE_REQUESTED], 0,
                      card->video->id);
}

void
ft_video_card_set_removable(FtVideoCard *card, gboolean removable)
{
    g_return_if_fail(FT_IS_VIDEO_CARD(card));
    card->removable = removable;
    if (card->remove_button)
        gtk_widget_set_visible(card->remove_button, removable);
}

static GtkWidget *
card_widget(FtVideoCard *card, const gchar *css)
{
    GtkWidget *w = gtk_label_new(NULL);
    gtk_widget_set_halign(w, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(w), 0);
    gtk_widget_add_css_class(w, css);
    return w;
}

static void
ft_video_card_build(FtVideoCard *card)
{
    card_css();

    gtk_orientable_set_orientation(GTK_ORIENTABLE(card),
                                   GTK_ORIENTATION_VERTICAL);
    gtk_box_set_spacing(GTK_BOX(card), 10);
    gtk_widget_add_css_class(GTK_WIDGET(card), "ft-video-card");
    gtk_widget_set_hexpand(GTK_WIDGET(card), TRUE);
    gtk_widget_set_size_request(GTK_WIDGET(card), 160, -1);
    gtk_widget_set_cursor_from_name(GTK_WIDGET(card), "pointer");

    /* Do not use a GtkAspectFrame here: it keeps a fixed measured height, so a
     * wider card gets a centred picture with side bars.  A GtkPicture with
     * CONTENT_FIT_COVER and a 16:9 paintable does height-for-width itself and
     * fills the cell; the placeholder keeps the measurement valid while the
     * real thumbnail is fetched. */
    GtkWidget *overlay = gtk_overlay_new();
    gtk_widget_add_css_class(overlay, "ft-card-thumb");
    gtk_widget_set_size_request(overlay, 160, 90);
    gtk_widget_set_hexpand(overlay, TRUE);
    gtk_widget_set_overflow(overlay, GTK_OVERFLOW_HIDDEN);

    card->picture = gtk_picture_new();
    gtk_widget_set_hexpand(card->picture, TRUE);
    gtk_widget_set_vexpand(card->picture, TRUE);
    gtk_widget_set_overflow(card->picture, GTK_OVERFLOW_HIDDEN);
    gtk_widget_set_size_request(card->picture, 160, 90);
    gtk_picture_set_can_shrink(GTK_PICTURE(card->picture), TRUE);
    gtk_picture_set_content_fit(GTK_PICTURE(card->picture),
                                GTK_CONTENT_FIT_COVER);
    gtk_picture_set_paintable(GTK_PICTURE(card->picture),
                              ft_thumb_placeholder());
    gtk_widget_add_css_class(card->picture, "ft-card-thumb-image");

    gtk_overlay_set_child(GTK_OVERLAY(overlay), card->picture);

    card->duration_label = gtk_label_new(NULL);
    gtk_widget_set_halign(card->duration_label, GTK_ALIGN_END);
    gtk_widget_set_valign(card->duration_label, GTK_ALIGN_END);
    gtk_widget_set_margin_end(card->duration_label, 8);
    gtk_widget_set_margin_bottom(card->duration_label, 8);
    gtk_widget_add_css_class(card->duration_label, "ft-duration-badge");
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), card->duration_label);

    gtk_box_append(GTK_BOX(card), overlay);

    GtkWidget *meta = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_hexpand(meta, TRUE);

    card->avatar_label = gtk_label_new("YT");
    gtk_widget_set_size_request(card->avatar_label, 36, 36);
    gtk_widget_set_halign(card->avatar_label, GTK_ALIGN_START);
    gtk_widget_set_valign(card->avatar_label, GTK_ALIGN_START);
    gtk_widget_add_css_class(card->avatar_label, "ft-card-avatar");
    gtk_box_append(GTK_BOX(meta), card->avatar_label);

    GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_hexpand(text, TRUE);
    gtk_widget_set_valign(text, GTK_ALIGN_START);

    card->title_label = gtk_label_new(NULL);
    gtk_widget_set_halign(card->title_label, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(card->title_label), 0);
    gtk_label_set_wrap(GTK_LABEL(card->title_label), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(card->title_label),
                            PANGO_WRAP_WORD_CHAR);
    gtk_label_set_lines(GTK_LABEL(card->title_label), 2);
    gtk_label_set_ellipsize(GTK_LABEL(card->title_label), PANGO_ELLIPSIZE_END);
    /* Without a cap, one long title widens every homogeneous FlowBox column
     * and only two or three fit on a normal window. */
    gtk_label_set_max_width_chars(GTK_LABEL(card->title_label), 16);
    gtk_widget_set_hexpand(card->title_label, TRUE);
    gtk_widget_add_css_class(card->title_label, "ft-card-title");

    card->channel_label = card_widget(card, "ft-card-channel");
    gtk_label_set_ellipsize(GTK_LABEL(card->channel_label),
                            PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(card->channel_label), 16);
    gtk_widget_set_hexpand(card->channel_label, TRUE);

    gtk_box_append(GTK_BOX(text), card->title_label);
    gtk_box_append(GTK_BOX(text), card->channel_label);
    gtk_box_append(GTK_BOX(meta), text);

    card->remove_button = gtk_button_new_from_icon_name("window-close-symbolic");
    gtk_widget_add_css_class(card->remove_button, "flat");
    gtk_widget_add_css_class(card->remove_button, "ft-card-remove");
    gtk_widget_set_halign(card->remove_button, GTK_ALIGN_END);
    gtk_widget_set_valign(card->remove_button, GTK_ALIGN_START);
    gtk_widget_set_tooltip_text(card->remove_button,
                               "Remove from Continue Watching");
    gtk_widget_set_visible(card->remove_button, FALSE);
    g_signal_connect(card->remove_button, "clicked",
                     G_CALLBACK(ft_video_card_remove_clicked), card);
    gtk_box_append(GTK_BOX(meta), card->remove_button);

    gtk_box_append(GTK_BOX(card), meta);
}

GtkWidget *
ft_video_card_new(FtVideo *video)
{
    FtVideoCard *card = g_object_new(FT_TYPE_VIDEO_CARD, NULL);
    ft_video_card_set_video(card, video);
    return GTK_WIDGET(card);
}

static void
ft_video_card_dispose(GObject *object)
{
    FtVideoCard *card = FT_VIDEO_CARD(object);
    g_clear_pointer(&card->video, ft_video_free);
    g_clear_pointer(&card->thumb_key, g_free);
    G_OBJECT_CLASS(ft_video_card_parent_class)->dispose(object);
}

static void
ft_video_card_class_init(FtVideoCardClass *klass)
{
    GObjectClass *oclass = G_OBJECT_CLASS(klass);
    oclass->dispose = ft_video_card_dispose;

    video_card_signals[VIDEO_ACTIVATED] = g_signal_new(
        FT_VIDEO_CARD_SIGNAL_ACTIVATED, G_TYPE_FROM_CLASS(klass),
        G_SIGNAL_RUN_LAST, 0, NULL, NULL, g_cclosure_marshal_generic,
        G_TYPE_NONE, 1, G_TYPE_STRING);
    video_card_signals[VIDEO_REMOVE_REQUESTED] = g_signal_new(
        FT_VIDEO_CARD_SIGNAL_REMOVE, G_TYPE_FROM_CLASS(klass),
        G_SIGNAL_RUN_LAST, 0, NULL, NULL, g_cclosure_marshal_generic,
        G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
ft_video_card_init(FtVideoCard *card)
{
    ft_video_card_build(card);

    GtkGesture *click = gtk_gesture_click_new();
    gtk_widget_add_controller(GTK_WIDGET(card), GTK_EVENT_CONTROLLER(click));
    g_signal_connect(click, "pressed", G_CALLBACK(ft_video_card_click), card);
}
