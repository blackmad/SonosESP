/**
 * Station sidebands — framework-free half (host-tested in test/test_station)
 *
 * Many stations put nothing useful in their stream, but publish what is on air
 * through a small JSON API. This header recognises those stations from the
 * stream URI and turns each API's reply into one StationNowPlaying. The network
 * half is src/station.cpp. NTS has its own module (nts.h): it also has a
 * tracklist, follow and bookmark.
 *
 * No show pictures: these stations serve them over HTTPS only, and the art task
 * fetches plain HTTP without following redirects, so one would replace a working
 * station logo with a placeholder.
 *
 * Uses ArduinoJson, which builds on the host, but no Arduino, FreeRTOS or LVGL.
 *
 * Adding a station: a Kind, a row in kStations, a filter and a parse function.
 */
#pragma once

#include <ArduinoJson.h>
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "nts_parse.h"     // foldForPanel, parseIsoUtc, daysFromCivil
#include "stream_key.h"

struct StationNowPlaying {
    char    station[24];       // "KEXP"; "" = nothing valid
    char    show[128];         // programme on air; "" if the station only names tracks
    char    tags[112];         // "Rock · Eclectic"
    char    description[400];
    char    showUrl[128];      // page for the QR code
    int64_t start, end;        // of the show, Unix seconds; 0 = unknown
    char    trackTitle[112];   // "" = nothing identified
    char    trackArtist[96];
    int64_t trackEnd;          // 0 = unknown
};

namespace station {

enum class Kind : uint8_t { WorldwideFm, Kexp, Nypr, RadioFrance };

struct Station {
    Kind        kind;
    const char* label;
    const char* url;           // the API, polled while the station plays
    const char* streams[2];    // "host/path" prefixes of the stream itself
    const char* serviceKey;    // streamkey, "%3a" as ":", of the music-service favourite (268 = myTuner, 585 = Radio France)
};

inline const Station kStations[] = {
    {Kind::WorldwideFm, "Worldwide FM", "https://www.worldwidefm.net/api/live/current",
     {"worldwide-fm.radiocult.fm", nullptr}, "sid268:r:445550"},
    {Kind::Kexp, "KEXP", "https://api.kexp.org/v2/plays/?limit=1",
     {"kexp.streamguys1.com", "kexp-mp3-128.streamguys1.com"}, "sid268:r:401040"},
    {Kind::Nypr, "WNYC", "https://api.wnyc.org/api/v1/whats_on/wnyc-fm939/",
     {"fm939.wnyc.org/wnycfm", nullptr}, "sid268:r:409342"},
    {Kind::Nypr, "WQXR", "https://api.wnyc.org/api/v1/whats_on/wqxr/",
     {"stream.wqxr.org/wqxr", nullptr}, "sid268:r:409345"},
    {Kind::RadioFrance, "FIP", "https://api.radiofrance.fr/livemeta/live/7/transistor_musical_player",
     {"icecast.radiofrance.fr/fip-", nullptr}, "sid585:station:fip"},
    {Kind::RadioFrance, "FIP Jazz", "https://api.radiofrance.fr/livemeta/live/65/transistor_musical_player",
     {"icecast.radiofrance.fr/fipjazz-", nullptr}, "sid585:station:fip_jazz"},
};

// KEXP names its show in a second call, made only when the play's show id changes.
#define STATION_KEXP_SHOW_URL "https://api.kexp.org/v2/shows/?limit=1"

// "host/path" of a stream URI, lower-case: every scheme ("x-rincon-mp3radio://",
// "aac://", "https://"), the port and the query removed.
inline void hostPath(const char* uri, char* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!uri) return;
    const char* s = uri;
    for (;;) {
        const char* p = s;
        while (isalnum((unsigned char)*p) || *p == '-' || *p == '+' || *p == '.') ++p;
        if (p == s || *p != ':') break;
        if (p[1] == '/' && p[2] == '/') s = p + 3;
        else if (strncasecmp(s, "x-", 2) == 0) s = p + 1;
        else break;                                   // "host:8000/..." is a port
    }
    size_t o = 0;
    bool in_host = true;
    for (const char* p = s; *p && *p != '?' && *p != '#' && o + 1 < cap; ++p) {
        if (in_host && *p == ':') { while (isdigit((unsigned char)p[1])) ++p; continue; }
        if (*p == '/') in_host = false;
        out[o++] = (char)tolower((unsigned char)*p);
    }
    out[o] = '\0';
}

inline const Station* find(const char* uri) {
    if (!uri || !*uri) return nullptr;
    char key[160];
    const bool service = strncasecmp(uri, "x-sonosapi-", 11) == 0;
    if (service) streamkey::make(uri, key, sizeof(key));
    else         hostPath(uri, key, sizeof(key));
    if (!key[0]) return nullptr;
    // The controller stores the media URI percent-decoded ("r:401040") and the
    // track URI as the speaker sent it ("r%3a401040"): compare one spelling.
    if (service) {
        char* w = key;
        for (const char* r = key; *r;) {
            if (strncmp(r, "%3a", 3) == 0) { *w++ = ':'; r += 3; }
            else *w++ = *r++;
        }
        *w = '\0';
    }
    for (const Station& s : kStations) {
        if (service) {
            if (strcmp(key, s.serviceKey) == 0) return &s;
            continue;
        }
        for (const char* pre : s.streams)
            if (pre && strncmp(key, pre, strlen(pre)) == 0) return &s;
    }
    return nullptr;
}

// What was started (media URI) first, then the stream it resolved to.
inline const Station* find(const char* mediaUri, const char* trackUri) {
    const Station* s = find(mediaUri);
    return s ? s : find(trackUri);
}

// "2026-12-18T18:00:00.000Z" or "...T09:59:48-08:00" -> Unix seconds, 0 if unparsable.
inline int64_t isoEpoch(const char* s) {
    if (!s || strlen(s) < 20) return 0;
    char base[21];
    memcpy(base, s, 19);
    base[19] = 'Z';
    base[20] = '\0';
    int64_t t = 0;
    if (!nts::parseIsoUtc(base, &t)) return 0;
    const char* z = s + 19;
    if (*z == '.') { ++z; while (isdigit((unsigned char)*z)) ++z; }
    if (*z == 'Z') return t;
    if (*z != '+' && *z != '-') return 0;
    int hh = 0, mm = 0;
    if (sscanf(z + 1, "%2d:%2d", &hh, &mm) != 2 && sscanf(z + 1, "%2d%2d", &hh, &mm) != 2) return 0;
    const int off = hh * 3600 + mm * 60;
    return *z == '-' ? t + off : t - off;
}

// Tags out, entities decoded, then folded to what the fonts draw.
inline void cleanText(const char* in, char* out, size_t cap) {
    if (!out || cap == 0) return;
    static char tmp[1024];     // polling task only
    size_t o = 0;
    for (const char* p = in ? in : ""; *p && o + 1 < sizeof(tmp);) {
        if (*p == '<' && (isalpha((unsigned char)p[1]) || p[1] == '/')) {
            const char* e = strchr(p, '>');
            if (e) { tmp[o++] = ' '; p = e + 1; continue; }
        }
        if (*p == '&') {
            static const struct { const char* name; char c; } kEnt[] = {
                {"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''},
                {"&#039;", '\''}, {"&#39;", '\''}, {"&nbsp;", ' '}, {"&rsquo;", '\''}, {"&lsquo;", '\''},
                {"&ldquo;", '"'}, {"&rdquo;", '"'}, {"&ndash;", '-'}, {"&mdash;", '-'},
            };
            bool hit = false;
            for (const auto& e : kEnt) {
                const size_t n = strlen(e.name);
                if (strncmp(p, e.name, n) == 0) { tmp[o++] = e.c; p += n; hit = true; break; }
            }
            if (hit) continue;
        }
        tmp[o++] = *p++;
    }
    tmp[o] = '\0';
    nts::foldForPanel(tmp, out, cap);
}

// A URL that does not fit is left out: cut short it would only open a 404.
inline void copyUrl(const char* in, char* out, size_t cap) {
    out[0] = '\0';
    if (in && strncmp(in, "http", 4) == 0 && strlen(in) < cap) strcpy(out, in);
}

// Append `v`, with `sep` between entries. False when it did not fit.
inline bool appendPart(char* buf, size_t cap, const char* sep, const char* v) {
    if (!v || !*v) return true;
    const size_t have = strlen(buf), s = have ? strlen(sep) : 0, n = strlen(v);
    if (have + s + n >= cap) return false;
    if (s) memcpy(buf + have, sep, s);
    memcpy(buf + have + s, v, n + 1);
    return true;
}

// ── Filters: only these fields are ever held in memory ──────────────────────

inline void filterFor(Kind k, JsonDocument& f) {
    switch (k) {
        case Kind::WorldwideFm:
            f["success"] = true;
            for (const char* key : {"showName", "description", "startTime", "endTime"})
                f["currentEvent"][key] = true;
            for (const char* key : {"name", "url", "endsAt"}) f["scheduleShow"][key] = true;
            break;
        case Kind::Kexp:
            for (const char* key : {"play_type", "song", "artist", "show"}) f["results"][0][key] = true;
            break;
        case Kind::Nypr: {
            for (const char* key : {"title", "description", "start_ts", "end_ts", "show_url", "url"})
                f["current_show"][key] = true;
            f["current_playlist_item"]["start_time_ts"] = true;
            JsonObject e = f["current_playlist_item"]["catalog_entry"].to<JsonObject>();
            e["title"] = true;
            e["length"] = true;
            e["composer"]["name"] = true;
            e["conductor"]["name"] = true;
            e["ensemble"]["name"] = true;
            e["soloists"][0]["musician"]["name"] = true;
            break;
        }
        case Kind::RadioFrance:
            for (const char* key : {"firstLinePath", "secondLine", "startTime", "endTime"}) f["now"][key] = true;
            break;
    }
}

inline void filterKexpShow(JsonDocument& f) {
    for (const char* key : {"program_name", "program_tags", "host_names", "tagline", "start_time"})
        f["results"][0][key] = true;
}

// ── Parsers: false when the reply is not what this API sends ────────────────

inline bool parseWorldwideFm(JsonVariantConst d, StationNowPlaying* o) {
    if (!d["currentEvent"].is<JsonObjectConst>() && !d["scheduleShow"].is<JsonObjectConst>())
        return d["success"] | true;                   // nothing scheduled: just the station
    JsonVariantConst ev = d["currentEvent"], sc = d["scheduleShow"];
    const char* title = sc["name"] | "";
    if (!*title) title = ev["showName"] | "";
    cleanText(title, o->show, sizeof(o->show));
    // A string, or now and then a rich-text document, which reads as "".
    cleanText(ev["description"] | "", o->description, sizeof(o->description));
    const char* page = sc["url"] | "";
    char full[256];
    if (*page == '/' && snprintf(full, sizeof(full), "https://www.worldwidefm.net%s", page) < (int)sizeof(full))
        copyUrl(full, o->showUrl, sizeof(o->showUrl));
    o->start = isoEpoch(ev["startTime"] | "");
    o->end = isoEpoch(ev["endTime"] | "");
    if (!o->end) o->end = isoEpoch(sc["endsAt"] | "");
    return true;
}

// The play on air. `showId` is the show it belongs to, 0 if not given.
inline bool parseKexpPlay(JsonVariantConst d, StationNowPlaying* o, long* showId) {
    JsonVariantConst p = d["results"][0];
    if (!p.is<JsonObjectConst>()) return false;
    *showId = p["show"] | 0L;
    if (strcmp(p["play_type"] | "", "trackplay") == 0) {   // "airbreak" is talk
        cleanText(p["song"] | "", o->trackTitle, sizeof(o->trackTitle));
        cleanText(p["artist"] | "", o->trackArtist, sizeof(o->trackArtist));
    }
    return true;
}

inline bool parseKexpShow(JsonVariantConst d, StationNowPlaying* o) {
    JsonVariantConst s = d["results"][0];
    if (!s.is<JsonObjectConst>()) return false;
    cleanText(s["program_name"] | "", o->show, sizeof(o->show));
    if (!o->show[0]) return false;

    char tags[sizeof(o->tags)] = "";
    char raw[160];
    snprintf(raw, sizeof(raw), "%s", s["program_tags"] | "");
    for (char* t = raw; t && *t;) {
        char* comma = strchr(t, ',');
        if (comma) *comma = '\0';
        while (*t == ' ') ++t;
        if (strcmp(t, o->show) != 0 && !appendPart(tags, sizeof(tags), " \xC2\xB7 ", t)) break;
        t = comma ? comma + 1 : nullptr;
    }
    nts::foldForPanel(tags, o->tags, sizeof(o->tags));

    char hosts[128] = "";
    for (JsonVariantConst h : s["host_names"].as<JsonArrayConst>())
        if (!appendPart(hosts, sizeof(hosts), ", ", h | "")) break;
    char desc[sizeof(o->description)];
    const char* tagline = s["tagline"] | "";
    snprintf(desc, sizeof(desc), "%s%s%s%s", hosts[0] ? "With " : "", hosts,
             (hosts[0] && *tagline) ? ". " : "", tagline);
    cleanText(desc, o->description, sizeof(o->description));

    o->start = isoEpoch(s["start_time"] | "");
    copyUrl("https://www.kexp.org/playlist/", o->showUrl, sizeof(o->showUrl));
    return true;
}

// `now` (Unix seconds, 0 = clock not set) drops a piece that is already over.
inline bool parseNypr(JsonVariantConst d, StationNowPlaying* o, int64_t now) {
    JsonVariantConst s = d["current_show"], item = d["current_playlist_item"];
    if (!s.is<JsonObjectConst>() && !item.is<JsonObjectConst>()) return false;
    cleanText(s["title"] | "", o->show, sizeof(o->show));
    cleanText(s["description"] | "", o->description, sizeof(o->description));
    const char* page = s["show_url"] | "";
    copyUrl(*page ? page : (s["url"] | ""), o->showUrl, sizeof(o->showUrl));
    o->start = (int64_t)(s["start_ts"] | 0.0);
    o->end = (int64_t)(s["end_ts"] | 0.0);

    JsonVariantConst e = item["catalog_entry"];
    const int64_t began = (int64_t)(item["start_time_ts"] | 0.0);
    const int64_t length = (int64_t)(e["length"] | 0.0);
    const int64_t ends = (began > 0 && length > 0) ? began + length : 0;
    if (ends && now && now >= ends) return true;
    cleanText(e["title"] | "", o->trackTitle, sizeof(o->trackTitle));
    if (!o->trackTitle[0]) return true;
    o->trackEnd = ends;
    // Composer, then who plays: "Rimsky-Korsakov, Jaap van Zweden, Royal ...".
    char who[sizeof(o->trackArtist)] = "";
    const char* composer = e["composer"]["name"] | "";
    bool room = appendPart(who, sizeof(who), ", ", composer);
    for (JsonVariantConst m : e["soloists"].as<JsonArrayConst>()) {
        const char* n = m["musician"]["name"] | "";
        if (room && strcmp(n, composer) != 0) room = appendPart(who, sizeof(who), ", ", n);
    }
    if (room) room = appendPart(who, sizeof(who), ", ", e["ensemble"]["name"] | "");
    if (room) appendPart(who, sizeof(who), ", ", e["conductor"]["name"] | "");
    nts::foldForPanel(who, o->trackArtist, sizeof(o->trackArtist));
    return true;
}

// secondLine is "Artist • Title" for a song (it has a start time), else the slogan.
inline bool parseRadioFrance(JsonVariantConst d, StationNowPlaying* o, int64_t now) {
    JsonVariantConst n = d["now"];
    if (!n.is<JsonObjectConst>()) return false;
    const int64_t start = n["startTime"] | (int64_t)0;
    const int64_t end = n["endTime"] | (int64_t)0;
    if (!start || (end && now && now >= end)) return true;
    const char* line = n["secondLine"] | "";
    const char* dot = strstr(line, " \xE2\x80\xA2 ");
    if (dot) {
        char artist[160];
        snprintf(artist, sizeof(artist), "%.*s", (int)(dot - line), line);
        cleanText(artist, o->trackArtist, sizeof(o->trackArtist));
        cleanText(dot + 5, o->trackTitle, sizeof(o->trackTitle));
    } else {
        cleanText(line, o->trackTitle, sizeof(o->trackTitle));
    }
    o->trackEnd = end;
    return true;
}

inline void clearShow(StationNowPlaying* o) {
    o->show[0] = o->tags[0] = o->description[0] = o->showUrl[0] = '\0';
    o->start = o->end = 0;
}

// Drop what is over by the clock, for when the next reply is late or failing.
// The slack covers schedules that run over and APIs that flip a little late.
inline void dropStale(StationNowPlaying* o, int64_t now) {
    if (!now) return;
    if (o->trackEnd && now > o->trackEnd + 90) {
        o->trackTitle[0] = o->trackArtist[0] = '\0';
        o->trackEnd = 0;
    }
    if (o->end && now > o->end + 600) clearShow(o);
}

// Seconds until the next look: just after the track or show is due to end,
// within [minS, maxS]. With no known end, or no clock, `defS`.
inline uint32_t nextPollS(const StationNowPlaying& s, int64_t now, uint32_t minS, uint32_t maxS, uint32_t defS) {
    if (now <= 0) return defS;
    int64_t at = s.trackTitle[0] ? s.trackEnd : 0;
    if (s.trackTitle[0] && !at) return defS;             // a track of unknown length
    if (!at || (s.end && s.end < at)) at = s.end;
    if (!at) return defS;
    const int64_t wait = at + 5 - now;
    if (wait < (int64_t)minS) return minS;
    return wait > (int64_t)maxS ? maxS : (uint32_t)wait;
}

}  // namespace station
