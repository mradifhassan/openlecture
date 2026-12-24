/*
 * Catalog data model helpers, subject classification, and the related-videos
 * engine.  The built-in catalog data lives in src/catalog_data/.
 */

#include <string.h>
#include <ctype.h>

#include "catalog.h"

FtVideo *
ft_video_new(void)
{
    return g_new0(FtVideo, 1);
}

/* Older generated catalogs stored literal CHANNEL_NAME / CHANNEL_ID tokens
 * instead of the real channel.  Treat those as missing so callers can inherit
 * metadata from a parent playlist or the first child video. */
gboolean
ft_channel_name_is_placeholder(const gchar *name)
{
    if (!name || !*name)
        return TRUE;
    return g_strcmp0(name, "CHANNEL_NAME") == 0 ||
           g_strcmp0(name, "CHANNEL NAME") == 0 ||
           g_strcmp0(name, "CHANNEL_ID") == 0 ||
           g_strcmp0(name, "YouTube Channel") == 0;
}

void
ft_video_free(FtVideo *v)
{
    if (!v) return;
    g_clear_pointer(&v->id, g_free);
    g_clear_pointer(&v->title, g_free);
    g_clear_pointer(&v->duration, g_free);
    g_clear_pointer(&v->thumbnail, g_free);
    g_clear_pointer(&v->channel_id, g_free);
    g_clear_pointer(&v->channel_name, g_free);
    g_clear_pointer(&v->description, g_free);
    g_clear_pointer(&v->avatar_color, g_free);
    g_clear_pointer(&v->initials, g_free);
    g_free(v);
}

FtVideo *
ft_video_copy(const FtVideo *src)
{
    if (!src) return NULL;
    FtVideo *c = g_new0(FtVideo, 1);
    c->id = g_strdup(src->id);
    c->title = g_strdup(src->title);
    c->duration = g_strdup(src->duration);
    c->thumbnail = g_strdup(src->thumbnail);
    c->channel_id = g_strdup(src->channel_id);
    c->channel_name = g_strdup(src->channel_name);
    c->description = g_strdup(src->description);
    c->avatar_color = g_strdup(src->avatar_color);
    c->initials = g_strdup(src->initials);
    return c;
}

FtPlaylist *
ft_playlist_new(void)
{
    return g_new0(FtPlaylist, 1);
}

FtPlaylist *
ft_playlist_copy(const FtPlaylist *src)
{
    if (!src) return NULL;
    FtPlaylist *p = g_new0(FtPlaylist, 1);
    p->id = g_strdup(src->id);
    p->title = g_strdup(src->title);
    p->thumbnail = g_strdup(src->thumbnail);
    p->channel_id = g_strdup(src->channel_id);
    p->channel_name = g_strdup(src->channel_name);
    p->video_count = src->video_count;
    for (GList *l = src->videos; l; l = l->next)
        p->videos = g_list_append(p->videos, ft_video_copy(l->data));
    return p;
}

void
ft_playlist_free(FtPlaylist *p)
{
    if (!p) return;
    g_clear_pointer(&p->id, g_free);
    g_clear_pointer(&p->title, g_free);
    g_clear_pointer(&p->thumbnail, g_free);
    g_clear_pointer(&p->channel_id, g_free);
    g_clear_pointer(&p->channel_name, g_free);
    g_list_free_full(p->videos, (GDestroyNotify)ft_video_free); /* owned copies */
    g_free(p);
}

FtCatalog *
ft_catalog_new(const gchar *channel_id)
{
    FtCatalog *c = g_new0(FtCatalog, 1);
    c->channel_id = g_strdup(channel_id);
    return c;
}

void
ft_catalog_free(FtCatalog *c)
{
    if (!c) return;
    g_clear_pointer(&c->channel_id, g_free);
    g_list_free_full(c->videos, (GDestroyNotify)ft_video_free);
    g_list_free_full(c->playlists, (GDestroyNotify)ft_playlist_free);
    g_free(c);
}

void
ft_channel_free(FtChannel *ch)
{
    if (!ch) return;
    g_clear_pointer(&ch->id, g_free);
    g_clear_pointer(&ch->url, g_free);
    g_clear_pointer(&ch->name, g_free);
    g_clear_pointer(&ch->handle, g_free);
    g_clear_pointer(&ch->avatar_color, g_free);
    g_clear_pointer(&ch->initials, g_free);
    g_clear_pointer(&ch->subscriber_count, g_free);
    g_clear_pointer(&ch->description, g_free);
    g_free(ch);
}

FtChannel *
ft_channel_copy(const FtChannel *src)
{
    if (!src) return NULL;
    FtChannel *c = g_new0(FtChannel, 1);
    c->id = g_strdup(src->id);
    c->url = g_strdup(src->url);
    c->name = g_strdup(src->name);
    c->handle = g_strdup(src->handle);
    c->avatar_color = g_strdup(src->avatar_color);
    c->initials = g_strdup(src->initials);
    c->subscriber_count = g_strdup(src->subscriber_count);
    c->description = g_strdup(src->description);
    return c;
}

FtCatalog *
ft_catalog_get_channel_by_id(GHashTable *catalog, const gchar *channel_id)
{
    if (!catalog || !channel_id) return NULL;
    return g_hash_table_lookup(catalog, channel_id);
}

gchar *
ft_format_duration(gint64 seconds)
{
    if (seconds < 0)
        seconds = 0;
    gint64 h = seconds / 3600;
    gint64 m = (seconds % 3600) / 60;
    gint64 s = seconds % 60;
    if (h > 0)
        return g_strdup_printf("%" G_GINT64_FORMAT ":%02" G_GINT64_FORMAT
                               ":%02" G_GINT64_FORMAT, h, m, s);
    return g_strdup_printf("%" G_GINT64_FORMAT ":%02" G_GINT64_FORMAT, m, s);
}

/* Maps a "Subject: ..." line to a feed category. */
const gchar *
ft_classify_subject(const gchar *description)
{
    if (!description) return "other";

    const gchar *marker = "Subject:";
    const gchar *p = strstr(description, marker);
    if (!p) return "other";

    p += strlen(marker);
    while (*p == ' ' || *p == '\t') p++;

    gchar subject[64] = {0};
    gint i = 0;
    while (*p && *p != '\n' && *p != '\r' && i < (gint)sizeof(subject) - 1) {
        if (g_ascii_isalpha(*p)) {
            subject[i++] = g_ascii_tolower(*p);
        } else if (i > 0) {
            break;
        } else {
            p++;
            continue;
        }
        p++;
    }
    subject[i] = '\0';

    if (g_strcmp0(subject, "physics") == 0 ||
        g_strcmp0(subject, "chemistry") == 0 ||
        g_strcmp0(subject, "biology") == 0)
        return "science";

    if (g_strstr_len(subject, -1, "math"))
        return "math";

    return "other";
}

FtRelatedEngine *
ft_related_engine_new(FtCatalog *catalog)
{
    FtRelatedEngine *eng = g_new0(FtRelatedEngine, 1);
    eng->channel_id = g_strdup(catalog->channel_id);
    eng->video_count = 0;
    eng->adjacency = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                           (GDestroyNotify)g_list_free);

    guint n = 0;
    for (GList *l = catalog->videos; l; l = l->next) n++;

    if (n == 0) return eng;

    gchar **ids = g_new0(gchar *, n);
    GHashTable *word_sets = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_hash_table_unref);
    GHashTable *postings = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_list_free);

    guint idx = 0;
    for (GList *l = catalog->videos; l; l = l->next) {
        FtVideo *v = l->data;
        ids[idx] = g_strdup(v->id);

        /* g_strdown() is deprecated in GLib. */
        gchar *raw = g_strdup_printf("%s %s",
                                     v->title ? v->title : "",
                                     v->description ? v->description : "");
        gchar *text = g_utf8_strdown(raw, -1);
        g_free(raw);

        GHashTable *words = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        gchar **tokens = g_strsplit(text, " \t\n.,!?;:\"'()[]{}", -1);
        for (gint t = 0; tokens[t]; t++) {
            gchar *w = tokens[t];
            glong len = strlen(w);
            if (len < 4) continue;
            gboolean ok = TRUE;
            for (glong k = 0; k < len; k++) {
                gunichar c = (gunichar)w[k];
                if (!g_unichar_isalpha(c)) { ok = FALSE; break; }
            }
            if (ok) g_hash_table_insert(words, g_strdup(w), GINT_TO_POINTER(1));
        }
        g_strfreev(tokens);
        g_free(text);

        g_hash_table_insert(word_sets, g_strdup(v->id), words);

        /* Postings: word -> list of video ids */
        GHashTableIter wsi;
        gpointer word, dummy;
        g_hash_table_iter_init(&wsi, words);
        while (g_hash_table_iter_next(&wsi, &word, &dummy)) {
            GList *lst = g_hash_table_lookup(postings, word);
            if (!lst) {
                lst = g_list_append(NULL, g_strdup(v->id));
                g_hash_table_insert(postings, g_strdup(word), lst);
            } else {
                gboolean found = FALSE;
                for (GList *e = lst; e; e = e->next) {
                    if (g_strcmp0(e->data, v->id) == 0) { found = TRUE; break; }
                }
                if (!found) lst = g_list_append(lst, g_strdup(v->id));
            }
        }

        idx++;
    }

    /* Edges join any two videos that share at least one word. */
    for (guint i = 0; i < n; i++) {
        GHashTable *words = g_hash_table_lookup(word_sets, ids[i]);
        GHashTable *marked = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        g_hash_table_insert(marked, g_strdup(ids[i]), GINT_TO_POINTER(1));

        GHashTableIter wsi;
        gpointer word, dummy;
        g_hash_table_iter_init(&wsi, words);
        while (g_hash_table_iter_next(&wsi, &word, &dummy)) {
            GList *lst = g_hash_table_lookup(postings, word);
            for (GList *e = lst; e; e = e->next) {
                g_hash_table_insert(marked, g_strdup(e->data), GINT_TO_POINTER(1));
            }
            if (g_hash_table_size(marked) == n) break;
        }

        /* Sorted so traversal order is deterministic. */
        GList *sorted = NULL;
        GHashTableIter msi;
        gpointer mid, mdummy;
        g_hash_table_iter_init(&msi, marked);
        while (g_hash_table_iter_next(&msi, &mid, &mdummy)) {
            if (g_strcmp0(mid, ids[i]) != 0)
                sorted = g_list_insert_sorted(sorted, g_strdup(mid), (GCompareFunc)g_strcmp0);
        }

        g_hash_table_insert(eng->adjacency, g_strdup(ids[i]), sorted);
        eng->video_count++;

        g_hash_table_unref(marked);
    }

    g_strfreev(ids);
    g_hash_table_unref(word_sets);
    g_hash_table_unref(postings);

    return eng;
}

void
ft_related_engine_free(FtRelatedEngine *engine)
{
    if (!engine) return;
    g_clear_pointer(&engine->channel_id, g_free);
    g_hash_table_unref(engine->adjacency);
    g_free(engine);
}

GList *
ft_related_engine_get_up_next(FtRelatedEngine *engine, const gchar *start_id, guint max_nodes)
{
    GList *result = NULL;
    if (!engine || !start_id) return NULL;

    GHashTable *visited = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_hash_table_insert(visited, g_strdup(start_id), GINT_TO_POINTER(1));

    GList *queue = g_list_append(NULL, g_strdup(start_id));

    while (queue && g_list_length(result) < max_nodes) {
        gchar *current = queue->data;
        queue = g_list_delete_link(queue, queue);

        if (g_strcmp0(current, start_id) != 0) {
            result = g_list_append(result, g_strdup(current));
        }

        GList *neighbors = g_hash_table_lookup(engine->adjacency, current);
        for (GList *e = neighbors; e; e = e->next) {
            if (!g_hash_table_contains(visited, e->data)) {
                g_hash_table_insert(visited, g_strdup(e->data), GINT_TO_POINTER(1));
                queue = g_list_append(queue, g_strdup(e->data));
            }
        }
    }

    g_hash_table_unref(visited);
    g_list_free_full(queue, g_free);
    return result;  /* list of gchar* video ids */
}
