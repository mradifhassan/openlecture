/*
 * Persistence via a GKeyFile (INI-style) in the user config directory.  JSON
 * strings are stored inside key file groups, so one openlecture.ini holds
 * settings, subscribed channels, the catalog cache, history and playlists.
 */

#include <string.h>
#include <time.h>

#include <json-c/json.h>

#include "storage.h"
#include "config.h"

#define FT_GROUP_SETTINGS   "Settings"
#define FT_GROUP_CHANNELS   "Channels"
#define FT_GROUP_CATALOG    "Catalog"
#define FT_GROUP_HISTORY    "History"
#define FT_GROUP_PLAYLISTS  "Playlists"
#define FT_GROUP_ROUTE      "Route"

gchar *
ft_storage_default_path(void)
{
    return g_build_filename(g_get_user_config_dir(), "openlecture",
                            "openlecture.ini", NULL);
}

gboolean
ft_storage_open(const gchar *file_path, FtStorage *storage)
{
    g_return_val_if_fail(file_path != NULL && storage != NULL, FALSE);

    storage->keyfile = g_key_file_new();
    storage->file_path = g_strdup(file_path);

    gchar *dir = g_path_get_dirname(file_path);
    g_mkdir_with_parents(dir, 0700);
    g_free(dir);

    GError *err = NULL;
    if (!g_key_file_load_from_file(storage->keyfile, file_path,
                                   G_KEY_FILE_NONE, &err)) {
        /* A missing file is fine; start empty. */
        g_clear_error(&err);
    }
    return TRUE;
}

void
ft_storage_close(FtStorage *storage)
{
    if (!storage) return;
    g_clear_pointer(&storage->file_path, g_free);
    if (storage->keyfile) g_key_file_free(storage->keyfile);
    storage->keyfile = NULL;
}

gboolean
ft_storage_save(FtStorage *storage)
{
    g_return_val_if_fail(storage && storage->keyfile && storage->file_path, FALSE);
    GError *err = NULL;
    gboolean ok = g_key_file_save_to_file(storage->keyfile, storage->file_path, &err);
    if (!ok) g_warning("Failed to save storage: %s", err->message);
    g_clear_error(&err);
    return ok;
}

static gchar *
list_to_json(GList *list)
{
    json_object *arr = json_object_new_array();
    for (GList *l = list; l; l = l->next)
        json_object_array_add(arr, json_object_new_string((const gchar *)l->data));
    gchar *s = g_strdup(json_object_to_json_string(arr));
    json_object_put(arr);
    return s;
}

static GList *
json_to_list(const gchar *json_text)
{
    GList *list = NULL;
    if (!json_text) return NULL;
    json_object *obj = json_tokener_parse(json_text);
    if (!obj || !json_object_is_type(obj, json_type_array)) {
        if (obj) json_object_put(obj);
        return NULL;
    }
    size_t n = json_object_array_length(obj);
    for (size_t i = 0; i < n; i++) {
        json_object *item = json_object_array_get_idx(obj, i);
        list = g_list_append(list, g_strdup(json_object_get_string(item)));
    }
    json_object_put(obj);
    return list;
}

gboolean
ft_storage_load_setting(FtStorage *storage, const gchar *key, gchar **out_value)
{
    g_return_val_if_fail(storage && storage->keyfile && key, FALSE);
    GError *err = NULL;
    gchar *val = g_key_file_get_string(storage->keyfile, FT_GROUP_SETTINGS, key, &err);
    if (err) { g_clear_error(&err); return FALSE; }
    if (val) { *out_value = val; return TRUE; }
    return FALSE;
}

gboolean
ft_storage_save_setting(FtStorage *storage, const gchar *key, const gchar *value)
{
    g_return_val_if_fail(storage && storage->keyfile && key && value, FALSE);
    g_key_file_set_string(storage->keyfile, FT_GROUP_SETTINGS, key, value);
    return ft_storage_save(storage);
}

gboolean
ft_storage_load_channels(FtStorage *storage, GList **out_channels)
{
    g_return_val_if_fail(storage && storage->keyfile && out_channels, FALSE);
    GError *err = NULL;
    gchar *json_text = g_key_file_get_string(storage->keyfile, FT_GROUP_CHANNELS,
                                             "subscribed", &err);
    if (err) { g_clear_error(&err); *out_channels = NULL; return TRUE; }
    GList *ids = json_to_list(json_text);
    g_free(json_text);
    /* Channel ids only; the caller maps them to FtChannel via the catalog. */
    *out_channels = ids;
    return ids != NULL;
}

gboolean
ft_storage_save_channels(FtStorage *storage, GList *channels)
{
    g_return_val_if_fail(storage && storage->keyfile, FALSE);
    /* channels is a GList of FtChannel*; only the ids are stored. */
    GList *id_list = NULL;
    for (GList *l = channels; l; l = l->next) {
        FtChannel *ch = l->data;
        id_list = g_list_append(id_list, g_strdup(ch->id));
    }
    gchar *json_text = list_to_json(id_list);
    g_list_free_full(id_list, g_free);
    g_key_file_set_string(storage->keyfile, FT_GROUP_CHANNELS, "subscribed", json_text);
    g_free(json_text);
    return ft_storage_save(storage);
}

gboolean
ft_storage_load_catalog_cache(FtStorage *storage, GHashTable **out_catalog)
{
    g_return_val_if_fail(storage && storage->keyfile && out_catalog, FALSE);
    *out_catalog = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                         (GDestroyNotify)ft_catalog_free);
    GError *err = NULL;
    gchar *json_text = g_key_file_get_string(storage->keyfile, FT_GROUP_CATALOG,
                                             "cache", &err);
    if (err) { g_clear_error(&err); return TRUE; }
    if (!json_text) { g_free(json_text); return TRUE; }

    json_object *obj = json_tokener_parse(json_text);
    g_free(json_text);
    if (!obj || !json_object_is_type(obj, json_type_object)) {
        if (obj) json_object_put(obj);
        return TRUE;
    }

    json_object_object_foreach(obj, key, val) {
        if (!json_object_is_type(val, json_type_array)) continue;
        FtCatalog *cat = ft_catalog_new((gchar *)key);
        size_t n = json_object_array_length(val);
        for (size_t i = 0; i < n; i++) {
            json_object *item = json_object_array_get_idx(val, i);
            if (!json_object_is_type(item, json_type_object)) continue;
            FtVideo *v = ft_video_new();
            json_object *fid = NULL, *ftitle = NULL, *fdur = NULL, *fthumb = NULL;
            json_object *fchid = NULL, *fchname = NULL, *fdesc = NULL;
            json_object_object_get_ex(item, "id", &fid);
            json_object_object_get_ex(item, "title", &ftitle);
            json_object_object_get_ex(item, "duration", &fdur);
            json_object_object_get_ex(item, "thumbnail", &fthumb);
            json_object_object_get_ex(item, "channelId", &fchid);
            json_object_object_get_ex(item, "channelName", &fchname);
            json_object_object_get_ex(item, "description", &fdesc);
            if (fid) v->id = g_strdup(json_object_get_string(fid));
            if (ftitle) v->title = g_strdup(json_object_get_string(ftitle));
            if (fdur) v->duration = g_strdup(json_object_get_string(fdur));
            if (fthumb) v->thumbnail = g_strdup(json_object_get_string(fthumb));
            if (fchid) v->channel_id = g_strdup(json_object_get_string(fchid));
            if (fchname) v->channel_name = g_strdup(json_object_get_string(fchname));
            if (fdesc) v->description = g_strdup(json_object_get_string(fdesc));
            v->avatar_color = g_strdup("bg-red-600");
            v->initials = g_strdup("??");
            cat->videos = g_list_append(cat->videos, v);
        }
        g_hash_table_insert(*out_catalog, g_strdup(key), cat);
    }
    json_object_put(obj);
    return TRUE;
}

gboolean
ft_storage_save_catalog_cache(FtStorage *storage, GHashTable *catalog)
{
    g_return_val_if_fail(storage && storage->keyfile && catalog, FALSE);
    json_object *obj = json_object_new_object();
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, catalog);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        FtCatalog *cat = value;
        json_object *arr = json_object_new_array();
        for (GList *l = cat->videos; l; l = l->next) {
            FtVideo *v = l->data;
            json_object *item = json_object_new_object();
            json_object_object_add(item, "id", json_object_new_string(v->id ? v->id : ""));
            json_object_object_add(item, "title", json_object_new_string(v->title ? v->title : ""));
            json_object_object_add(item, "duration", json_object_new_string(v->duration ? v->duration : ""));
            json_object_object_add(item, "thumbnail", json_object_new_string(v->thumbnail ? v->thumbnail : ""));
            json_object_object_add(item, "channelId", json_object_new_string(v->channel_id ? v->channel_id : ""));
            json_object_object_add(item, "channelName", json_object_new_string(v->channel_name ? v->channel_name : ""));
            json_object_object_add(item, "description", json_object_new_string(v->description ? v->description : ""));
            json_object_array_add(arr, item);
        }
        json_object_object_add(obj, (const gchar *)key, arr);
    }
    const gchar *json_text = json_object_to_json_string(obj);
    g_key_file_set_string(storage->keyfile, FT_GROUP_CATALOG, "cache", json_text);
    json_object_put(obj);
    return ft_storage_save(storage);
}

FtHistoryItem *
ft_history_item_new(void)
{
    return g_new0(FtHistoryItem, 1);
}

FtHistoryItem *
ft_history_item_copy(const FtHistoryItem *src)
{
    if (!src)
        return NULL;
    FtHistoryItem *item = ft_history_item_new();
    item->video_id = g_strdup(src->video_id);
    item->title = g_strdup(src->title);
    item->thumbnail = g_strdup(src->thumbnail);
    item->channel_id = g_strdup(src->channel_id);
    item->channel_name = g_strdup(src->channel_name);
    item->position = src->position;
    item->duration = src->duration;
    item->updated_at = src->updated_at;
    return item;
}

void
ft_history_item_free(FtHistoryItem *item)
{
    if (!item)
        return;
    g_free(item->video_id);
    g_free(item->title);
    g_free(item->thumbnail);
    g_free(item->channel_id);
    g_free(item->channel_name);
    g_free(item);
}

static FtHistoryItem *
history_item_from_json(const gchar *text)
{
    if (!text || !*text)
        return NULL;

    json_tokener *tok = json_tokener_new();
    json_object *obj = json_tokener_parse_ex(tok, text, (int)strlen(text));
    json_tokener_free(tok);
    if (!obj || !json_object_is_type(obj, json_type_object)) {
        if (obj)
            json_object_put(obj);
        return NULL;
    }

    FtHistoryItem *item = ft_history_item_new();
    json_object *field = NULL;
    if (json_object_object_get_ex(obj, "video_id", &field) && field)
        item->video_id = g_strdup(json_object_get_string(field));
    if (json_object_object_get_ex(obj, "title", &field) && field)
        item->title = g_strdup(json_object_get_string(field));
    if (json_object_object_get_ex(obj, "thumbnail", &field) && field)
        item->thumbnail = g_strdup(json_object_get_string(field));
    if (json_object_object_get_ex(obj, "channel_id", &field) && field)
        item->channel_id = g_strdup(json_object_get_string(field));
    if (json_object_object_get_ex(obj, "channel_name", &field) && field)
        item->channel_name = g_strdup(json_object_get_string(field));
    if (json_object_object_get_ex(obj, "position", &field) && field)
        item->position = json_object_get_double(field);
    if (json_object_object_get_ex(obj, "duration", &field) && field)
        item->duration = json_object_get_double(field);
    if (json_object_object_get_ex(obj, "updated_at", &field) && field)
        item->updated_at = json_object_get_int64(field);

    json_object_put(obj);
    if (!item->video_id) {
        ft_history_item_free(item);
        return NULL;
    }
    return item;
}

gboolean
ft_storage_save_history(FtStorage *storage, const FtHistoryItem *item)
{
    g_return_val_if_fail(storage && storage->keyfile && item &&
                         item->video_id && *item->video_id, FALSE);

    json_object *obj = json_object_new_object();
    json_object_object_add(obj, "video_id",
        json_object_new_string(item->video_id));
    json_object_object_add(obj, "title",
        json_object_new_string(item->title ? item->title : ""));
    json_object_object_add(obj, "thumbnail",
        json_object_new_string(item->thumbnail ? item->thumbnail : ""));
    json_object_object_add(obj, "channel_id",
        json_object_new_string(item->channel_id ? item->channel_id : ""));
    json_object_object_add(obj, "channel_name",
        json_object_new_string(item->channel_name ? item->channel_name : ""));
    json_object_object_add(obj, "position",
        json_object_new_double(item->position > 0 ? item->position : 0));
    json_object_object_add(obj, "duration",
        json_object_new_double(item->duration > 0 ? item->duration : 0));
    json_object_object_add(obj, "updated_at",
        json_object_new_int64(item->updated_at > 0
                                  ? item->updated_at
                                  : (gint64)time(NULL)));

    const gchar *text = json_object_to_json_string(obj);
    g_key_file_set_string(storage->keyfile, FT_GROUP_HISTORY,
                          item->video_id, text);
    json_object_put(obj);
    return ft_storage_save(storage);
}

FtHistoryItem *
ft_storage_load_history_item(FtStorage *storage, const gchar *video_id)
{
    g_return_val_if_fail(storage && storage->keyfile && video_id, NULL);
    gchar *text = g_key_file_get_string(storage->keyfile, FT_GROUP_HISTORY,
                                        video_id, NULL);
    if (!text)
        return NULL;
    FtHistoryItem *item = history_item_from_json(text);
    g_free(text);
    return item;
}

static gint
history_item_cmp(gconstpointer a, gconstpointer b)
{
    const FtHistoryItem *ia = a;
    const FtHistoryItem *ib = b;
    if (ia->updated_at != ib->updated_at)
        return ia->updated_at > ib->updated_at ? -1 : 1;
    return g_strcmp0(ia->video_id, ib->video_id);
}

GList *
ft_storage_load_history(FtStorage *storage)
{
    g_return_val_if_fail(storage && storage->keyfile, NULL);

    gsize n_keys = 0;
    gchar **keys = g_key_file_get_keys(storage->keyfile, FT_GROUP_HISTORY,
                                       &n_keys, NULL);
    GList *list = NULL;
    for (gsize i = 0; i < n_keys; i++) {
        FtHistoryItem *item =
            ft_storage_load_history_item(storage, keys[i]);
        if (item)
            list = g_list_prepend(list, item);
    }
    g_strfreev(keys);
    return g_list_sort(list, history_item_cmp);
}

gboolean
ft_storage_remove_history(FtStorage *storage, const gchar *video_id)
{
    g_return_val_if_fail(storage && storage->keyfile && video_id, FALSE);

    if (!g_key_file_remove_key(storage->keyfile, FT_GROUP_HISTORY, video_id,
                               NULL))
        return FALSE;

    /* Do not leave an empty [History] group behind after the last removal. */
    gsize remaining = 0;
    gchar **keys = g_key_file_get_keys(storage->keyfile, FT_GROUP_HISTORY,
                                       &remaining, NULL);
    g_strfreev(keys);
    if (remaining == 0)
        g_key_file_remove_group(storage->keyfile, FT_GROUP_HISTORY, NULL);

    return ft_storage_save(storage);
}

gboolean
ft_storage_clear_history(FtStorage *storage)
{
    g_return_val_if_fail(storage && storage->keyfile, FALSE);
    g_key_file_remove_group(storage->keyfile, FT_GROUP_HISTORY, NULL);
    return ft_storage_save(storage);
}

static const gchar *
json_string_or_null(json_object *obj, const gchar *key)
{
    json_object *field = NULL;
    if (!obj || !json_object_is_type(obj, json_type_object))
        return NULL;
    if (!json_object_object_get_ex(obj, key, &field) || !field)
        return NULL;
    if (!json_object_is_type(field, json_type_string))
        return NULL;
    return json_object_get_string(field);
}

static json_object *
playlist_video_to_json(const FtVideo *v)
{
    json_object *item = json_object_new_object();
    json_object_object_add(item, "id", json_object_new_string(v->id ? v->id : ""));
    json_object_object_add(item, "title", json_object_new_string(v->title ? v->title : ""));
    json_object_object_add(item, "duration", json_object_new_string(v->duration ? v->duration : ""));
    json_object_object_add(item, "thumbnail", json_object_new_string(v->thumbnail ? v->thumbnail : ""));
    json_object_object_add(item, "channel_id", json_object_new_string(v->channel_id ? v->channel_id : ""));
    json_object_object_add(item, "channel_name", json_object_new_string(v->channel_name ? v->channel_name : ""));
    json_object_object_add(item, "description", json_object_new_string(v->description ? v->description : ""));
    json_object_object_add(item, "avatar_color", json_object_new_string(v->avatar_color ? v->avatar_color : ""));
    json_object_object_add(item, "initials", json_object_new_string(v->initials ? v->initials : ""));
    return item;
}

static FtVideo *
playlist_video_from_json(json_object *obj)
{
    if (!obj || !json_object_is_type(obj, json_type_object))
        return NULL;
    const gchar *id = json_string_or_null(obj, "id");
    if (!id || !*id)
        return NULL;

    FtVideo *v = ft_video_new();
    v->id = g_strdup(id);
    v->title = g_strdup(json_string_or_null(obj, "title"));
    v->duration = g_strdup(json_string_or_null(obj, "duration"));
    v->thumbnail = g_strdup(json_string_or_null(obj, "thumbnail"));
    v->channel_id = g_strdup(json_string_or_null(obj, "channel_id"));
    v->channel_name = g_strdup(json_string_or_null(obj, "channel_name"));
    v->description = g_strdup(json_string_or_null(obj, "description"));
    v->avatar_color = g_strdup(json_string_or_null(obj, "avatar_color"));
    v->initials = g_strdup(json_string_or_null(obj, "initials"));
    return v;
}

gboolean
ft_storage_save_playlist(FtStorage *storage, FtPlaylist *pl)
{
    g_return_val_if_fail(storage && storage->keyfile && pl, FALSE);
    if (!pl->id || !*pl->id)
        return FALSE;

    json_object *item = json_object_new_object();
    json_object_object_add(item, "id", json_object_new_string(pl->id));
    json_object_object_add(item, "title", json_object_new_string(pl->title ? pl->title : ""));
    json_object_object_add(item, "channel_id", json_object_new_string(pl->channel_id ? pl->channel_id : ""));
    json_object_object_add(item, "channel_name", json_object_new_string(pl->channel_name ? pl->channel_name : ""));
    json_object_object_add(item, "thumbnail", json_object_new_string(pl->thumbnail ? pl->thumbnail : ""));
    guint count = pl->video_count ? pl->video_count : g_list_length(pl->videos);
    json_object_object_add(item, "video_count", json_object_new_int((gint)count));

    json_object *videos = json_object_new_array();
    for (GList *l = pl->videos; l; l = l->next) {
        FtVideo *v = l->data;
        if (v)
            json_object_array_add(videos, playlist_video_to_json(v));
    }
    json_object_object_add(item, "videos", videos);

    const gchar *json_text = json_object_to_json_string(item);
    g_key_file_set_string(storage->keyfile, FT_GROUP_PLAYLISTS, pl->id, json_text);
    json_object_put(item);
    return ft_storage_save(storage);
}

gboolean
ft_storage_delete_playlist(FtStorage *storage, const gchar *playlist_id)
{
    g_return_val_if_fail(storage && storage->keyfile && playlist_id, FALSE);
    gboolean removed = g_key_file_remove_key(storage->keyfile,
                                             FT_GROUP_PLAYLISTS, playlist_id,
                                             NULL);
    if (!removed)
        return FALSE;
    return ft_storage_save(storage);
}

GList *
ft_storage_load_playlists(FtStorage *storage)
{
    g_return_val_if_fail(storage && storage->keyfile, NULL);

    GError *err = NULL;
    gsize n_keys = 0;
    gchar **keys = g_key_file_get_keys(storage->keyfile, FT_GROUP_PLAYLISTS,
                                       &n_keys, &err);
    if (err) {
        g_clear_error(&err);
        return NULL;
    }

    GList *list = NULL;
    for (gsize i = 0; i < n_keys; i++) {
        gchar *json_text = g_key_file_get_string(storage->keyfile,
                                                 FT_GROUP_PLAYLISTS, keys[i],
                                                 NULL);
        if (!json_text)
            continue;
        json_object *obj = json_tokener_parse(json_text);
        g_free(json_text);
        if (!obj || !json_object_is_type(obj, json_type_object)) {
            if (obj) json_object_put(obj);
            continue;
        }

        FtPlaylist *p = ft_playlist_new();
        const gchar *id = json_string_or_null(obj, "id");
        p->id = g_strdup((id && *id) ? id : keys[i]);
        p->title = g_strdup(json_string_or_null(obj, "title"));
        p->channel_id = g_strdup(json_string_or_null(obj, "channel_id"));
        p->channel_name = g_strdup(json_string_or_null(obj, "channel_name"));
        p->thumbnail = g_strdup(json_string_or_null(obj, "thumbnail"));

        json_object *fcount = NULL;
        if (json_object_object_get_ex(obj, "video_count", &fcount) &&
            fcount && json_object_is_type(fcount, json_type_int))
            p->video_count = (guint)json_object_get_int(fcount);

        json_object *videos = NULL;
        if (json_object_object_get_ex(obj, "videos", &videos) && videos &&
            json_object_is_type(videos, json_type_array)) {
            size_t n = json_object_array_length(videos);
            for (size_t j = 0; j < n; j++) {
                FtVideo *v = playlist_video_from_json(
                    json_object_array_get_idx(videos, j));
                if (v)
                    p->videos = g_list_append(p->videos, v);
            }
        }
        if (p->video_count == 0)
            p->video_count = g_list_length(p->videos);

        list = g_list_append(list, p);
        json_object_put(obj);
    }
    g_strfreev(keys);
    return list;
}

gboolean
ft_storage_load_last_route(FtStorage *storage, gchar **out_route)
{
    return ft_storage_load_setting(storage, "last_route", out_route);
}

gboolean
ft_storage_save_last_route(FtStorage *storage, const gchar *route)
{
    return ft_storage_save_setting(storage, "last_route", route);
}
