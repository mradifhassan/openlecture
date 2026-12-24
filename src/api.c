/*
 * Async HTTP via libcurl and JSON parsing via json-c.  Stream resolution tries
 * a direct InnerTube player request first, then yt-dlp, then public Invidious
 * instances; callbacks run on the main loop.
 */

#include <string.h>

#include <glib/gstdio.h>
#include <gio/gio.h>

#include "api.h"
#include "app.h"
#include "stream_formats.h"
#include "config.h"
#include "platform.h"
#include "storage.h"

static gchar *g_last_working_instance = NULL;
static GMutex g_instance_mutex;

/* Process-wide async lifetime state.  Workers register before a task is
 * queued and unregister after their result is posted, so shutdown can cancel
 * and drain every in-flight job before the UI and FtApp are freed. */
static GMutex g_lifecycle_mutex;
static GCond g_lifecycle_cond;
static gint g_active_workers = 0;
static gboolean g_shutting_down = FALSE;
static GCancellable *g_shutdown_cancellable = NULL;

void
ft_api_worker_begin(void)
{
    g_mutex_lock(&g_lifecycle_mutex);
    g_active_workers++;
    g_mutex_unlock(&g_lifecycle_mutex);
}

void
ft_api_worker_end(void)
{
    g_mutex_lock(&g_lifecycle_mutex);
    if (g_active_workers > 0)
        g_active_workers--;
    if (g_active_workers == 0)
        g_cond_broadcast(&g_lifecycle_cond);
    g_mutex_unlock(&g_lifecycle_mutex);
}

gboolean
ft_api_is_shutting_down(void)
{
    g_mutex_lock(&g_lifecycle_mutex);
    gboolean down = g_shutting_down;
    g_mutex_unlock(&g_lifecycle_mutex);
    return down;
}

GCancellable *
ft_api_shutdown_cancellable(void)
{
    g_mutex_lock(&g_lifecycle_mutex);
    if (!g_shutdown_cancellable)
        g_shutdown_cancellable = g_cancellable_new();
    GCancellable *cancellable = g_shutdown_cancellable;
    g_mutex_unlock(&g_lifecycle_mutex);
    return cancellable;
}

/* Returns an owned copy so another thread remembering a different instance
 * cannot free the string while the caller is building a URL. */
gchar *
ft_api_get_next_instance(void)
{
    g_mutex_lock(&g_instance_mutex);
    gchar *inst = g_strdup(g_last_working_instance
                               ? g_last_working_instance
                               : INVIDIOUS_INSTANCES[0]);
    g_mutex_unlock(&g_instance_mutex);
    return inst;
}

void
ft_api_remember_instance(const gchar *instance)
{
    g_return_if_fail(instance != NULL);
    g_mutex_lock(&g_instance_mutex);
    g_clear_pointer(&g_last_working_instance, g_free);
    g_last_working_instance = g_strdup(instance);
    g_mutex_unlock(&g_instance_mutex);
}

/* Main-thread idle dispatches are tracked so ft_api_shutdown() can remove and
 * run their cleanup paths instead of leaving callbacks pointing at freed app
 * state. */
typedef struct {
    guint source_id;
    void (*invoke)(gpointer);
    gpointer data;
} ApiPendingDispatch;

static GMutex g_dispatch_mutex;
static GList *g_pending_dispatches = NULL;

static gboolean
api_pending_trampoline(gpointer user_data)
{
    ApiPendingDispatch *pending = user_data;
    g_mutex_lock(&g_dispatch_mutex);
    g_pending_dispatches = g_list_remove(g_pending_dispatches, pending);
    g_mutex_unlock(&g_dispatch_mutex);
    pending->invoke(pending->data);
    g_free(pending);
    return G_SOURCE_REMOVE;
}

static void
api_post_to_main(void (*invoke)(gpointer), gpointer data)
{
    ApiPendingDispatch *pending = g_new0(ApiPendingDispatch, 1);
    pending->invoke = invoke;
    pending->data = data;
    pending->source_id = g_idle_add(api_pending_trampoline, pending);
    g_mutex_lock(&g_dispatch_mutex);
    g_pending_dispatches = g_list_prepend(g_pending_dispatches, pending);
    g_mutex_unlock(&g_dispatch_mutex);
}

static void
api_drain_dispatches(void)
{
    for (;;) {
        g_mutex_lock(&g_dispatch_mutex);
        GList *link = g_pending_dispatches;
        ApiPendingDispatch *pending = link ? link->data : NULL;
        if (link)
            g_pending_dispatches = g_list_delete_link(g_pending_dispatches,
                                                      link);
        g_mutex_unlock(&g_dispatch_mutex);
        if (!pending)
            break;
        if (pending->source_id > 0)
            g_source_remove(pending->source_id);
        pending->invoke(pending->data);
        g_free(pending);
    }
}

typedef struct {
    FtApiCallback cb;
    json_object *result;
    gchar *error;
    gpointer user_data;
} ApiCallbackData;

static void
api_callback_data_invoke(gpointer user_data)
{
    ApiCallbackData *cd = user_data;
    if (ft_api_is_shutting_down()) {
        if (cd->result) {
            json_object_put(cd->result);
            cd->result = NULL;
        }
        if (!cd->error)
            cd->error = g_strdup("cancelled");
    }
    if (cd->cb)
        cd->cb(cd->result, cd->error, cd->user_data);
    if (cd->result)
        json_object_put(cd->result);
    g_clear_pointer(&cd->error, g_free);
    g_free(cd);
}

/* Post a resolver result to the main thread through the tracked dispatch
 * queue.  Takes ownership of result and error. */
static void
api_post_result(FtApiCallback cb, json_object *result, gchar *error,
                gpointer user_data)
{
    ApiCallbackData *cd = g_new0(ApiCallbackData, 1);
    cd->cb = cb;
    cd->result = result;
    cd->error = error;
    cd->user_data = user_data;
    api_post_to_main(api_callback_data_invoke, cd);
}

static size_t
curl_write_cb(char *ptr, size_t size, size_t nmemb, gpointer user_data)
{
    GByteArray *ba = user_data;
    size_t total = size * nmemb;
    g_byte_array_append(ba, (const guint8 *)ptr, total);
    return total;
}

typedef struct FtApiRequest {
    gchar *url;
    FtApiCallback callback;
    gpointer user_data;
    GCancellable *cancellable;
    json_object *result;
    gchar *error_message;
} FtApiRequest;

static gboolean
ft_api_request_cancelled(const FtApiRequest *req)
{
    if (req->cancellable && g_cancellable_is_cancelled(req->cancellable))
        return TRUE;
    return g_cancellable_is_cancelled(ft_api_shutdown_cancellable());
}

static int
ft_api_curl_progress(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                     curl_off_t ultotal, curl_off_t ulnow)
{
    (void)dltotal; (void)dlnow; (void)ultotal; (void)ulnow;
    FtApiRequest *req = clientp;
    return req && ft_api_request_cancelled(req) ? 1 : 0;
}

static void
ft_api_request_free(FtApiRequest *req)
{
    if (!req) return;
    g_clear_pointer(&req->url, g_free);
    g_clear_pointer(&req->error_message, g_free);
    if (req->result) json_object_put(req->result);
    if (req->cancellable) g_object_unref(req->cancellable);
    g_free(req);
}

static void
ft_api_worker(GTask *task, gpointer source_object, gpointer task_data,
              GCancellable *cancellable)
{
    (void)task; (void)source_object; (void)cancellable;
    FtApiRequest *req = task_data;

    CURL *curl = curl_easy_init();
    if (!curl) {
        req->error_message = g_strdup("failed to init curl");
        goto done;
    }

    GByteArray *ba = g_byte_array_new();

    curl_easy_setopt(curl, CURLOPT_URL, req->url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, ba);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, API_FETCH_TIMEOUT_MS);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, API_CONNECT_TIMEOUT_MS);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "OpenLecture/3.0");
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, ft_api_curl_progress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, req);

    if (ft_api_request_cancelled(req)) {
        req->error_message = g_strdup("cancelled");
        goto cleanup;
    }

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        if (ft_api_request_cancelled(req) ||
            res == CURLE_ABORTED_BY_CALLBACK)
            req->error_message = g_strdup("cancelled");
        else
            req->error_message = g_strdup_printf("curl error: %s",
                                                 curl_easy_strerror(res));
        goto cleanup;
    }

    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    if (http_code < 200 || http_code >= 300) {
        req->error_message = g_strdup_printf("HTTP %ld", http_code);
        goto cleanup;
    }

    gsize len = ba->len;
    gchar *json_text = g_malloc(len + 1);
    memcpy(json_text, ba->data, len);
    json_text[len] = '\0';

    json_tokener *tok = json_tokener_new();
    req->result = json_tokener_parse_ex(tok, json_text, len);
    json_tokener_free(tok);
    g_free(json_text);

    if (!req->result) {
        req->error_message = g_strdup("failed to parse JSON");
    }

cleanup:
    curl_easy_cleanup(curl);
    g_byte_array_free(ba, TRUE);

done:
    /* Marshal to the main thread.  req is freed by the GTask after this
     * returns, so its fields are transferred, never shared. */
    api_post_result(req->callback, req->result, req->error_message,
                    req->user_data);
    req->result = NULL;
    req->error_message = NULL;
    ft_api_worker_end();
}

static gsize g_curl_once = 0;

void
ft_api_ensure_curl_init(void)
{
    if (g_once_init_enter(&g_curl_once)) {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        g_once_init_leave(&g_curl_once, 1);
    }
}

void
ft_api_get_json(const gchar *url, FtApiCallback callback, gpointer user_data,
                GCancellable *cancellable)
{
    g_return_if_fail(url != NULL && callback != NULL);
    if (ft_api_is_shutting_down()) {
        callback(NULL, "cancelled", user_data);
        return;
    }
    ft_api_ensure_curl_init();

    FtApiRequest *req = g_new0(FtApiRequest, 1);
    req->url = g_strdup(url);
    req->callback = callback;
    req->user_data = user_data;
    req->cancellable = cancellable ? g_object_ref(cancellable) : NULL;

    ft_api_worker_begin();
    GTask *task = g_task_new(NULL, NULL, NULL, NULL);
    g_task_set_task_data(task, req, (GDestroyNotify)ft_api_request_free);
    g_task_run_in_thread(task, ft_api_worker);
    g_object_unref(task);
}

typedef struct {
    gchar *path;
    gchar **instances;      /* owned instance URLs in preference order */
    guint count;
    guint next_index;
    FtApiCallback callback;
    gpointer user_data;
    GCancellable *cancellable;   /* borrowed via ref; caller cancellation */
    GCancellable *current_canc;  /* owned ref for the in-flight attempt */
    gchar *last_error;
    gboolean done;
} FtRaceContext;

static void
ft_race_context_free(FtRaceContext *rc)
{
    if (!rc) return;
    g_free(rc->path);
    if (rc->instances) {
        for (guint i = 0; i < rc->count; i++)
            g_free(rc->instances[i]);
        g_free(rc->instances);
    }
    g_free(rc->last_error);
    if (rc->cancellable) g_object_unref(rc->cancellable);
    if (rc->current_canc) g_object_unref(rc->current_canc);
    g_free(rc);
}

static gboolean
race_is_cancelled(const FtRaceContext *rc)
{
    if (ft_api_is_shutting_down())
        return TRUE;
    return rc->cancellable && g_cancellable_is_cancelled(rc->cancellable);
}

static void
race_fail(FtRaceContext *rc, const gchar *forced_error)
{
    FtApiCallback cb = rc->callback;
    gpointer ud = rc->user_data;
    gchar *message;
    if (forced_error) {
        message = g_strdup(forced_error);
    } else if (rc->last_error) {
        message = g_strdup_printf("all Invidious instances failed (%s)",
                                  rc->last_error);
    } else {
        message = g_strdup("all Invidious instances failed");
    }
    rc->done = TRUE;
    ft_race_context_free(rc);
    if (cb)
        cb(NULL, message, ud);
    g_free(message);
}

static void race_start_next(FtRaceContext *rc);

static void
ft_race_instance_cb(json_object *result, const gchar *error, gpointer user_data)
{
    FtRaceContext *rc = user_data;
    if (rc->done)
        return;

    const gchar *tried = rc->next_index > 0
        ? rc->instances[rc->next_index - 1] : NULL;
    g_clear_object(&rc->current_canc);

    if (result && !error) {
        if (tried)
            ft_api_remember_instance(tried);
        rc->done = TRUE;
        FtApiCallback cb = rc->callback;
        gpointer ud = rc->user_data;
        ft_race_context_free(rc);
        if (cb)
            cb(result, NULL, ud);
        return;
    }

    if (error && *error) {
        g_free(rc->last_error);
        rc->last_error = g_strdup(error);
    }

    if (race_is_cancelled(rc)) {
        race_fail(rc, "cancelled");
        return;
    }

    if (rc->next_index >= rc->count) {
        race_fail(rc, NULL);
        return;
    }

    race_start_next(rc);
}

static void
race_start_next(FtRaceContext *rc)
{
    if (rc->done)
        return;

    if (race_is_cancelled(rc)) {
        race_fail(rc, "cancelled");
        return;
    }
    if (rc->next_index >= rc->count) {
        race_fail(rc, NULL);
        return;
    }

    const gchar *instance = rc->instances[rc->next_index++];
    gchar *url = g_strdup_printf("%s%s", instance, rc->path);
    GCancellable *child = rc->cancellable
        ? g_object_ref(rc->cancellable)
        : g_cancellable_new();
    rc->current_canc = child;

    /* ft_api_get_json() may invoke the callback synchronously during
     * shutdown; it then owns/frees rc, so do not touch rc afterwards. */
    ft_api_get_json(url, ft_race_instance_cb, rc, child);
    g_free(url);
}

void
ft_api_race_instances(const gchar *path, FtApiCallback callback,
                      gpointer user_data, GCancellable *cancellable)
{
    g_return_if_fail(path != NULL && callback != NULL);

    if (ft_api_is_shutting_down()) {
        callback(NULL, "cancelled", user_data);
        return;
    }

    gchar *first = ft_api_get_next_instance();
    FtRaceContext *rc = g_new0(FtRaceContext, 1);
    rc->path = g_strdup(path);
    rc->callback = callback;
    rc->user_data = user_data;
    rc->cancellable = cancellable ? g_object_ref(cancellable) : NULL;
    rc->count = INVIDIOUS_INSTANCE_COUNT + 1;
    rc->instances = g_new0(gchar *, rc->count);
    rc->instances[0] = first;
    guint n = 1;
    for (guint i = 0; i < INVIDIOUS_INSTANCE_COUNT; i++) {
        if (g_strcmp0(INVIDIOUS_INSTANCES[i], first) != 0)
            rc->instances[n++] = g_strdup(INVIDIOUS_INSTANCES[i]);
    }
    rc->count = n;

    race_start_next(rc);
}

/* The response is stored under the channel that was requested, not whatever
 * channel happens to be selected when it arrives. */
typedef struct {
    FtApp *app;
    gchar *channel_id;
    FtChannelFetchCallback callback;
    gpointer user_data;
} ChannelFetchCtx;

static gchar *
json_dup_string_field(json_object *obj, const gchar *key)
{
    json_object *val = NULL;
    if (!obj || !json_object_is_type(obj, json_type_object))
        return NULL;
    if (!json_object_object_get_ex(obj, key, &val) || !val)
        return NULL;
    if (!json_object_is_type(val, json_type_string))
        return NULL;
    const gchar *s = json_object_get_string(val);
    return s ? g_strdup(s) : NULL;
}

static gboolean
json_int64_field(json_object *obj, const gchar *key, gint64 *out)
{
    json_object *val = NULL;
    if (!obj || !json_object_is_type(obj, json_type_object))
        return FALSE;
    if (!json_object_object_get_ex(obj, key, &val) || !val)
        return FALSE;
    if (json_object_is_type(val, json_type_int)) {
        *out = json_object_get_int64(val);
        return TRUE;
    }
    if (json_object_is_type(val, json_type_double)) {
        *out = (gint64)json_object_get_double(val);
        return TRUE;
    }
    if (json_object_is_type(val, json_type_string)) {
        const gchar *s = json_object_get_string(val);
        if (!s || !*s)
            return FALSE;
        gchar *end = NULL;
        gint64 v = g_ascii_strtoll(s, &end, 10);
        if (end && *end == '\0') {
            *out = v;
            return TRUE;
        }
    }
    return FALSE;
}

static void
on_channel_videos(json_object *result, const gchar *error, gpointer user_data)
{
    ChannelFetchCtx *ctx = user_data;
    FtApp *app = ctx->app;
    const gchar *channel_id = ctx->channel_id;
    gboolean ok = FALSE;
    const gchar *fail_message = error ? error : "unknown";

    if (error || !result || ft_api_is_shutting_down()) {
        g_warning("fetch channel videos failed: %s", fail_message);
        goto out;
    }

    if (!json_object_is_type(result, json_type_array)) {
        fail_message = "invalid channel response";
        goto out;
    }

    FtCatalog *cat = ft_catalog_new(channel_id);

    size_t n = json_object_array_length(result);
    for (size_t i = 0; i < n && i < 20; i++) {
        json_object *item = json_object_array_get_idx(result, i);
        if (!json_object_is_type(item, json_type_object)) continue;

        gchar *vid_str = json_dup_string_field(item, "videoId");
        if (!vid_str || !*vid_str) {
            g_free(vid_str);
            continue;
        }

        FtVideo *v = ft_video_new();
        v->id = vid_str;
        v->title = json_dup_string_field(item, "title");
        if (!v->title || !*v->title) {
            g_free(v->title);
            v->title = g_strdup("Untitled Video");
        }
        gint64 length = 0;
        if (json_int64_field(item, "lengthSeconds", &length) && length > 0)
            v->duration = ft_format_duration(length);
        else
            v->duration = g_strdup("--:--");
        v->channel_name = json_dup_string_field(item, "author");
        if (!v->channel_name || !*v->channel_name) {
            g_free(v->channel_name);
            v->channel_name = g_strdup("YouTube Channel");
        }
        v->channel_id = g_strdup(channel_id);
        v->thumbnail = g_strdup_printf("%s%s%s", YT_THUMBNAIL_BASE,
                                       v->id, YT_THUMBNAIL_SUFFIX);

        cat->videos = g_list_append(cat->videos, v);
    }

    /* Merge into the cache rather than replacing the existing entry. */
    FtCatalog *existing = g_hash_table_lookup(app->data_cache, channel_id);
    if (!existing) {
        g_hash_table_insert(app->data_cache, g_strdup(channel_id), cat);
    } else {
        GList *fresh = NULL;
        for (GList *l = cat->videos; l; l = l->next) {
            FtVideo *v = l->data;
            gboolean found = FALSE;
            for (GList *e = existing->videos; e; e = e->next) {
                FtVideo *ev = e->data;
                if (g_strcmp0(ev->id, v->id) == 0) { found = TRUE; break; }
            }
            if (!found) fresh = g_list_prepend(fresh, v);
        }
        /* Transfer the fresh videos, then detach them from cat so
         * ft_catalog_free() cannot free them a second time. */
        for (GList *l = fresh; l; l = l->next)
            existing->videos = g_list_prepend(existing->videos, l->data);
        g_list_free(fresh);
        g_list_free(cat->videos);
        cat->videos = NULL;
        ft_catalog_free(cat);
    }

    ok = TRUE;
    if (ctx->callback)
        ctx->callback(TRUE, NULL, ctx->user_data);

    ft_app_bump_revision(app);

    if (app->active_view == FT_VIEW_CHANNEL &&
        g_strcmp0(app->selected_channel_id, channel_id) == 0)
        ft_app_refresh(app);

out:
    if (!ok && ctx->callback)
        ctx->callback(FALSE, fail_message, ctx->user_data);
    g_free(ctx->channel_id);
    g_free(ctx);
}

void
ft_api_fetch_channel_videos_cb(FtApp *app, const gchar *channel_id,
                               FtChannelFetchCallback callback,
                               gpointer user_data)
{
    g_return_if_fail(app && channel_id);
    gchar *path = g_strdup_printf("/api/v1/channels/%s/videos", channel_id);

    ChannelFetchCtx *ctx = g_new0(ChannelFetchCtx, 1);
    ctx->app = app;
    ctx->channel_id = g_strdup(channel_id);
    ctx->callback = callback;
    ctx->user_data = user_data;
    ft_api_race_instances(path, on_channel_videos, ctx, NULL);

    g_free(path);
}

void
ft_api_fetch_channel_videos(FtApp *app, const gchar *channel_id)
{
    ft_api_fetch_channel_videos_cb(app, channel_id, NULL, NULL);
}

/* Keyed by video id so a late response cannot be applied to another video. */
typedef struct {
    FtApp *app;
    gchar *video_id;
} VideoMetaCtx;

static void
on_video_meta(json_object *result, const gchar *error, gpointer user_data)
{
    VideoMetaCtx *ctx = user_data;
    FtApp *app = ctx->app;
    const gchar *video_id = ctx->video_id;

    if (error || !result || ft_api_is_shutting_down()) {
        g_warning("fetch video meta failed: %s", error ? error : "unknown");
        goto out;
    }

    if (g_strcmp0(app->isolated_video_id, video_id) != 0)
        goto out;

    if (app->isolated_video_data) {
        ft_video_free(app->isolated_video_data);
        app->isolated_video_data = NULL;
    }

    FtVideo *v = ft_video_new();
    v->id = g_strdup(video_id);

    gchar *title = json_dup_string_field(result, "title");
    v->title = (title && *title) ? title : g_strdup("Untitled Video");
    if (v->title != title)
        g_free(title);
    gint64 length = 0;
    if (json_int64_field(result, "lengthSeconds", &length) && length > 0)
        v->duration = ft_format_duration(length);
    else
        v->duration = g_strdup("--:--");
    gchar *desc = json_dup_string_field(result, "description");
    v->description = (desc && *desc) ? desc : g_strdup("No description available.");
    if (v->description != desc)
        g_free(desc);

    app->isolated_video_data = v;

    app->watch_rev++;
    if (app->active_view == FT_VIEW_ISOLATED)
        ft_app_refresh(app);

out:
    g_free(ctx->video_id);
    g_free(ctx);
}

void
ft_api_fetch_video_meta(FtApp *app, const gchar *video_id)
{
    g_return_if_fail(app && video_id);
    gchar *path = g_strdup_printf("/api/v1/videos/%s?fields=title,lengthSeconds,description", video_id);

    VideoMetaCtx *ctx = g_new0(VideoMetaCtx, 1);
    ctx->app = app;
    ctx->video_id = g_strdup(video_id);
    ft_api_race_instances(path, on_video_meta, ctx, NULL);

    g_free(path);
}

static void
on_embeddable(json_object *result, const gchar *error, gpointer user_data)
{
    (void)result; (void)error; (void)user_data;
    if (error) g_warning("oEmbed check failed: %s", error);
}

void
ft_api_check_embeddable(FtApp *app, const gchar *video_id)
{
    g_return_if_fail(app && video_id);
    gchar *url = g_strdup_printf("https://www.youtube.com/oembed?url=https://www.youtube.com/watch?v=%s&format=json", video_id);
    ft_api_get_json(url, on_embeddable, app, NULL);
    g_free(url);
}

/* ---- Fast direct InnerTube player resolution -------------------------
 * yt-dlp is robust but takes 6-12 seconds per video because it boots Python
 * and often runs a JS challenge solver.  A single InnerTube player request is
 * enough for normal YouTube videos and completes in well under a second once
 * a visitor id is known.  yt-dlp remains the fallback whenever this direct
 * path is missing fields or YouTube rejects the request. */

#define INNERTUBE_TIMEOUT_MS 5000
#define INNERTUBE_CLIENT_NAME "101"
#define INNERTUBE_CLIENT_VERSION "1.02"
#define INNERTUBE_USER_AGENT \
    "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) " \
    "AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15"
#define INNERTUBE_HTML_USER_AGENT \
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) " \
    "AppleWebKit/537.36 (KHTML, like Gecko) Chrome/159.0.0.0 Safari/537.36"

static GMutex g_visitor_data_mutex;
static gchar *g_visitor_data = NULL;

static gchar *
inner_tube_visitor_data_dup(void)
{
    g_mutex_lock(&g_visitor_data_mutex);
    gchar *copy = g_strdup(g_visitor_data);
    g_mutex_unlock(&g_visitor_data_mutex);
    return copy;
}

static void
inner_tube_visitor_data_remember(const gchar *visitor_data)
{
    g_mutex_lock(&g_visitor_data_mutex);
    g_free(g_visitor_data);
    g_visitor_data = g_strdup(visitor_data);
    g_mutex_unlock(&g_visitor_data_mutex);
}

static void
inner_tube_visitor_data_forget(void)
{
    g_mutex_lock(&g_visitor_data_mutex);
    g_clear_pointer(&g_visitor_data, g_free);
    g_mutex_unlock(&g_visitor_data_mutex);
}

static int
inner_tube_curl_progress(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                         curl_off_t ultotal, curl_off_t ulnow)
{
    (void)dltotal; (void)dlnow; (void)ultotal; (void)ulnow;
    GCancellable *cancellable = clientp;
    if (ft_api_is_shutting_down())
        return 1;
    return cancellable && g_cancellable_is_cancelled(cancellable) ? 1 : 0;
}

/* Runs one GET/POST and returns the raw body.  The caller owns the array. */
static GByteArray *
inner_tube_perform(CURL *curl, const gchar *url, const gchar *user_agent,
                   const gchar *post_body, struct curl_slist *headers,
                   GCancellable *cancellable, gchar **error_out)
{
    if (ft_api_is_shutting_down() ||
        (cancellable && g_cancellable_is_cancelled(cancellable))) {
        *error_out = g_strdup("cancelled");
        return NULL;
    }

    GByteArray *ba = g_byte_array_new();
    curl_easy_reset(curl);
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, ba);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, INNERTUBE_TIMEOUT_MS);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, API_CONNECT_TIMEOUT_MS);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
                     inner_tube_curl_progress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, cancellable);
    if (headers)
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    if (post_body) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_body);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE,
                         (long)strlen(post_body));
    }

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        if (ft_api_is_shutting_down() ||
            (cancellable && g_cancellable_is_cancelled(cancellable)) ||
            res == CURLE_ABORTED_BY_CALLBACK)
            *error_out = g_strdup("cancelled");
        else
            *error_out = g_strdup_printf("curl error: %s",
                                         curl_easy_strerror(res));
        g_byte_array_free(ba, TRUE);
        return NULL;
    }

    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    if (http_code < 200 || http_code >= 300) {
        *error_out = g_strdup_printf("HTTP %ld", http_code);
        g_byte_array_free(ba, TRUE);
        return NULL;
    }
    return ba;
}

static gchar *
inner_tube_parse_visitor_data(const guint8 *data, gsize len)
{
    const gchar *marker = "\"visitorData\":\"";
    const gchar *p = g_strstr_len((const gchar *)data, (gssize)len, marker);
    if (!p) {
        marker = "\"VISITOR_DATA\":\"";
        p = g_strstr_len((const gchar *)data, (gssize)len, marker);
    }
    if (!p)
        return NULL;

    p += strlen(marker);
    const guint8 *end = memchr(p, '"', (const guint8 *)data + len -
                                      (const guint8 *)p);
    if (!end || end == (const guint8 *)p)
        return NULL;
    gsize vlen = (gsize)(end - (const guint8 *)p);
    if (vlen > 2048)
        return NULL;
    for (gsize i = 0; i < vlen; i++) {
        guint8 c = p[i];
        if (c < 0x21 || c >= 0x7f || c == '\\')
            return NULL;
    }
    return g_strndup(p, vlen);
}

static gchar *
inner_tube_fetch_visitor_data(CURL *curl, const gchar *video_id,
                              GCancellable *cancellable, gchar **error_out)
{
    gchar *url = g_strdup_printf(
        "https://www.youtube.com/watch?v=%s&bpctr=9999999999&has_verified=1",
        video_id);
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(
        headers,
        "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8");
    headers = curl_slist_append(headers, "Accept-Language: en-us,en;q=0.5");

    GByteArray *body = inner_tube_perform(
        curl, url, INNERTUBE_HTML_USER_AGENT, NULL, headers, cancellable,
        error_out);
    curl_slist_free_all(headers);
    g_free(url);
    if (!body)
        return NULL;

    gchar *visitor = inner_tube_parse_visitor_data(body->data, body->len);
    g_byte_array_free(body, TRUE);
    if (!visitor)
        *error_out = g_strdup("watch page had no visitor data");
    return visitor;
}

static gchar *
inner_tube_player_body(const gchar *video_id)
{
    json_object *root = json_object_new_object();
    json_object *context = json_object_new_object();
    json_object *client = json_object_new_object();
    json_object_object_add(client, "clientName",
                           json_object_new_string("VISIONOS"));
    json_object_object_add(client, "clientVersion",
                           json_object_new_string("1.02"));
    json_object_object_add(client, "deviceMake",
                           json_object_new_string("Apple"));
    json_object_object_add(client, "deviceModel",
                           json_object_new_string("RealityDevice17,1"));
    json_object_object_add(client, "userAgent",
                           json_object_new_string(INNERTUBE_USER_AGENT));
    json_object_object_add(client, "osName",
                           json_object_new_string("visionOS"));
    json_object_object_add(client, "osVersion",
                           json_object_new_string("26.5.23O471"));
    json_object_object_add(client, "hl", json_object_new_string("en"));
    json_object_object_add(client, "timeZone",
                           json_object_new_string("UTC"));
    json_object_object_add(client, "utcOffsetMinutes",
                           json_object_new_int(0));
    json_object_object_add(context, "client", client);
    json_object_object_add(root, "context", context);

    json_object_object_add(root, "videoId", json_object_new_string(video_id));
    json_object *playback = json_object_new_object();
    json_object *content = json_object_new_object();
    json_object_object_add(content, "html5Preference",
                           json_object_new_string("HTML5_PREF_WANTS"));
    json_object_object_add(playback, "contentPlaybackContext", content);
    json_object_object_add(root, "playbackContext", playback);
    json_object_object_add(root, "contentCheckOk", json_object_new_boolean(1));
    json_object_object_add(root, "racyCheckOk", json_object_new_boolean(1));

    gchar *copy = g_strdup(json_object_to_json_string_ext(
        root, JSON_C_TO_STRING_PLAIN));
    json_object_put(root);
    return copy;
}

static json_object *
inner_tube_request_player(CURL *curl, const gchar *video_id,
                          const gchar *visitor_data,
                          GCancellable *cancellable, gchar **error_out)
{
    gchar *body = inner_tube_player_body(video_id);
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "Accept: */*");
    headers = curl_slist_append(headers, "Accept-Language: en-us,en;q=0.5");
    headers = curl_slist_append(headers, "Origin: https://www.youtube.com");
    headers = curl_slist_append(headers, "X-Youtube-Client-Name: " INNERTUBE_CLIENT_NAME);
    headers = curl_slist_append(headers, "X-Youtube-Client-Version: " INNERTUBE_CLIENT_VERSION);
    gchar *visitor_header = g_strdup_printf("X-Goog-Visitor-Id: %s",
                                            visitor_data);
    headers = curl_slist_append(headers, visitor_header);

    GByteArray *raw = inner_tube_perform(
        curl, "https://www.youtube.com/youtubei/v1/player?prettyPrint=false",
        INNERTUBE_USER_AGENT, body, headers, cancellable, error_out);
    curl_slist_free_all(headers);
    g_free(visitor_header);
    g_free(body);
    if (!raw)
        return NULL;

    json_tokener *tok = json_tokener_new();
    json_object *result = json_tokener_parse_ex(tok, (const gchar *)raw->data,
                                                (int)raw->len);
    json_tokener_free(tok);
    g_byte_array_free(raw, TRUE);

    if (!result || !json_object_is_type(result, json_type_object)) {
        if (result)
            json_object_put(result);
        *error_out = g_strdup("player response was not valid JSON");
        return NULL;
    }

    json_object *status_obj = NULL;
    const gchar *status = NULL;
    const gchar *reason = NULL;
    if (json_object_object_get_ex(result, "playabilityStatus", &status_obj) &&
        json_object_is_type(status_obj, json_type_object)) {
        json_object *v = NULL;
        if (json_object_object_get_ex(status_obj, "status", &v))
            status = json_object_get_string(v);
        if (json_object_object_get_ex(status_obj, "reason", &v))
            reason = json_object_get_string(v);
    }
    if (status && g_strcmp0(status, "OK") != 0) {
        *error_out = g_strdup_printf("player status %s%s%s", status,
                                     reason ? ": " : "",
                                     reason ? reason : "");
        json_object_put(result);
        return NULL;
    }

    FtStreamQualitySet *set = ft_api_parse_stream_qualities(result);
    if (!set) {
        *error_out = g_strdup("player response had no usable formats");
        json_object_put(result);
        return NULL;
    }
    ft_stream_quality_set_free(set);
    return result;
}

typedef struct {
    gchar *video_id;
    FtApiCallback callback;
    gpointer user_data;
} FtInnerTubeRequest;

static void
ft_inner_tube_request_free(FtInnerTubeRequest *req)
{
    if (!req)
        return;
    g_clear_pointer(&req->video_id, g_free);
    g_free(req);
}

static gboolean
inner_tube_error_is_retryable(const gchar *error)
{
    if (!error)
        return TRUE;
    if (strstr(error, "cancelled"))
        return FALSE;
    /* A definitive rejection of the video itself will not change on retry. */
    if (strstr(error, "player status ERROR"))
        return FALSE;
    return TRUE;
}

static void
ft_inner_tube_worker(GTask *task, gpointer source_object, gpointer task_data,
                     GCancellable *cancellable)
{
    (void)task; (void)source_object;
    FtInnerTubeRequest *req = task_data;
    ft_api_ensure_curl_init();

    json_object *result = NULL;
    gchar *error = NULL;
    CURL *curl = curl_easy_init();
    if (!curl) {
        error = g_strdup("failed to init curl");
        goto done;
    }

    gchar *visitor = inner_tube_visitor_data_dup();
    if (!visitor) {
        visitor = inner_tube_fetch_visitor_data(curl, req->video_id,
                                                cancellable, &error);
        if (!visitor)
            goto done;
        inner_tube_visitor_data_remember(visitor);
    }

    /* YouTube intermittently answers the player request with LOGIN_REQUIRED
     * "confirm you're not a bot" for one request even when the visitor is
     * valid; an immediate retry usually succeeds.  Try twice with the current
     * visitor, then once more with a fresh visitor before falling back to the
     * slow yt-dlp path. */
    gboolean refreshed_visitor = FALSE;
    guint same_visitor_failures = 0;
    for (;;) {
        if (ft_api_is_shutting_down() ||
            (cancellable && g_cancellable_is_cancelled(cancellable))) {
            g_clear_pointer(&error, g_free);
            error = g_strdup("cancelled");
            break;
        }

        g_clear_pointer(&error, g_free);
        result = inner_tube_request_player(curl, req->video_id, visitor,
                                           cancellable, &error);
        if (result)
            break;

        if (ft_api_is_shutting_down() ||
            (cancellable && g_cancellable_is_cancelled(cancellable))) {
            g_clear_pointer(&error, g_free);
            error = g_strdup("cancelled");
            break;
        }
        if (!inner_tube_error_is_retryable(error))
            break;

        same_visitor_failures++;
        if (same_visitor_failures < 2)
            continue;
        if (refreshed_visitor)
            break;

        /* The cached visitor may have gone stale; retry with a new one. */
        refreshed_visitor = TRUE;
        same_visitor_failures = 0;
        inner_tube_visitor_data_forget();
        g_clear_pointer(&visitor, g_free);
        g_clear_pointer(&error, g_free);
        visitor = inner_tube_fetch_visitor_data(curl, req->video_id,
                                                cancellable, &error);
        if (!visitor)
            break;
        inner_tube_visitor_data_remember(visitor);
    }
    g_free(visitor);
    curl_easy_cleanup(curl);

done:
    api_post_result(req->callback, result, error, req->user_data);
    ft_api_worker_end();
}

static void
ft_api_extract_stream_url_innertube_only(FtApp *app, const gchar *video_id,
                                         FtApiCallback callback,
                                         gpointer user_data)
{
    g_return_if_fail(app && video_id && callback);
    if (ft_api_is_shutting_down()) {
        callback(NULL, "cancelled", user_data);
        return;
    }

    FtInnerTubeRequest *req = g_new0(FtInnerTubeRequest, 1);
    req->video_id = g_strdup(video_id);
    req->callback = callback;
    req->user_data = user_data;

    ft_api_worker_begin();
    GTask *task = g_task_new(NULL, ft_api_shutdown_cancellable(), NULL, NULL);
    g_task_set_task_data(task, req, (GDestroyNotify)ft_inner_tube_request_free);
    g_task_run_in_thread(task, ft_inner_tube_worker);
    g_object_unref(task);
}

typedef struct {
    gchar *video_id;
    FtApiCallback callback;
    gpointer user_data;
} FtYtDlpRequest;

static void
ft_ytdlp_request_free(FtYtDlpRequest *req)
{
    if (!req) return;
    g_clear_pointer(&req->video_id, g_free);
    g_free(req);
}

static gboolean
is_program_file(const gchar *path)
{
#ifdef G_OS_WIN32
    return g_file_test(path, G_FILE_TEST_IS_REGULAR);
#else
    return g_file_test(path, G_FILE_TEST_IS_EXECUTABLE);
#endif
}

/* Honours $OPENLECTURE_YTDLP, then a copy bundled next to the program, then
 * ~/.local/bin (where users run yt-dlp -U), then PATH.  Distro packages are
 * often too old to resolve YouTube formats, so the user-local copy must win
 * over /usr/bin/yt-dlp. */
static gchar *
resolve_ytdlp_program(void)
{
    const gchar *env = g_getenv("OPENLECTURE_YTDLP");
    if (env && *env)
        return g_strdup(env);

    /* Portable Windows/macOS bundles ship yt-dlp beside the executable (or in
     * Contents/Resources/bin on macOS). */
    gchar *bindir = ft_executable_dir();
    if (bindir) {
        const gchar *names[] = {
            "yt-dlp", "yt-dlp.exe", "yt-dlp_macos", "youtube-dl",
        };
        for (guint i = 0; i < G_N_ELEMENTS(names); i++) {
            gchar *path = g_build_filename(bindir, names[i], NULL);
            if (is_program_file(path)) {
                g_free(bindir);
                return path;
            }
            g_free(path);
        }
#ifdef __APPLE__
        gchar *resources = g_build_filename(bindir, "..", "Resources", "bin",
                                            NULL);
        gchar *candidate = g_build_filename(resources, "yt-dlp", NULL);
        if (is_program_file(candidate)) {
            g_free(resources);
            g_free(bindir);
            return candidate;
        }
        g_free(candidate);
        g_free(resources);
#endif
        g_free(bindir);
    }

    gchar *local = g_build_filename(g_get_home_dir(), ".local", "bin", "yt-dlp", NULL);
    if (is_program_file(local))
        return local;
    g_free(local);

    const gchar *names[] = { "yt-dlp", "yt-dlp_linux", "youtube-dl" };
    for (guint i = 0; i < G_N_ELEMENTS(names); i++) {
        gchar *path = g_find_program_in_path(names[i]);
        if (path)
            return path;
    }
    return NULL;
}

/* Runs yt-dlp once through GSubprocess so shutdown can cancel it and force
 * the child to exit instead of blocking for the full retry timeout. */
static gboolean
ytdlp_run(const gchar *program, const gchar *url,
          const gchar *extractor_args, GCancellable *cancellable,
          gchar **stdout_str, gchar **stderr_str, gboolean *exit_ok,
          GError **spawn_err)
{
    /* Prefer hardware-decodable H.264, then VP9, and never let yt-dlp fall
     * back to AV1 (1080p60 AV1 cannot be software-decoded smoothly here).
     * Audio still prefers the creator's original track over auto-dubs. */
    const gchar *fmt =
        "bv*[vcodec^=avc1]+ba[format_note*=original]/"
        "bv*[vcodec^=avc1]+ba[language^=bn]/"
        "bv*[vcodec^=avc1]+ba/"
        "bv*[vcodec^=vp9]+ba[format_note*=original]/"
        "bv*[vcodec^=vp9]+ba[language^=bn]/"
        "bv*[vcodec^=vp9]+ba/"
        "bv*[vcodec!*=av01]+ba[format_note*=original]/"
        "bv*[vcodec!*=av01]+ba/"
        "b[ext=mp4]/b";

    GPtrArray *argv = g_ptr_array_new();
    g_ptr_array_add(argv, (gpointer)program);
    g_ptr_array_add(argv, (gpointer)"-j");
    g_ptr_array_add(argv, (gpointer)"--no-playlist");
    g_ptr_array_add(argv, (gpointer)"--no-warnings");
    g_ptr_array_add(argv, (gpointer)"--no-progress");
    /* Fail fast instead of waiting on yt-dlp's default retry ladder. */
    g_ptr_array_add(argv, (gpointer)"--socket-timeout");
    g_ptr_array_add(argv, (gpointer)"10");
    g_ptr_array_add(argv, (gpointer)"--retries");
    g_ptr_array_add(argv, (gpointer)"1");
    g_ptr_array_add(argv, (gpointer)"--extractor-retries");
    g_ptr_array_add(argv, (gpointer)"1");
    g_ptr_array_add(argv, (gpointer)"--no-check-formats");
    if (extractor_args) {
        g_ptr_array_add(argv, (gpointer)"--extractor-args");
        g_ptr_array_add(argv, (gpointer)extractor_args);
    }
    g_ptr_array_add(argv, (gpointer)"-f");
    g_ptr_array_add(argv, (gpointer)fmt);
    g_ptr_array_add(argv, (gpointer)url);
    g_ptr_array_add(argv, NULL);

    if (g_cancellable_is_cancelled(cancellable)) {
        g_set_error_literal(spawn_err, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                            "cancelled");
        g_ptr_array_free(argv, TRUE);
        return FALSE;
    }

    GError *err = NULL;
    GSubprocess *proc = g_subprocess_newv((const gchar * const *)argv->pdata,
                                          G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                          G_SUBPROCESS_FLAGS_STDERR_PIPE,
                                          &err);
    g_ptr_array_free(argv, TRUE);
    if (!proc) {
        g_propagate_error(spawn_err, err);
        return FALSE;
    }

    gchar *out = NULL, *errout = NULL;
    gboolean communicated = g_subprocess_communicate_utf8(proc, NULL,
                                                          cancellable,
                                                          &out, &errout,
                                                          &err);
    if (!communicated) {
        gboolean cancelled = g_cancellable_is_cancelled(cancellable) ||
            g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        if (cancelled)
            g_subprocess_force_exit(proc);
        g_subprocess_wait(proc, NULL, NULL);
        if (cancelled)
            g_set_error_literal(spawn_err, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                "cancelled");
        else
            g_propagate_error(spawn_err, err);
        g_free(out);
        g_free(errout);
        g_object_unref(proc);
        return FALSE;
    }

    *exit_ok = g_subprocess_get_if_exited(proc) &&
               g_subprocess_get_exit_status(proc) == 0;
    *stdout_str = out;
    *stderr_str = errout;
    g_object_unref(proc);
    return TRUE;
}

/* Spawns yt-dlp on a GTask worker thread.  Cancellation is wired through the
 * process-wide shutdown cancellable. */
static void
ft_ytdlp_worker(GTask *task, gpointer source_object, gpointer task_data,
                GCancellable *cancellable)
{
    (void)task; (void)source_object;
    FtYtDlpRequest *req = task_data;

    json_object *result = NULL;
    gchar *error = NULL;
    gchar *url = g_strdup_printf("https://www.youtube.com/watch?v=%s", req->video_id);
    gchar *program = resolve_ytdlp_program();

    /* Declared before the early jump so done: never frees indeterminate
     * stack pointers when yt-dlp is missing. */
    gchar *stdout_str = NULL;
    gchar *stderr_str = NULL;
    GError *spawn_err = NULL;

    if (!program) {
        error = g_strdup("yt-dlp not found (install it or set OPENLECTURE_YTDLP)");
        goto done;
    }

    /* VISIONOS is the fastest client that still exposes the full adaptive
     * ladder.  Keep a couple of alternates for when YouTube temporarily
     * rejects one client. */
    static const gchar *const extractor_args[] = {
        "youtube:player_client=visionos",
        "youtube:player_client=android_vr",
        NULL,
        "youtube:player_client=web_safari",
    };

    for (guint attempt = 0; attempt < G_N_ELEMENTS(extractor_args) && !result; attempt++) {
        if (g_cancellable_is_cancelled(cancellable) ||
            ft_api_is_shutting_down()) {
            g_clear_pointer(&error, g_free);
            error = g_strdup("cancelled");
            break;
        }

        g_clear_pointer(&stdout_str, g_free);
        g_clear_pointer(&stderr_str, g_free);
        g_clear_pointer(&error, g_free);
        g_clear_error(&spawn_err);
        gboolean exit_ok = FALSE;

        gboolean ok = ytdlp_run(program, url, extractor_args[attempt],
                                cancellable, &stdout_str, &stderr_str,
                                &exit_ok, &spawn_err);
        if (!ok) {
            if (g_error_matches(spawn_err, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
                g_cancellable_is_cancelled(cancellable) ||
                ft_api_is_shutting_down()) {
                error = g_strdup("cancelled");
            } else {
                error = g_strdup_printf("failed to run yt-dlp: %s",
                                        spawn_err ? spawn_err->message
                                                  : "unknown error");
            }
            break;
        }

        if (!exit_ok || !stdout_str || !*stdout_str) {
            gchar *tail = g_strdup(stderr_str ? stderr_str : "");
            g_strstrip(tail);
            if (strlen(tail) > 300)
                tail[300] = '\0';
            error = g_strdup_printf("yt-dlp failed: %s", *tail ? tail : "no output");
            g_free(tail);
            continue;
        }

        json_tokener *tok = json_tokener_new();
        result = json_tokener_parse_ex(tok, stdout_str, (int)strlen(stdout_str));
        json_tokener_free(tok);

        if (!result)
            error = g_strdup("yt-dlp: failed to parse JSON output");
    }

done:
    g_free(program);
    g_free(url);
    g_free(stdout_str);
    g_free(stderr_str);
    g_clear_error(&spawn_err);

    api_post_result(req->callback, result, error, req->user_data);
    ft_api_worker_end();
}

void
ft_api_extract_stream_url_ytdlp_only(FtApp *app, const gchar *video_id,
                                     FtApiCallback callback, gpointer user_data)
{
    g_return_if_fail(app && video_id && callback);
    if (ft_api_is_shutting_down()) {
        callback(NULL, "cancelled", user_data);
        return;
    }

    FtYtDlpRequest *req = g_new0(FtYtDlpRequest, 1);
    req->video_id = g_strdup(video_id);
    req->callback = callback;
    req->user_data = user_data;

    ft_api_worker_begin();
    GTask *task = g_task_new(NULL, ft_api_shutdown_cancellable(), NULL, NULL);
    g_task_set_task_data(task, req, (GDestroyNotify)ft_ytdlp_request_free);
    g_task_run_in_thread(task, ft_ytdlp_worker);
    g_object_unref(task);
}

/*
 * Successful resolver responses are cached for four hours; one entry holds the
 * entire quality ladder, so switching quality or revisiting a video costs
 * nothing.  Concurrent requests for the same id wait on one in-flight
 * resolver instead of spawning another process.
 */

#define FT_STREAM_CACHE_TTL_US (4 * G_TIME_SPAN_HOUR)
#define FT_STREAM_CACHE_MAX_ENTRIES 64
#define FT_STREAM_DISK_CACHE_MAX_FILES 256

typedef struct {
    json_object *result;
    gint64 stored_us;
    guint64 last_used;
} StreamCacheEntry;

typedef struct {
    FtApiCallback callback;
    gpointer user_data;
} StreamWaiter;

typedef struct {
    gchar *video_id;
    GPtrArray *waiters;
} StreamPending;

typedef struct {
    GPtrArray *waiters;
    json_object *result;
    gchar *error;
} StreamDelivery;

static GHashTable *g_stream_cache = NULL;
static GHashTable *g_stream_pending = NULL;
static GMutex g_stream_mutex;
static guint64 g_stream_use_seq = 0;

static void
stream_cache_entry_free(gpointer data)
{
    StreamCacheEntry *entry = data;
    if (!entry)
        return;
    if (entry->result)
        json_object_put(entry->result);
    g_free(entry);
}

static void
stream_waiter_free(gpointer data)
{
    g_free(data);
}

static void
stream_pending_free(gpointer data)
{
    StreamPending *pending = data;
    if (!pending)
        return;
    g_clear_pointer(&pending->video_id, g_free);
    if (pending->waiters)
        g_ptr_array_unref(pending->waiters);
    g_free(pending);
}

/* Caller holds g_stream_mutex. */
static void
ensure_stream_tables_locked(void)
{
    if (!g_stream_cache) {
        g_stream_cache = g_hash_table_new_full(
            g_str_hash, g_str_equal, g_free, stream_cache_entry_free);
    }
    if (!g_stream_pending) {
        g_stream_pending = g_hash_table_new_full(
            g_str_hash, g_str_equal, g_free, stream_pending_free);
    }
}

/* Caller holds g_stream_mutex.  Expired entries are evicted on lookup. */
static json_object *
stream_cache_lookup_locked(const gchar *video_id)
{
    if (!video_id || !g_stream_cache)
        return NULL;

    StreamCacheEntry *entry = g_hash_table_lookup(g_stream_cache, video_id);
    if (!entry)
        return NULL;

    if (g_get_monotonic_time() - entry->stored_us > FT_STREAM_CACHE_TTL_US) {
        g_hash_table_remove(g_stream_cache, video_id);
        return NULL;
    }
    entry->last_used = ++g_stream_use_seq;
    return entry->result;
}

/* Caller holds g_stream_mutex.  Inserts an owned reference and evicts the
 * least-recently-used entry when the memory cache is full. */
static void
stream_cache_insert_locked(const gchar *video_id, json_object *result)
{
    if (!video_id || !result)
        return;
    ensure_stream_tables_locked();

    if (!g_hash_table_contains(g_stream_cache, video_id) &&
        g_hash_table_size(g_stream_cache) >= FT_STREAM_CACHE_MAX_ENTRIES) {
        GHashTableIter iter;
        gpointer key, value;
        gchar *victim = NULL;
        guint64 oldest = G_MAXUINT64;
        g_hash_table_iter_init(&iter, g_stream_cache);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            StreamCacheEntry *e = value;
            if (e->last_used < oldest) {
                oldest = e->last_used;
                victim = key;
            }
        }
        if (victim)
            g_hash_table_remove(g_stream_cache, victim);
    }

    StreamCacheEntry *entry = g_new0(StreamCacheEntry, 1);
    entry->result = json_object_get(result);
    entry->stored_us = g_get_monotonic_time();
    entry->last_used = ++g_stream_use_seq;
    g_hash_table_replace(g_stream_cache, g_strdup(video_id), entry);
}

/* A video id is part of a cache path, so accept only the YouTube alphabet. */
static gboolean
stream_id_is_safe(const gchar *video_id)
{
    if (!video_id || strlen(video_id) != 11)
        return FALSE;
    for (const gchar *p = video_id; *p; p++) {
        if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_')
            return FALSE;
    }
    return TRUE;
}

static gchar *
stream_disk_cache_path(const gchar *video_id)
{
    if (!stream_id_is_safe(video_id))
        return NULL;
    gchar *name = g_strconcat(video_id, ".json", NULL);
    gchar *path = g_build_filename(g_get_user_cache_dir(), "openlecture",
                                   "streams", name, NULL);
    g_free(name);
    return path;
}

/* Keeps the resolved ladder across launches; the signed URLs are valid for
 * roughly six hours, so the four-hour memory TTL is also used here. */
static json_object *
stream_disk_cache_load(const gchar *video_id)
{
    gchar *path = stream_disk_cache_path(video_id);
    if (!path)
        return NULL;

    GStatBuf st;
    if (g_stat(path, &st) != 0) {
        g_free(path);
        return NULL;
    }

    gint64 age = g_get_real_time() -
                 (gint64)st.st_mtime * G_USEC_PER_SEC;
    if (age < 0 || age > FT_STREAM_CACHE_TTL_US) {
        g_unlink(path);
        g_free(path);
        return NULL;
    }

    gchar *text = NULL;
    gsize len = 0;
    if (!g_file_get_contents(path, &text, &len, NULL)) {
        g_free(path);
        return NULL;
    }

    json_tokener *tok = json_tokener_new();
    json_object *result = json_tokener_parse_ex(tok, text, (int)len);
    json_tokener_free(tok);
    g_free(text);

    if (!result || !json_object_is_type(result, json_type_object)) {
        if (result)
            json_object_put(result);
        g_unlink(path);
        g_free(path);
        return NULL;
    }
    g_free(path);
    return result;
}

/* Removes expired files from the disk cache and bounds the total file count.
 * Called after each successful store; the directory is normally tiny. */
static void
stream_disk_cache_sweep(void)
{
    gchar *dir = g_build_filename(g_get_user_cache_dir(), "openlecture",
                                  "streams", NULL);
    GDir *d = g_dir_open(dir, 0, NULL);
    if (!d) {
        g_free(dir);
        return;
    }

    typedef struct {
        gchar *path;
        gint64 mtime;
    } DiskEntry;
    GArray *remaining = g_array_new(FALSE, FALSE, sizeof(DiskEntry));
    gint64 now = g_get_real_time();
    const gchar *name;
    while ((name = g_dir_read_name(d)) != NULL) {
        if (!g_str_has_suffix(name, ".json"))
            continue;
        gchar *path = g_build_filename(dir, name, NULL);
        GStatBuf st;
        if (g_stat(path, &st) != 0) {
            g_free(path);
            continue;
        }
        gint64 age = now - (gint64)st.st_mtime * G_USEC_PER_SEC;
        if (age < 0 || age > FT_STREAM_CACHE_TTL_US) {
            g_unlink(path);
            g_free(path);
            continue;
        }
        DiskEntry e = { path, (gint64)st.st_mtime };
        g_array_append_val(remaining, e);
    }
    g_dir_close(d);

    if (remaining->len > FT_STREAM_DISK_CACHE_MAX_FILES) {
        /* Sort newest first, then delete everything past the cap. */
        for (guint i = 0; i < remaining->len; i++) {
            for (guint j = i + 1; j < remaining->len; j++) {
                DiskEntry *a = &g_array_index(remaining, DiskEntry, i);
                DiskEntry *b = &g_array_index(remaining, DiskEntry, j);
                if (b->mtime > a->mtime) {
                    DiskEntry tmp = *a;
                    *a = *b;
                    *b = tmp;
                }
            }
        }
        for (guint i = FT_STREAM_DISK_CACHE_MAX_FILES;
             i < remaining->len; i++) {
            DiskEntry *e = &g_array_index(remaining, DiskEntry, i);
            g_unlink(e->path);
        }
    }
    for (guint i = 0; i < remaining->len; i++)
        g_free(g_array_index(remaining, DiskEntry, i).path);
    g_array_free(remaining, TRUE);
    g_free(dir);
}

static void
stream_disk_cache_store(const gchar *video_id, json_object *result)
{
    if (!result)
        return;
    gchar *path = stream_disk_cache_path(video_id);
    if (!path)
        return;

    gchar *dir = g_path_get_dirname(path);
    if (g_mkdir_with_parents(dir, 0700) == 0) {
        const gchar *text = json_object_to_json_string_ext(
            result, JSON_C_TO_STRING_PLAIN);
        if (text)
            g_file_set_contents(path, text, -1, NULL);
    }
    g_free(dir);
    g_free(path);
    stream_disk_cache_sweep();
}

static StreamDelivery *
stream_delivery_new(json_object *owned_result, const gchar *error)
{
    StreamDelivery *delivery = g_new0(StreamDelivery, 1);
    delivery->waiters = g_ptr_array_new_with_free_func(stream_waiter_free);
    delivery->result = owned_result;
    delivery->error = g_strdup(error);
    return delivery;
}

static void
stream_delivery_add(StreamDelivery *delivery, FtApiCallback callback,
                    gpointer user_data)
{
    StreamWaiter *waiter = g_new0(StreamWaiter, 1);
    waiter->callback = callback;
    waiter->user_data = user_data;
    g_ptr_array_add(delivery->waiters, waiter);
}

static void
stream_delivery_invoke(gpointer user_data)
{
    StreamDelivery *delivery = user_data;
    if (ft_api_is_shutting_down()) {
        if (delivery->result) {
            json_object_put(delivery->result);
            delivery->result = NULL;
        }
        if (!delivery->error)
            delivery->error = g_strdup("cancelled");
    }

    for (guint i = 0; i < delivery->waiters->len; i++) {
        StreamWaiter *waiter = g_ptr_array_index(delivery->waiters, i);
        if (waiter->callback)
            waiter->callback(delivery->result, delivery->error, waiter->user_data);
    }

    if (delivery->result)
        json_object_put(delivery->result);
    g_clear_pointer(&delivery->error, g_free);
    g_ptr_array_unref(delivery->waiters);
    g_free(delivery);
}

/* Store the response and wake every waiter, including those that joined while
 * the extraction was still running. */
static void
stream_resolve_finish(const gchar *video_id, json_object *result,
                      const gchar *error)
{
    GPtrArray *waiters = NULL;
    gboolean cancelled = ft_api_is_shutting_down();
    json_object *deliver_result = cancelled ? NULL : result;
    const gchar *deliver_error = cancelled ? "cancelled" : error;

    if (deliver_result)
        stream_disk_cache_store(video_id, deliver_result);

    g_mutex_lock(&g_stream_mutex);
    ensure_stream_tables_locked();

    if (deliver_result)
        stream_cache_insert_locked(video_id, deliver_result);

    StreamPending *pending = g_hash_table_lookup(g_stream_pending, video_id);
    if (pending) {
        /* Keep the array alive across g_hash_table_remove(). */
        waiters = g_ptr_array_ref(pending->waiters);
        g_hash_table_remove(g_stream_pending, video_id);
    }
    g_mutex_unlock(&g_stream_mutex);

    if (!waiters)
        return;

    for (guint i = 0; i < waiters->len; i++) {
        StreamWaiter *waiter = g_ptr_array_index(waiters, i);
        if (waiter->callback)
            waiter->callback(deliver_result, deliver_error,
                             waiter->user_data);
    }
    g_ptr_array_unref(waiters);
}

/* Final callback for the resolver chain; user_data is the duplicated video id
 * allocated in ft_api_extract_stream_url(). */
static void
on_stream_resolve_finished(json_object *result, const gchar *error,
                           gpointer user_data)
{
    gchar *video_id = user_data;
    stream_resolve_finish(video_id, result, error);
    g_free(video_id);
}

/* Caller holds g_stream_mutex.  The callback runs from an idle so cache hits
 * have the same asynchronous contract as network results. */
static void
stream_deliver_locked(json_object *result, FtApiCallback callback,
                      gpointer user_data)
{
    StreamDelivery *delivery = stream_delivery_new(json_object_get(result), NULL);
    stream_delivery_add(delivery, callback, user_data);
    api_post_to_main(stream_delivery_invoke, delivery);
}

gboolean
ft_api_stream_cache_has(const gchar *video_id)
{
    if (!video_id)
        return FALSE;

    g_mutex_lock(&g_stream_mutex);
    ensure_stream_tables_locked();
    json_object *result = stream_cache_lookup_locked(video_id);
    g_mutex_unlock(&g_stream_mutex);
    return result != NULL;
}

guint
ft_api_stream_cache_size(void)
{
    g_mutex_lock(&g_stream_mutex);
    ensure_stream_tables_locked();
    GHashTableIter iter;
    gpointer key, value;
    gint64 now = g_get_monotonic_time();
    GList *expired = NULL;
    g_hash_table_iter_init(&iter, g_stream_cache);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        StreamCacheEntry *entry = value;
        if (now - entry->stored_us > FT_STREAM_CACHE_TTL_US)
            expired = g_list_prepend(expired, g_strdup(key));
    }
    for (GList *l = expired; l; l = l->next)
        g_hash_table_remove(g_stream_cache, l->data);
    g_list_free_full(expired, g_free);

    guint size = g_hash_table_size(g_stream_cache);
    g_mutex_unlock(&g_stream_mutex);
    return size;
}

void
ft_api_stream_cache_clear(void)
{
    g_mutex_lock(&g_stream_mutex);
    if (g_stream_cache)
        g_hash_table_remove_all(g_stream_cache);
    g_mutex_unlock(&g_stream_mutex);
}

void
ft_api_stream_cache_remove(const gchar *video_id)
{
    if (!video_id)
        return;

    g_mutex_lock(&g_stream_mutex);
    if (g_stream_cache)
        g_hash_table_remove(g_stream_cache, video_id);
    g_mutex_unlock(&g_stream_mutex);

    gchar *path = stream_disk_cache_path(video_id);
    if (path) {
        g_unlink(path);
        g_free(path);
    }
}

typedef struct {
    FtApp *app;
    gchar *video_id;
    gchar *ytdlp_error;
    FtApiCallback final_cb;
    gpointer final_user_data;
} FallbackCtx;

static void
fallback_ctx_free(FallbackCtx *c)
{
    if (!c) return;
    g_free(c->video_id);
    g_free(c->ytdlp_error);
    g_free(c);
}

static gchar *
stream_error_message(const gchar *ytdlp_error, const gchar *invidious_error)
{
    const gchar *advice =
        "Update yt-dlp with 'yt-dlp -U' and check your network.";
    if (ytdlp_error && strstr(ytdlp_error, "not found"))
        advice = "Install yt-dlp and set OPENLECTURE_YTDLP if it is not on PATH.";

    return g_strdup_printf("Could not resolve this video. yt-dlp: %s. "
                           "Invidious: %s. %s",
                           ytdlp_error ? ytdlp_error : "unknown error",
                           invidious_error ? invidious_error : "unknown error",
                           advice);
}

static void
on_inv_result_or_fallback(json_object *result, const gchar *error, gpointer ud)
{
    FallbackCtx *c = ud;
    if (result && !error) {
        if (c->final_cb) c->final_cb(result, NULL, c->final_user_data);
    } else if (c->final_cb) {
        gchar *message = stream_error_message(c->ytdlp_error, error);
        g_warning("stream resolution failed: %s", message);
        c->final_cb(NULL, message, c->final_user_data);
        g_free(message);
    }
    fallback_ctx_free(c);
}

static void
on_ytdlp_result_or_fallback(json_object *result, const gchar *error, gpointer ud)
{
    FallbackCtx *c = ud;

    if (result && !error) {
        if (c->final_cb) c->final_cb(result, NULL, c->final_user_data);
        fallback_ctx_free(c);
        return;
    }

    if (ft_api_is_shutting_down()) {
        if (c->final_cb)
            c->final_cb(NULL, "cancelled", c->final_user_data);
        fallback_ctx_free(c);
        return;
    }

    g_free(c->ytdlp_error);
    c->ytdlp_error = g_strdup(error ? error : "unknown error");
    g_warning("yt-dlp extraction failed (%s), trying Invidious", c->ytdlp_error);

    gchar *inv_path = g_strdup_printf("/api/v1/videos/%s", c->video_id);
    ft_api_race_instances(inv_path, on_inv_result_or_fallback, c, NULL);
    g_free(inv_path);
}

static void
on_innertube_result_or_ytdlp(json_object *result, const gchar *error,
                             gpointer ud)
{
    FallbackCtx *c = ud;

    if (result && !error) {
        if (c->final_cb)
            c->final_cb(result, NULL, c->final_user_data);
        fallback_ctx_free(c);
        return;
    }

    if (ft_api_is_shutting_down() ||
        (error && g_strcmp0(error, "cancelled") == 0)) {
        if (c->final_cb)
            c->final_cb(NULL, "cancelled", c->final_user_data);
        fallback_ctx_free(c);
        return;
    }

    g_debug("direct stream resolution failed (%s), trying yt-dlp",
            error ? error : "unknown error");
    ft_api_extract_stream_url_ytdlp_only(c->app, c->video_id,
                                         on_ytdlp_result_or_fallback, c);
}

/*
 * The direct InnerTube player request is attempted first because it resolves
 * in a fraction of the time of a yt-dlp process.  If YouTube rejects it, the
 * yt-dlp resolver and finally Invidious are tried.  On success the callback's
 * result is borrowed and must not be unreffed.
 *
 * The result is a yt-dlp "formats" array, InnerTube "streamingData", or
 * Invidious "formatStreams"/"adaptiveFormats"; watch.c understands all three.
 */
void
ft_api_extract_stream_url(FtApp *app, const gchar *video_id,
                          FtApiCallback callback, gpointer user_data)
{
    g_return_if_fail(app && video_id && callback);
    if (ft_api_is_shutting_down()) {
        api_post_result(callback, NULL, g_strdup("cancelled"), user_data);
        return;
    }

    g_mutex_lock(&g_stream_mutex);
    ensure_stream_tables_locked();

    json_object *cached = stream_cache_lookup_locked(video_id);
    if (cached) {
        stream_deliver_locked(cached, callback, user_data);
        g_mutex_unlock(&g_stream_mutex);
        return;
    }

    StreamPending *pending = g_hash_table_lookup(g_stream_pending, video_id);
    if (pending) {
        StreamWaiter *waiter = g_new0(StreamWaiter, 1);
        waiter->callback = callback;
        waiter->user_data = user_data;
        g_ptr_array_add(pending->waiters, waiter);
        g_mutex_unlock(&g_stream_mutex);
        return;
    }
    g_mutex_unlock(&g_stream_mutex);

    json_object *disk = stream_disk_cache_load(video_id);
    if (disk) {
        g_mutex_lock(&g_stream_mutex);
        ensure_stream_tables_locked();

        cached = stream_cache_lookup_locked(video_id);
        if (cached) {
            json_object_put(disk);
            stream_deliver_locked(cached, callback, user_data);
            g_mutex_unlock(&g_stream_mutex);
            return;
        }

        pending = g_hash_table_lookup(g_stream_pending, video_id);
        if (pending) {
            json_object_put(disk);
            StreamWaiter *waiter = g_new0(StreamWaiter, 1);
            waiter->callback = callback;
            waiter->user_data = user_data;
            g_ptr_array_add(pending->waiters, waiter);
            g_mutex_unlock(&g_stream_mutex);
            return;
        }

        stream_cache_insert_locked(video_id, disk);

        stream_deliver_locked(disk, callback, user_data);
        g_mutex_unlock(&g_stream_mutex);
        return;
    }

    g_mutex_lock(&g_stream_mutex);
    ensure_stream_tables_locked();

    cached = stream_cache_lookup_locked(video_id);
    if (cached) {
        stream_deliver_locked(cached, callback, user_data);
        g_mutex_unlock(&g_stream_mutex);
        return;
    }

    pending = g_hash_table_lookup(g_stream_pending, video_id);
    if (pending) {
        StreamWaiter *waiter = g_new0(StreamWaiter, 1);
        waiter->callback = callback;
        waiter->user_data = user_data;
        g_ptr_array_add(pending->waiters, waiter);
        g_mutex_unlock(&g_stream_mutex);
        return;
    }

    pending = g_new0(StreamPending, 1);
    pending->video_id = g_strdup(video_id);
    pending->waiters = g_ptr_array_new_with_free_func(stream_waiter_free);
    StreamWaiter *waiter = g_new0(StreamWaiter, 1);
    waiter->callback = callback;
    waiter->user_data = user_data;
    g_ptr_array_add(pending->waiters, waiter);
    g_hash_table_insert(g_stream_pending, g_strdup(video_id), pending);
    g_mutex_unlock(&g_stream_mutex);

    FallbackCtx *ctx = g_new0(FallbackCtx, 1);
    ctx->app = app;
    ctx->video_id = g_strdup(video_id);
    ctx->final_cb = on_stream_resolve_finished;
    ctx->final_user_data = g_strdup(video_id);

    ft_api_extract_stream_url_innertube_only(
        app, video_id, on_innertube_result_or_ytdlp, ctx);
}

void
ft_api_shutdown(void)
{
    g_mutex_lock(&g_lifecycle_mutex);
    g_shutting_down = TRUE;
    if (!g_shutdown_cancellable)
        g_shutdown_cancellable = g_cancellable_new();
    g_cancellable_cancel(g_shutdown_cancellable);
    while (g_active_workers > 0)
        g_cond_wait(&g_lifecycle_cond, &g_lifecycle_mutex);
    g_mutex_unlock(&g_lifecycle_mutex);

    /* Deliver (as cancellations) any main-thread callbacks already queued.
     * Callbacks may queue follow-up dispatches, so repeat until empty. */
    for (;;) {
        api_drain_dispatches();
        g_mutex_lock(&g_dispatch_mutex);
        gboolean empty = (g_pending_dispatches == NULL);
        g_mutex_unlock(&g_dispatch_mutex);
        if (empty)
            break;
    }

    /* Wake any stream waiters that never got a callback. */
    GPtrArray *pending_waiters = g_ptr_array_new_with_free_func(
        (GDestroyNotify)g_ptr_array_unref);
    g_mutex_lock(&g_stream_mutex);
    if (g_stream_pending) {
        GHashTableIter iter;
        gpointer key, value;
        g_hash_table_iter_init(&iter, g_stream_pending);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            StreamPending *pending = value;
            if (pending->waiters)
                g_ptr_array_add(pending_waiters,
                                g_ptr_array_ref(pending->waiters));
        }
    }
    g_clear_pointer(&g_stream_cache, g_hash_table_destroy);
    g_clear_pointer(&g_stream_pending, g_hash_table_destroy);
    g_mutex_unlock(&g_stream_mutex);

    for (guint i = 0; i < pending_waiters->len; i++) {
        GPtrArray *waiters = g_ptr_array_index(pending_waiters, i);
        for (guint j = 0; j < waiters->len; j++) {
            StreamWaiter *waiter = g_ptr_array_index(waiters, j);
            if (waiter->callback)
                waiter->callback(NULL, "cancelled", waiter->user_data);
        }
    }
    g_ptr_array_unref(pending_waiters);

    g_mutex_lock(&g_instance_mutex);
    g_clear_pointer(&g_last_working_instance, g_free);
    g_mutex_unlock(&g_instance_mutex);
    g_mutex_lock(&g_visitor_data_mutex);
    g_clear_pointer(&g_visitor_data, g_free);
    g_mutex_unlock(&g_visitor_data_mutex);
    /* No curl_global_cleanup(): thumbnail workers may still be finishing, and
     * tearing libcurl down under them is undefined behaviour. */
}
