/*
 * Stream format parsing shared by the desktop app and the Android port.
 *
 * YouTube metadata arrives in three shapes depending on where it came from:
 * yt-dlp uses vcodec/acodec/ext, Invidious uses type/videoOnly, and InnerTube
 * uses mimeType/qualityLabel.  Everything funnels into one small quality
 * ladder so the player only has to deal with FtStreamQualitySet.
 */

#include <string.h>

#include "stream_formats.h"

static const gint quality_heights[FT_STREAM_QUALITY_COUNT] = {
    1080, 720, 480, 360
};

static gboolean
url_is_http(const gchar *url)
{
    return url &&
           (g_str_has_prefix(url, "http://") ||
            g_str_has_prefix(url, "https://"));
}

static gint
json_int_member(json_object *obj, const gchar *key, gint fallback)
{
    json_object *v = NULL;
    if (!json_object_object_get_ex(obj, key, &v))
        return fallback;
    return json_object_get_int(v);
}

static const gchar *
json_string_member(json_object *obj, const gchar *key)
{
    json_object *v = NULL;
    if (!json_object_object_get_ex(obj, key, &v))
        return NULL;
    return json_object_get_string(v);
}

static gint
audio_bitrate(json_object *fmt)
{
    gint abr = json_int_member(fmt, "abr", 0);
    if (abr > 0)
        return abr;
    return json_int_member(fmt, "bitrate", 0);
}

static gint
quality_slot_for_height(gint height)
{
    for (guint i = 0; i < G_N_ELEMENTS(quality_heights); i++)
        if (height >= quality_heights[i] - 8 &&
            height <= quality_heights[i] + 8)
            return (gint)i;
    return -1;
}

static gint
format_height(json_object *fmt)
{
    gint h = json_int_member(fmt, "height", 0);
    if (h > 0)
        return h;

    /* Some Invidious instances only expose human-readable fields. */
    const gchar *res = json_string_member(fmt, "resolution");
    if (res) {
        const gchar *x = strchr(res, 'x');
        if (x && x[1])
            return (gint)g_ascii_strtoll(x + 1, NULL, 10);
    }
    const gchar *ql = json_string_member(fmt, "qualityLabel");
    if (ql && g_ascii_isdigit(*ql))
        return (gint)g_ascii_strtoll(ql, NULL, 10);
    return 0;
}

/* Returns FALSE when the entry carries no codec information at all, which is
 * how malformed or storyboard-only entries are skipped. */
static gboolean
format_has(json_object *fmt, gboolean *has_video, gboolean *has_audio)
{
    json_object *vc = NULL, *ac = NULL, *type = NULL, *mime = NULL;
    json_object *video_only = NULL;
    gboolean v = FALSE, a = FALSE;

    /* Query both keys independently: json-c short-circuits an ||, which would
     * leave ac NULL and misclassify every video-only yt-dlp format as muxed.
     * Missing keys mean "no stream of that kind", matching yt-dlp's "none"
     * marker. */
    gboolean has_vcodec = json_object_object_get_ex(fmt, "vcodec", &vc);
    gboolean has_acodec = json_object_object_get_ex(fmt, "acodec", &ac);

    if (has_vcodec || has_acodec) {
        const gchar *vs = has_vcodec ? json_object_get_string(vc) : NULL;
        const gchar *as = has_acodec ? json_object_get_string(ac) : NULL;
        v = has_vcodec && vs && g_strcmp0(vs, "none") != 0;
        a = has_acodec && as && g_strcmp0(as, "none") != 0;
    } else if (json_object_object_get_ex(fmt, "type", &type)) {
        const gchar *t = json_object_get_string(type);
        v = t && g_str_has_prefix(t, "video/");
        a = t && (strstr(t, "audio/") || strstr(t, "mp4a") ||
                  strstr(t, "opus") || strstr(t, "vorbis"));
        if (json_object_object_get_ex(fmt, "videoOnly", &video_only) &&
            json_object_get_boolean(video_only))
            a = FALSE;
    } else if (json_object_object_get_ex(fmt, "mimeType", &mime)) {
        const gchar *m = json_object_get_string(mime);
        v = m && g_str_has_prefix(m, "video/");
        a = m && g_str_has_prefix(m, "audio/");
    } else {
        return FALSE;
    }

    if (has_video) *has_video = v;
    if (has_audio) *has_audio = a;
    return v || a;
}

enum { PICK_MUXED, PICK_VIDEO, PICK_ANY };

static const gchar *
pick_from_array(json_object *arr, int mode)
{
    if (!arr || !json_object_is_type(arr, json_type_array))
        return NULL;

    size_t n = json_object_array_length(arr);
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < n; i++) {
            json_object *fmt = json_object_array_get_idx(arr, i);
            if (!json_object_is_type(fmt, json_type_object))
                continue;

            json_object *url = NULL;
            if (!json_object_object_get_ex(fmt, "url", &url))
                continue;
            const gchar *u = json_object_get_string(url);
            if (!url_is_http(u))
                continue;

            gboolean hv = FALSE, ha = FALSE;
            if (!format_has(fmt, &hv, &ha))
                continue;

            if (mode == PICK_MUXED && !(hv && ha))
                continue;
            if (mode == PICK_VIDEO && !hv)
                continue;

            /* Pass 0 prefers https; pass 1 also allows plain http.  Both
             * reject non-HTTP schemes (e.g. chrome-extension:// pairs) that
             * FFmpeg cannot open. */
            if (pass == 0 && !g_str_has_prefix(u, "https://"))
                continue;
            return u;
        }
    }
    return NULL;
}

/* InnerTube nests the arrays inside streamingData. */
static json_object *
streaming_data(json_object *result)
{
    json_object *sd = NULL;
    if (json_object_object_get_ex(result, "streamingData", &sd) &&
        json_object_is_type(sd, json_type_object))
        return sd;
    return result;
}

const gchar *
ft_api_find_stream_url(json_object *result)
{
    if (!result || !json_object_is_type(result, json_type_object))
        return NULL;

    json_object *arr = NULL;
    const gchar *u = NULL;
    json_object *src = streaming_data(result);

    if (json_object_object_get_ex(src, "formatStreams", &arr) &&
        (u = pick_from_array(arr, PICK_MUXED)))
        return u;

    if (json_object_object_get_ex(src, "formats", &arr) &&
        (u = pick_from_array(arr, PICK_MUXED)))
        return u;

    if (json_object_object_get_ex(src, "adaptiveFormats", &arr) &&
        (u = pick_from_array(arr, PICK_VIDEO)))
        return u;

    if (json_object_object_get_ex(src, "formats", &arr) &&
        (u = pick_from_array(arr, PICK_ANY)))
        return u;

    json_object *url = NULL;
    if (json_object_object_get_ex(result, "url", &url)) {
        const gchar *u = json_object_get_string(url);
        if (url_is_http(u))
            return u;
    }

    return NULL;
}

typedef struct {
    gchar *url;
    gint score;
} UrlCandidate;

static void
candidate_offer(UrlCandidate *c, const gchar *url, gint score)
{
    if (!url_is_http(url))
        return;
    if (c->url && c->score >= score)
        return;
    g_free(c->url);
    c->url = g_strdup(url);
    c->score = score;
}

/* YouTube generates AI-dubbed tracks that otherwise tie with or beat the
 * original when only codec and bitrate are compared.  Prefer an explicit
 * "original"/"default" note and Bangla, and sink dubbed tracks. */
static gint
audio_track_bonus(json_object *fmt)
{
    const gchar *lang = json_string_member(fmt, "language");
    const gchar *note = json_string_member(fmt, "format_note");
    gint bonus = 0;

    if (lang && *lang) {
        gchar *lower = g_ascii_strdown(lang, -1);
        if (g_str_has_prefix(lower, "bn"))
            bonus += 20000;
        g_free(lower);
    }

    if (note && *note) {
        gchar *lower = g_ascii_strdown(note, -1);
        if (strstr(lower, "dubbed") || strstr(lower, "auto-dub"))
            bonus -= 200000;
        if (strstr(lower, "original"))
            bonus += 100000;
        if (strstr(lower, "default"))
            bonus += 50000;
        g_free(lower);
    }

    /* InnerTube exposes the same information as a nested audioTrack object. */
    json_object *track = NULL;
    if (json_object_object_get_ex(fmt, "audioTrack", &track) &&
        json_object_is_type(track, json_type_object)) {
        const gchar *kind = json_string_member(track, "audioTrackType");
        const gchar *name = json_string_member(track, "displayName");
        if (kind && g_strcmp0(kind, "DUBBED") == 0)
            bonus -= 200000;
        if (name && *name) {
            gchar *lower = g_ascii_strdown(name, -1);
            if (strstr(lower, "dubbed") || strstr(lower, "auto-dub"))
                bonus -= 200000;
            if (strstr(lower, "original") || strstr(lower, "default"))
                bonus += 50000;
            g_free(lower);
        }
        json_object *flag = NULL;
        if (json_object_object_get_ex(track, "isAutoDubbed", &flag) &&
            json_object_get_boolean(flag))
            bonus -= 200000;
        if (json_object_object_get_ex(track, "audioIsDefault", &flag) &&
            json_object_get_boolean(flag))
            bonus += 50000;
    }

    return bonus;
}

/* Feeds one yt-dlp "formats", Invidious "adaptiveFormats" or InnerTube
 * "streamingData" array into the ladder accumulators. */
static void
parse_format_array(UrlCandidate adaptive[FT_STREAM_QUALITY_COUNT],
                   UrlCandidate muxed[FT_STREAM_QUALITY_COUNT],
                   UrlCandidate *audio,
                   json_object *arr)
{
    if (!arr || !json_object_is_type(arr, json_type_array))
        return;

    size_t n = json_object_array_length(arr);
    for (size_t i = 0; i < n; i++) {
        json_object *fmt = json_object_array_get_idx(arr, i);
        if (!json_object_is_type(fmt, json_type_object))
            continue;

        const gchar *url = json_string_member(fmt, "url");
        if (!url_is_http(url))
            continue;

        gboolean has_video = FALSE, has_audio = FALSE;
        if (!format_has(fmt, &has_video, &has_audio))
            continue;

        const gchar *vcodec = json_string_member(fmt, "vcodec");
        const gchar *acodec = json_string_member(fmt, "acodec");
        const gchar *mime = json_string_member(fmt, "mimeType");
        const gchar *type = json_string_member(fmt, "type");
        const gchar *ext = json_string_member(fmt, "ext");
        const gchar *protocol = json_string_member(fmt, "protocol");

        /* Codec text is spread over three different fields depending on the
         * source; use whichever one this entry provides. */
        const gchar *vtext = vcodec ? vcodec : (mime ? mime : type);
        const gchar *atext = acodec ? acodec : (mime ? mime : type);

        gint vscore = 0, ascore = 0;

        if (has_video) {
            vscore = 100;
            if (vtext && (strstr(vtext, "avc1") || strstr(vtext, "h264") ||
                          strstr(vtext, "avc3")))
                vscore += 500;
            else if (vtext && (strstr(vtext, "vp9") ||
                               strstr(vtext, "vp09")))
                vscore += 200;
            /* Last resort only: AV1 is too slow without hardware decode. */
            if (vtext && strstr(vtext, "av01"))
                vscore -= 100000;
            if (ext && g_strcmp0(ext, "mp4") == 0)
                vscore += 50;
            if (!ext && mime && strstr(mime, "video/mp4"))
                vscore += 50;
            if (type && strstr(type, "mp4"))
                vscore += 50;
            if (protocol && strstr(protocol, "m3u8"))
                vscore -= 200;
            vscore += json_int_member(fmt, "fps", 0);
        }
        if (has_audio) {
            ascore = 100;
            if (atext && strstr(atext, "mp4a"))
                ascore += 500;
            if (ext && g_strcmp0(ext, "m4a") == 0)
                ascore += 50;
            if (!ext && mime && strstr(mime, "audio/mp4"))
                ascore += 50;
            if (type && strstr(type, "mp4"))
                ascore += 50;
            /* Count the effective bitrate exactly once (abr for yt-dlp /
             * Invidious, bitrate as a fallback). */
            ascore += audio_bitrate(fmt) * 10;
        }

        if (has_video && !has_audio) {
            gint slot = quality_slot_for_height(format_height(fmt));
            if (slot >= 0)
                candidate_offer(&adaptive[slot], url, vscore);
        } else if (!has_video && has_audio) {
            candidate_offer(audio, url, ascore + audio_track_bonus(fmt));
        } else if (has_video && has_audio) {
            gint slot = quality_slot_for_height(format_height(fmt));
            if (slot >= 0) {
                vscore += json_int_member(fmt, "tbr", 0);
                candidate_offer(&muxed[slot], url, vscore);
            }
        }
    }
}

FtStreamQualitySet *
ft_api_parse_stream_qualities(json_object *result)
{
    if (!result || !json_object_is_type(result, json_type_object))
        return NULL;

    UrlCandidate adaptive[FT_STREAM_QUALITY_COUNT] = { { 0 } };
    UrlCandidate muxed[FT_STREAM_QUALITY_COUNT] = { { 0 } };
    UrlCandidate audio = { 0 };
    json_object *arr = NULL;
    json_object *src = streaming_data(result);

    if (json_object_object_get_ex(src, "formats", &arr))
        parse_format_array(adaptive, muxed, &audio, arr);
    if (json_object_object_get_ex(src, "adaptiveFormats", &arr))
        parse_format_array(adaptive, muxed, &audio, arr);
    if (json_object_object_get_ex(src, "formatStreams", &arr))
        parse_format_array(adaptive, muxed, &audio, arr);

    FtStreamQualitySet *set = g_new0(FtStreamQualitySet, 1);
    set->audio_url = audio.url;      /* transfer */
    audio.url = NULL;
    gboolean any = FALSE;

    for (guint i = 0; i < FT_STREAM_QUALITY_COUNT; i++) {
        FtStreamQuality *q = &set->qualities[i];
        q->height = quality_heights[i];

        if (adaptive[i].url && set->audio_url) {
            /* Preferred: adaptive video + shared audio-only track. */
            q->video_url = adaptive[i].url;
            adaptive[i].url = NULL;
            q->audio_url = g_strdup(set->audio_url);
            q->muxed = FALSE;
        } else if (muxed[i].url) {
            /* No separate audio (e.g. android client): use the muxed file. */
            q->video_url = muxed[i].url;
            muxed[i].url = NULL;
            q->muxed = TRUE;
        } else if (adaptive[i].url) {
            /* Rare: video-only ladder but no audio format at all. */
            q->video_url = adaptive[i].url;
            adaptive[i].url = NULL;
            q->muxed = FALSE;
        }
        q->available = q->video_url != NULL;
        if (q->available)
            any = TRUE;
    }

    for (guint i = 0; i < FT_STREAM_QUALITY_COUNT; i++) {
        g_free(adaptive[i].url);
        g_free(muxed[i].url);
    }

    if (!any) {
        ft_stream_quality_set_free(set);
        return NULL;
    }
    return set;
}

void
ft_stream_quality_set_free(FtStreamQualitySet *set)
{
    if (!set)
        return;
    g_free(set->audio_url);
    for (guint i = 0; i < FT_STREAM_QUALITY_COUNT; i++) {
        g_free(set->qualities[i].video_url);
        g_free(set->qualities[i].audio_url);
    }
    g_free(set);
}

const FtStreamQuality *
ft_stream_quality_set_find(const FtStreamQualitySet *set, gint height)
{
    if (!set)
        return NULL;
    for (guint i = 0; i < FT_STREAM_QUALITY_COUNT; i++)
        if (set->qualities[i].available &&
            set->qualities[i].height == height)
            return &set->qualities[i];
    return NULL;
}

const FtStreamQuality *
ft_stream_quality_set_default(const FtStreamQualitySet *set)
{
    if (!set)
        return NULL;
    for (guint i = 0; i < FT_STREAM_QUALITY_COUNT; i++)
        if (set->qualities[i].available)
            return &set->qualities[i];
    return NULL;
}
