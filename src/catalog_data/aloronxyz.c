/*
 * AloronXYZ School - built-in catalog seed.
 *
 * The channel is registered with an empty video list.  Add FT_SEED_VIDEO
 * entries to a videos[] array and point .videos/.video_count at it when the
 * channel has content.  See src/catalog_data/README.md for the data format.
 */

#include "catalog_data.h"

const FtChannelSeed ft_channel_seed_aloronxyz = {
    .id = "UCrLLa80rRvjtJT-mplbm7Wg",
    .url = "https://www.youtube.com/channel/UCrLLa80rRvjtJT-mplbm7Wg",
    .name = "AloronXYZ school-Mottasin Pahlovi",
    .handle = "@mottasinpahlovi",
    .avatar_color = "bg-amber-600",
    .initials = "AS",
    .subscriber_count = "",
    .description = "Chemistry, biology, and mathematics lessons for SSC and HSC students.",

    .video_channel_name = "AloronXYZ school-Mottasin Pahlovi",
    .video_avatar_color = "bg-amber-600",
    .video_initials = "AS",

    .videos = NULL,
    .video_count = 0,
    .playlists = NULL,
    .playlist_count = 0,
};
