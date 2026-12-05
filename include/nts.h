/**
 * NTS Radio now-playing
 *
 * When the speaker is tuned to NTS 1 or NTS 2, the stream metadata Sonos
 * reports is just the station. NTS publishes what is actually on air through
 * its (unofficial, unauthenticated) web API at https://www.nts.live/api/v2/live:
 * the episode title, where it broadcasts from, its genre/mood tags, the
 * episode description, the time slot and the artwork. The API has no separate
 * DJ field: hosts and guests are part of the title ("Show w/ Someone"). This module
 * fetches that and hands it to the radio UI and the album-art request.
 *
 * Detection is in include/nts_parse.h (host-tested): the stream URI
 * (stream-relay-geo.ntslive.net/stream[2]) or a station name like "NTS 1".
 *
 * Threading: ntsPollStep() runs on the Sonos polling task, the only writer.
 * ntsSnapshot() may be called from any task; it copies under a spinlock.
 */
#pragma once

#include <Arduino.h>
#include <stdint.h>

struct NtsNowPlaying {
    uint8_t  channel;          // 1 or 2; 0 = nothing valid
    char     title[128];       // episode: "NTS Guide to: Biwa", "Moxie w/ Guest"
    char     location[48];     // "London"
    char     tags[112];        // genres then moods: "No Talkin · Audio Research"
    char     description[400]; // the episode blurb, folded to renderable text
    char     slot[24];         // local time slot: "21:00-22:00"
    char     artUrl[200];      // 400x400 episode picture
    char     showUrl[128];     // https://www.nts.live/shows/<show>  (short: on-screen QR)
    char     episodeUrl[224];  // .../shows/<show>/episodes/<episode> (popup QR)
    char     showAlias[64];    // URL slugs, for follow / bookmark
    char     episodeAlias[128];
};

// Follow (the show) and bookmark (this episode) on the signed-in NTS account:
// documents in its "favourites" collection, as nts.live writes them.
struct NtsSaved {
    char     show[64];         // show these flags are for; "" = not known yet
    char     episode[128];
    bool     followed;
    bool     bookmarked;
    bool     busy;             // a change is on its way
};
bool ntsSavedSnapshot(NtsSaved* out);       // false if not known for the show on air
void ntsRequestFollowToggle(void);          // UI task; done on the polling task
void ntsRequestBookmarkToggle(void);

// Polling task, once per cycle with the transport's media URI (what was
// started: "x-sonosapi-stream:jazz?sid=230" for NTS's own service), its track
// URI (the stream that resolved to: ".../radiomast.io/<uuid>", or NTS's own
// host through TuneIn), the station name and dc:title. Cheap unless a fetch
// is due. Returns true if it used the network (so the caller can give the
// link the usual breather).
bool ntsPollStep(bool isRadio, const String& mediaUri, const String& uri,
                 const String& stationName, const String& trackTitle);

// The track on air, from NTS's live tracklist (needs the account token from
// scripts/nts_login.py, embedded at build time). Channels 1/2 and mixtapes.
struct NtsTrack {
    char     stream[24];       // "nts1", "nts2", "poolside"
    char     artists[96];      // "Ronnie Lane & Slim Chance"
    char     title[112];       // "Anymore for anymore"
    int64_t  start;            // Unix seconds
};
bool ntsTrackSnapshot(NtsTrack* out);   // false when nothing identified

// Copy the current show. Returns false (and leaves *out zeroed) if there is
// none — not NTS, or not fetched yet.
bool ntsSnapshot(NtsNowPlaying* out);
