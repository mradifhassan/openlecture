/*
 * Off-thread thumbnail loader.  Disk I/O, HTTP and image decoding happen on a
 * GTask worker thread; the main thread only creates the request and applies
 * the finished texture.  Cache layout is
 * $XDG_CACHE_HOME/openlecture/thumbs/<youtube-id>.jpg, keyed by the 11-character
 * id extracted from the URL so a playlist card reuses its first video's entry.
 * The token stored on the picture makes stale results harmless.
 */

#include <string.h>
#include <glib/gstdio.h>
#include <curl/curl.h>

#include "ui/widgets/thumb_async.h"
#include "api.h"

#define THUMB_DECODE_W 640
#define THUMB_DECODE_H 360
/* Decode larger than the final texture so a 4:3 source (hqdefault is 480x360
 * with baked-in bars) can be centre-cropped to 16:9. */
#define THUMB_SOURCE_W 960
#define THUMB_SOURCE_H 540
/* Rejects YouTube's 120x90 "maxres unavailable" placeholder; the smallest real
 * rung is mqdefault at 320x180.  The test uses source dimensions, because a
 * post-decode test would see the upscaled 720x540 frame instead. */
#define THUMB_MIN_SOURCE_W 200
#define YT_ID_LEN 11

/* Intrinsic size reported by the wrapper.  GtkPicture treats a paintable's
 * pixel width as its natural width, so a 960 px texture would force giant
 * two-column rows in a homogeneous GtkFlowBox. */
#define THUMB_CARD_W 160
#define THUMB_CARD_H 90

typedef struct {
    GtkWidget *picture;    /* strong ref while the fetch is in flight */
    gchar *token;          /* identifies this request on the picture */
} ThumbWaiter;

typedef struct {
    gchar *cache_path;     /* owned, dedupe key */
    gchar **urls;          /* NULL-terminated candidates, best first */
    GCancellable *cancellable;
    GdkPixbuf *pixbuf;     /* written by the worker, read on the main thread */
    GList *waiters;        /* ThumbWaiter*; main thread only */
} ThumbFetch;

/* Main-thread only: cache_path -> ThumbFetch*.  Concurrent requests for the
 * same image share one worker; entries are removed when the fetch completes
 * or is cancelled. */
static GHashTable *g_thumb_inflight = NULL;

/* Never NULL: GtkPicture only reports height-for-width when it has a
 * paintable whose aspect ratio it can use. */
static GdkTexture *thumb_placeholder_texture;

GdkPaintable *
ft_thumb_placeholder(void)
{
    if (!thumb_placeholder_texture) {
        enum { W = 16, H = 9 };
        const gsize stride = W * 4;
        guint8 *pixels = g_malloc(stride * H);
        for (gsize i = 0; i < stride * H; i += 4) {
            pixels[i + 0] = 0x1f;
            pixels[i + 1] = 0x1f;
            pixels[i + 2] = 0x1f;
            pixels[i + 3] = 0xff;
        }
        GBytes *bytes = g_bytes_new_take(pixels, stride * H);
        thumb_placeholder_texture = gdk_memory_texture_new(
            W, H, GDK_MEMORY_R8G8B8A8, bytes, stride);
        g_bytes_unref(bytes);
    }
    return GDK_PAINTABLE(thumb_placeholder_texture);
}

static size_t
thumb_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    GByteArray *buf = userdata;
    g_byte_array_append(buf, (const guint8 *)ptr, size * nmemb);
    return size * nmemb;
}

/*
 * Forwards drawing to the real texture but reports a constant 160x90
 * intrinsic size, so the grid keeps compact columns while the card still
 * renders a sharper texture in a larger allocation.
 */

typedef struct {
    GObject parent_instance;
    GdkPaintable *child;
} FtThumbPaintable;

typedef struct {
    GObjectClass parent_class;
} FtThumbPaintableClass;

static void ft_thumb_paintable_paintable_init(GdkPaintableInterface *iface);

G_DEFINE_TYPE_WITH_CODE(FtThumbPaintable, ft_thumb_paintable, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(GDK_TYPE_PAINTABLE,
                                              ft_thumb_paintable_paintable_init))

static void
ft_thumb_paintable_dispose(GObject *object)
{
    FtThumbPaintable *self = (FtThumbPaintable *)object;
    if (self->child) {
        g_signal_handlers_disconnect_by_data(self->child, self);
        g_clear_object(&self->child);
    }
    G_OBJECT_CLASS(ft_thumb_paintable_parent_class)->dispose(object);
}

static void
ft_thumb_paintable_class_init(FtThumbPaintableClass *klass)
{
    G_OBJECT_CLASS(klass)->dispose = ft_thumb_paintable_dispose;
}

static void
ft_thumb_paintable_init(FtThumbPaintable *self)
{
    self->child = NULL;
}

static int
ft_thumb_paintable_width(GdkPaintable *paintable)
{
    (void)paintable;
    return THUMB_CARD_W;
}

static int
ft_thumb_paintable_height(GdkPaintable *paintable)
{
    (void)paintable;
    return THUMB_CARD_H;
}

static double
ft_thumb_paintable_aspect(GdkPaintable *paintable)
{
    (void)paintable;
    return (double)THUMB_CARD_W / (double)THUMB_CARD_H;
}

static GdkPaintableFlags
ft_thumb_paintable_flags(GdkPaintable *paintable)
{
    (void)paintable;
    return GDK_PAINTABLE_STATIC_CONTENTS | GDK_PAINTABLE_STATIC_SIZE;
}

static void
ft_thumb_paintable_snapshot(GdkPaintable *paintable, GtkSnapshot *snapshot,
                            gdouble width, gdouble height)
{
    FtThumbPaintable *self = (FtThumbPaintable *)paintable;
    if (self->child)
        gdk_paintable_snapshot(self->child, snapshot, width, height);
}

static void
ft_thumb_paintable_child_invalidate(GdkPaintable *child, gpointer user_data)
{
    (void)child;
    FtThumbPaintable *self = user_data;
    gdk_paintable_invalidate_contents(GDK_PAINTABLE(self));
}

static void
ft_thumb_paintable_paintable_init(GdkPaintableInterface *iface)
{
    iface->get_intrinsic_width = ft_thumb_paintable_width;
    iface->get_intrinsic_height = ft_thumb_paintable_height;
    iface->get_intrinsic_aspect_ratio = ft_thumb_paintable_aspect;
    iface->get_flags = ft_thumb_paintable_flags;
    iface->snapshot = ft_thumb_paintable_snapshot;
}

GdkPaintable *
ft_thumb_fixed_paintable_new(GdkPaintable *child)
{
    FtThumbPaintable *self =
        g_object_new(ft_thumb_paintable_get_type(), NULL);
    if (child) {
        self->child = g_object_ref(child);
        g_signal_connect(child, "invalidate-contents",
                         G_CALLBACK(ft_thumb_paintable_child_invalidate),
                         self);
    }
    return GDK_PAINTABLE(self);
}

static gboolean
looks_like_youtube_id(const gchar *id)
{
    if (!id || strlen(id) != YT_ID_LEN)
        return FALSE;
    for (const gchar *p = id; *p; p++) {
        if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_')
            return FALSE;
    }
    return TRUE;
}

/* Prefers the id embedded in a YouTube thumbnail URL, then the caller's id;
 * anything else is sanitised for use as a cache filename. */
static gchar *
thumb_cache_key(const gchar *video_id, const gchar *url)
{
    if (url) {
        const gchar *marker = strstr(url, "/vi/");
        if (marker) {
            marker += 4;
            const gchar *slash = strchr(marker, '/');
            if (slash && slash - marker == YT_ID_LEN)
                return g_strndup(marker, YT_ID_LEN);
        }
    }

    if (looks_like_youtube_id(video_id))
        return g_strdup(video_id);

    if (video_id && *video_id) {
        GString *safe = g_string_new(NULL);
        for (const gchar *p = video_id; *p; p++) {
            if (g_ascii_isalnum(*p) || *p == '-' || *p == '_')
                g_string_append_c(safe, *p);
            else
                g_string_append_c(safe, '_');
        }
        return g_string_free(safe, FALSE);
    }

    return g_compute_checksum_for_string(G_CHECKSUM_SHA1, url ? url : "thumb", -1);
}

static gchar *
thumb_cache_path(const gchar *video_id, const gchar *url)
{
    gchar *key = thumb_cache_key(video_id, url);
    gchar *dir = g_build_filename(g_get_user_cache_dir(), "openlecture",
                                  "thumbs", NULL);
    gchar *file = g_strdup_printf("%s.jpg", key);
    gchar *path = g_build_filename(dir, file, NULL);
    g_free(dir);
    g_free(file);
    g_free(key);
    return path;
}

static gchar *
thumb_url_video_id(const gchar *url)
{
    if (!url)
        return NULL;
    const gchar *marker = strstr(url, "/vi/");
    if (!marker)
        return NULL;
    marker += 4;
    const gchar *slash = strchr(marker, '/');
    if (!slash || slash - marker != YT_ID_LEN)
        return NULL;
    for (const gchar *p = marker; p < slash; p++)
        if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_')
            return NULL;
    return g_strndup(marker, YT_ID_LEN);
}

/* Builds a best-first URL list: maxresdefault (1280x720), hqdefault (480x360),
 * then mqdefault (320x180).  The last two always exist, even for older videos
 * whose maxres image is absent. */
static gchar **
thumb_resolve_urls(const gchar *video_id, const gchar *url)
{
    GPtrArray *out = g_ptr_array_new_with_free_func(g_free);

    if (url && *url) {
        gchar *id = thumb_url_video_id(url);
        if (id && strstr(url, "ytimg.com")) {
            const gchar *marker = strstr(url, "/vi/");
            gchar *base = g_strndup(url, marker - url);

            if (strstr(url, "maxresdefault"))
                g_ptr_array_add(out, g_strdup(url));
            else
                g_ptr_array_add(out, g_strdup_printf(
                    "%s/vi/%s/maxresdefault.jpg", base, id));
            g_ptr_array_add(out, g_strdup_printf(
                "%s/vi/%s/hqdefault.jpg", base, id));
            g_ptr_array_add(out, g_strdup_printf(
                "%s/vi/%s/mqdefault.jpg", base, id));

            g_free(base);
            g_free(id);
        } else {
            g_ptr_array_add(out, g_strdup(url));
        }
    } else if (looks_like_youtube_id(video_id)) {
        g_ptr_array_add(out, g_strdup_printf(
            "https://i.ytimg.com/vi/%s/maxresdefault.jpg", video_id));
        g_ptr_array_add(out, g_strdup_printf(
            "https://i.ytimg.com/vi/%s/hqdefault.jpg", video_id));
        g_ptr_array_add(out, g_strdup_printf(
            "https://i.ytimg.com/vi/%s/mqdefault.jpg", video_id));
    }

    g_ptr_array_add(out, NULL);
    return (gchar **)g_ptr_array_free(out, FALSE);
}

/* Exposed so the smoke test can verify the fallback chain without networking. */
gchar **
ft_thumb_url_candidates(const gchar *video_id, const gchar *url)
{
    return thumb_resolve_urls(video_id, url);
}

/* Crops to a strict 16:9 frame and scales it; otherwise a 4:3 source makes
 * height-for-width turn the whole card 4:3 and shows its black bars. */
static GdkPixbuf *
thumb_crop_16_9(GdkPixbuf *src)
{
    if (!src)
        return NULL;

    gint w = gdk_pixbuf_get_width(src);
    gint h = gdk_pixbuf_get_height(src);
    gint cw = w, ch = h;

    if ((gint64)w * 9 > (gint64)h * 16)
        cw = (h * 16) / 9;          /* too wide: trim the sides */
    else if ((gint64)w * 9 < (gint64)h * 16)
        ch = (w * 9) / 16;          /* too tall: trim top/bottom bars */

    if (cw == w && ch == h) {
        if (w == THUMB_DECODE_W && h == THUMB_DECODE_H)
            return src;
        GdkPixbuf *scaled = gdk_pixbuf_scale_simple(
            src, THUMB_DECODE_W, THUMB_DECODE_H, GDK_INTERP_BILINEAR);
        g_object_unref(src);
        return scaled;
    }

    GdkPixbuf *sub = gdk_pixbuf_new_subpixbuf(src, (w - cw) / 2,
                                              (h - ch) / 2, cw, ch);
    GdkPixbuf *scaled = gdk_pixbuf_scale_simple(
        sub, THUMB_DECODE_W, THUMB_DECODE_H, GDK_INTERP_BILINEAR);
    g_object_unref(sub);
    g_object_unref(src);
    return scaled;
}

/* Older builds cached the 120x90 "maxres unavailable" placeholder under the
 * video id; such poisoned entries must be discarded so the real hqdefault can
 * be fetched. */
gboolean
ft_thumb_cache_entry_usable(const gchar *path)
{
    if (!path || !*path)
        return FALSE;

    gint width = 0, height = 0;
    if (!gdk_pixbuf_get_file_info(path, &width, &height))
        return FALSE;
    return width >= THUMB_MIN_SOURCE_W;
}

static GdkPixbuf *
thumb_decode_file(const gchar *path)
{
    if (!ft_thumb_cache_entry_usable(path)) {
        g_unlink(path);
        return NULL;
    }

    GError *error = NULL;
    GdkPixbuf *pixbuf = gdk_pixbuf_new_from_file_at_scale(
        path, THUMB_SOURCE_W, THUMB_SOURCE_H, TRUE, &error);
    if (!pixbuf) {
        g_clear_error(&error);
        g_unlink(path);
        return NULL;
    }
    return thumb_crop_16_9(pixbuf);
}

/* Decodes at source size so the placeholder check sees the real dimensions. */
static GdkPixbuf *
thumb_decode_bytes_raw(const guint8 *data, gsize len)
{
    GInputStream *stream =
        g_memory_input_stream_new_from_data(data, len, NULL);
    GError *error = NULL;
    GdkPixbuf *pixbuf = gdk_pixbuf_new_from_stream(stream, NULL, &error);
    g_clear_error(&error);
    g_object_unref(stream);
    return pixbuf;
}

static gboolean
thumb_job_cancelled(GCancellable *cancellable)
{
    if (cancellable && g_cancellable_is_cancelled(cancellable))
        return TRUE;
    return g_cancellable_is_cancelled(ft_api_shutdown_cancellable());
}

static int
thumb_curl_progress(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                    curl_off_t ultotal, curl_off_t ulnow)
{
    (void)dltotal; (void)dlnow; (void)ultotal; (void)ulnow;
    return thumb_job_cancelled(clientp) ? 1 : 0;
}

static void
thumb_job_worker(GTask *task, gpointer source, gpointer task_data,
                 GCancellable *cancellable)
{
    (void)source;
    ThumbFetch *fetch = task_data;
    ft_api_worker_begin();

    if (thumb_job_cancelled(cancellable))
        goto done;

    gchar *dir = g_path_get_dirname(fetch->cache_path);
    g_mkdir_with_parents(dir, 0700);
    g_free(dir);

    if (g_file_test(fetch->cache_path, G_FILE_TEST_EXISTS)) {
        if (thumb_job_cancelled(cancellable))
            goto done;
        fetch->pixbuf = thumb_decode_file(fetch->cache_path);
        if (fetch->pixbuf)
            goto done;
    }

    if (fetch->urls && fetch->urls[0]) {
        ft_api_ensure_curl_init();

        for (guint i = 0; fetch->urls[i] && !fetch->pixbuf; i++) {
            if (thumb_job_cancelled(cancellable))
                break;

            CURL *curl = curl_easy_init();
            if (!curl)
                continue;

            GByteArray *buf = g_byte_array_new();
            curl_easy_setopt(curl, CURLOPT_URL, fetch->urls[i]);
            curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 4000L);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 10000L);
            curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, thumb_write_cb);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, buf);
            curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
                             thumb_curl_progress);
            curl_easy_setopt(curl, CURLOPT_XFERINFODATA, cancellable);
            curl_easy_setopt(curl, CURLOPT_USERAGENT,
                             "Mozilla/5.0 (X11; Linux x86_64) OpenLecture/3.0");

            CURLcode rc = curl_easy_perform(curl);
            curl_easy_cleanup(curl);

            if (thumb_job_cancelled(cancellable)) {
                g_byte_array_unref(buf);
                break;
            }

            if (rc == CURLE_OK && buf->len > 0) {
                GdkPixbuf *raw = thumb_decode_bytes_raw(buf->data, buf->len);

                /* Never cache the grey 120x90 placeholder; doing so would
                 * prevent the hqdefault retry on later runs. */
                if (raw && gdk_pixbuf_get_width(raw) < THUMB_MIN_SOURCE_W)
                    g_clear_object(&raw);

                if (raw && !thumb_job_cancelled(cancellable)) {
                    fetch->pixbuf = thumb_crop_16_9(raw);
                    raw = NULL;
                    g_file_set_contents(fetch->cache_path,
                                        (const gchar *)buf->data,
                                        (gssize)buf->len, NULL);
                }
                g_clear_object(&raw);
            }
            g_byte_array_unref(buf);
        }
    }

done:
    g_task_return_boolean(task, fetch->pixbuf != NULL);
    ft_api_worker_end();
}

static void
thumb_fetch_done(GObject *source, GAsyncResult *res, gpointer user_data)
{
    (void)source;
    ThumbFetch *fetch = user_data;
    GError *error = NULL;

    g_task_propagate_boolean(G_TASK(res), &error);
    g_clear_error(&error);

    if (g_thumb_inflight &&
        g_hash_table_lookup(g_thumb_inflight, fetch->cache_path) == fetch)
        g_hash_table_remove(g_thumb_inflight, fetch->cache_path);

    gboolean shutting_down = ft_api_is_shutting_down();
    for (GList *l = fetch->waiters; l; l = l->next) {
        ThumbWaiter *waiter = l->data;
        if (!waiter->picture)
            continue;

        const gchar *pending = g_object_get_data(G_OBJECT(waiter->picture),
                                                 "ft-thumb-pending-path");
        if (g_strcmp0(pending, fetch->cache_path) == 0)
            g_object_set_data(G_OBJECT(waiter->picture),
                              "ft-thumb-pending-path", NULL);

        if (!shutting_down && fetch->pixbuf) {
            const gchar *current = g_object_get_data(G_OBJECT(waiter->picture),
                                                     "ft-thumb-token");
            if (g_strcmp0(current, waiter->token) == 0) {
                /* GdkPixbuf upload is deprecated in GTK 4.20, but there is no
                 * equivalent for already-decoded thumbnail pixels.  Keep the
                 * compatibility path (and stay warning-free on newer GTK). */
                G_GNUC_BEGIN_IGNORE_DEPRECATIONS
                GdkTexture *texture =
                    gdk_texture_new_for_pixbuf(fetch->pixbuf);
                G_GNUC_END_IGNORE_DEPRECATIONS
                GdkPaintable *scaled =
                    ft_thumb_fixed_paintable_new(GDK_PAINTABLE(texture));
                gtk_picture_set_paintable(GTK_PICTURE(waiter->picture), scaled);
                g_object_unref(scaled);
                g_object_unref(texture);
            }
        } else if (!shutting_down) {
            /* No image: clear the token/request key so a later set_video()
             * with the same id/URL can retry instead of being skipped as a
             * duplicate of a failed request. */
            const gchar *current = g_object_get_data(G_OBJECT(waiter->picture),
                                                     "ft-thumb-token");
            if (g_strcmp0(current, waiter->token) == 0) {
                g_object_set_data(G_OBJECT(waiter->picture),
                                  "ft-thumb-token", NULL);
                g_object_set_data(G_OBJECT(waiter->picture),
                                  "ft-thumb-request-key", NULL);
            }
        }
        g_clear_object(&waiter->picture);
        g_free(waiter->token);
        g_free(waiter);
    }
    g_list_free(fetch->waiters);

    g_clear_object(&fetch->pixbuf);
    g_clear_object(&fetch->cancellable);
    g_strfreev(fetch->urls);
    g_free(fetch->cache_path);
    g_free(fetch);
}

/* Remove a picture from any in-flight fetch.  Cancels the worker when no
 * other picture is waiting on the same image. */
static void
thumb_picture_detach(GtkWidget *picture)
{
    if (!g_thumb_inflight)
        return;
    const gchar *pending = g_object_get_data(G_OBJECT(picture),
                                             "ft-thumb-pending-path");
    if (!pending)
        return;
    gchar *path = g_strdup(pending);
    g_object_set_data(G_OBJECT(picture), "ft-thumb-pending-path", NULL);

    ThumbFetch *fetch = g_hash_table_lookup(g_thumb_inflight, path);
    if (fetch) {
        for (GList *l = fetch->waiters; l; ) {
            GList *next = l->next;
            ThumbWaiter *waiter = l->data;
            if (waiter->picture == picture) {
                fetch->waiters = g_list_delete_link(fetch->waiters, l);
                g_clear_object(&waiter->picture);
                g_free(waiter->token);
                g_free(waiter);
            }
            l = next;
        }
        if (!fetch->waiters) {
            g_cancellable_cancel(fetch->cancellable);
            g_hash_table_remove(g_thumb_inflight, path);
        }
    }
    g_free(path);
}

static void
thumb_picture_on_destroy(GtkWidget *picture, gpointer user_data)
{
    (void)user_data;
    thumb_picture_detach(picture);
}

gchar *
ft_thumb_best_url(const gchar *video_id, const gchar *url)
{
    gchar **urls = thumb_resolve_urls(video_id, url);
    gchar *best = urls && urls[0] ? g_strdup(urls[0]) : NULL;
    g_strfreev(urls);
    return best;
}

gboolean
ft_thumb_async_picture_has_request(GtkWidget *picture)
{
    if (!picture || !GTK_IS_PICTURE(picture))
        return FALSE;
    return g_object_get_data(G_OBJECT(picture), "ft-thumb-token") != NULL;
}

void
ft_thumb_async_load_picture(GtkWidget *picture, const gchar *video_id,
                            const gchar *url)
{
    if (!picture || !GTK_IS_PICTURE(picture))
        return;

    static guint request_counter = 0;

    gchar *request_key = g_strdup_printf("%s|%s",
                                         video_id ? video_id : "",
                                         url ? url : "");
    const gchar *prev_key = g_object_get_data(G_OBJECT(picture),
                                              "ft-thumb-request-key");
    if (g_strcmp0(prev_key, request_key) == 0 &&
        g_object_get_data(G_OBJECT(picture), "ft-thumb-token")) {
        g_free(request_key);
        return;
    }

    /* Cancel any fetch for a different image on this recycled card. */
    thumb_picture_detach(picture);

    if (!g_object_get_data(G_OBJECT(picture), "ft-thumb-destroy-hooked")) {
        g_signal_connect(picture, "destroy",
                         G_CALLBACK(thumb_picture_on_destroy), NULL);
        g_object_set_data(G_OBJECT(picture), "ft-thumb-destroy-hooked",
                          GINT_TO_POINTER(1));
    }

    ThumbWaiter *waiter = g_new0(ThumbWaiter, 1);
    waiter->picture = g_object_ref(picture);
    waiter->token = g_strdup_printf("%s#%u", video_id ? video_id : "",
                                    ++request_counter);

    /* Publish the token first so an in-flight request for the previous video
     * is discarded.  The placeholder keeps a recycled card from showing that
     * video and keeps the aspect-ratio measurement valid. */
    g_object_set_data_full(G_OBJECT(picture), "ft-thumb-token",
                           g_strdup(waiter->token), g_free);
    g_object_set_data_full(G_OBJECT(picture), "ft-thumb-request-key",
                           request_key, g_free);
    gtk_picture_set_paintable(GTK_PICTURE(picture), ft_thumb_placeholder());

    if (!g_thumb_inflight) {
        g_thumb_inflight = g_hash_table_new(g_str_hash, g_str_equal);
    }

    gchar **urls = thumb_resolve_urls(video_id, url);
    gchar *cache_path = thumb_cache_path(
        video_id, urls && urls[0] ? urls[0] : NULL);

    ThumbFetch *fetch = g_hash_table_lookup(g_thumb_inflight, cache_path);
    if (fetch) {
        fetch->waiters = g_list_append(fetch->waiters, waiter);
        g_object_set_data_full(G_OBJECT(picture), "ft-thumb-pending-path",
                               g_strdup(cache_path), g_free);
        g_strfreev(urls);
        g_free(cache_path);
        return;
    }

    fetch = g_new0(ThumbFetch, 1);
    fetch->cache_path = cache_path;
    fetch->urls = urls;
    fetch->cancellable = g_cancellable_new();
    fetch->waiters = g_list_append(NULL, waiter);
    g_hash_table_insert(g_thumb_inflight, g_strdup(cache_path), fetch);
    g_object_set_data_full(G_OBJECT(picture), "ft-thumb-pending-path",
                           g_strdup(cache_path), g_free);

    GTask *task = g_task_new(NULL, fetch->cancellable, thumb_fetch_done, fetch);
    g_task_set_task_data(task, fetch, NULL);   /* freed in thumb_fetch_done */
    g_task_run_in_thread(task, thumb_job_worker);
    g_object_unref(task);
}
