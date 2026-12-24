#ifndef OPENLECTURE_CONFIG_H
#define OPENLECTURE_CONFIG_H

#define OPENLECTURE_VERSION "3.0.2"
/* GApplication IDs must not include the .desktop suffix.  Plasma and GNOME
 * compare the Wayland app_id with the desktop entry name without that suffix;
 * "com.openlecture.desktop" fails the comparison and yields a generic icon. */
#define OPENLECTURE_APP_ID "com.openlecture"
#define OPENLECTURE_CATALOG_VERSION 25

#define INVIDIOUS_INSTANCE_COUNT 5
static const char * const INVIDIOUS_INSTANCES[INVIDIOUS_INSTANCE_COUNT] = {
    "https://inv.tux.pizza",
    "https://vid.puffyan.us",
    "https://invidious.nerdvpn.de",
    "https://iv.ggtyler.dev",
    "https://invidious.lunar.icu"
};

/* Timeouts in milliseconds. */
#define API_FETCH_TIMEOUT_MS 3500
#define API_CONNECT_TIMEOUT_MS 3000

#define YT_THUMBNAIL_BASE "https://i.ytimg.com/vi/"
#define YT_THUMBNAIL_SUFFIX "/hqdefault.jpg"
#define YT_THUMBNAIL_MAXRES "/maxresdefault.jpg"

#define YT_EMBED_HOST "https://www.youtube.com"
#define YT_EMBED_NOCookie_HOST "https://www.youtube-nocookie.com"

#define WINDOW_DEFAULT_WIDTH 1280
#define WINDOW_DEFAULT_HEIGHT 820
#define WINDOW_MIN_WIDTH 940
#define WINDOW_MIN_HEIGHT 620
#define GRID_PAGE_SIZE 48

#endif /* OPENLECTURE_CONFIG_H */
