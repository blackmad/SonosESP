#pragma once
/**
 * Sonos Favorites bundled into the firmware at build time.
 *
 * src/generated/fav_bundle.cpp is written before every build by
 * scripts/fav_bundle_prebuild.py (gitignored: it holds the household's
 * favourites). Empty on CI and when no speaker was reachable.
 *
 * Tiles are FAV_BUNDLE_TILE square, RGB565 little-endian - exactly the pixels
 * of a /fav/<key>.565 file without its header - keyed by the URL the panel
 * would fetch (favFetchUrl()). FAV_BUNDLE_DIDL is the Browse("FV:2") result,
 * shown on a first boot before the speaker has been asked.
 */
#include <stdint.h>

struct FavBundleTile {
    const char*    url;
    const uint8_t* px;
};

extern const int           FAV_BUNDLE_TILE;
extern const int           FAV_BUNDLE_COUNT;
extern const FavBundleTile FAV_BUNDLE_TILES[];
extern const char          FAV_BUNDLE_DIDL[];
