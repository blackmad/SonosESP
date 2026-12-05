/**
 * NTS Radio — framework-free helpers (host-tested in test/test_nts)
 *
 * Kept free of Arduino, FreeRTOS and LVGL so `pio test -e native` can cover
 * them, like battery.h and sleep_timer.h.
 */
#pragma once

#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

namespace nts {

// Case-insensitive substring search. Returns a pointer into `hay` or nullptr.
inline const char* findNoCase(const char* hay, const char* needle) {
    if (!hay || !needle || !*needle) return nullptr;
    const size_t n = strlen(needle);
    for (const char* p = hay; *p; ++p) {
        size_t i = 0;
        while (i < n && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) ++i;
        if (i == n) return p;
    }
    return nullptr;
}

// Channel from the stream URI. NTS serves channel 1 at .../stream and
// channel 2 at .../stream2 on stream-relay-geo.ntslive.net; Sonos may embed
// that URL raw or percent-encoded inside its own scheme, so only the host and
// the path tail are looked at.
inline int channelFromUri(const char* uri) {
    if (!uri) return 0;
    // NTS's own Sonos service ("NTS - Live on 1"): x-sonosapi-stream:nts1?sid=230...
    static const char* const kSvc[] = {"x-sonosapi-stream:nts", "x-sonosapi-radio:nts", "x-sonosapi-hls:nts"};
    for (const char* pre : kSvc) {
        const size_t n = strlen(pre);
        if (strncasecmp(uri, pre, n) == 0) {
            const char c = uri[n];
            if ((c == '1' || c == '2') && !isdigit((unsigned char)uri[n + 1])) return c - '0';
            return 0;
        }
    }
    // What the speaker resolves those to: .../radiomast.io/nts1 (or nts2).
    if (const char* rm = findNoCase(uri, "radiomast.io/nts")) {
        const char c = rm[16];
        if ((c == '1' || c == '2') && !isdigit((unsigned char)rm[17])) return c - '0';
        return 0;
    }
    const char* host = findNoCase(uri, "ntslive");
    if (!host) return 0;
    const char* s = findNoCase(host, "stream2");
    if (s) return 2;
    // "stream-relay-geo" contains "stream" too; look for the PATH segment.
    if (findNoCase(host, "/stream") || findNoCase(host, "%2fstream")) return 1;
    return 0;
}

// Channel from a station name: "NTS 1", "NTS Radio 2", "NTS Live 1",
// "NTS: Channel 2", "NTS1". "NTS" must be a whole word, and the digit must be
// the first one after it, within a short distance, and not part of a longer
// number ("NTS 12" is not channel 1).
inline int channelFromName(const char* name) {
    if (!name) return 0;
    for (const char* p = name; (p = findNoCase(p, "nts")) != nullptr; p += 3) {
        if (p != name && isalnum((unsigned char)p[-1])) continue;   // e.g. "events"
        const char* q = p + 3;
        if (isalpha((unsigned char)*q)) continue;                    // e.g. "ntsc"
        for (int i = 0; i < 16 && q[i]; ++i) {
            if (isdigit((unsigned char)q[i])) {
                if (isdigit((unsigned char)q[i + 1])) break;
                if (q[i] == '1') return 1;
                if (q[i] == '2') return 2;
                break;
            }
        }
    }
    return 0;
}

// The live tracklist's stream_id for a stream URI: "nts1", "nts2", or a
// mixtape's alias ("poolside"). Mixtapes play from
// stream-mixtape-geo.ntslive.net/mixtape<N>; N -> alias from
// https://www.nts.live/api/v2/mixtapes. nullptr when not NTS or unknown.
// NTS's own Sonos service names its mixtapes by genre
// (x-sonosapi-stream:jazz?sid=230 is Expansions) and plays them from
// radiomast.io/<uuid>, so the service item id is what identifies them.
inline const char* mixtapeFromServiceUri(const char* uri) {
    if (!uri || strncasecmp(uri, "x-sonosapi-", 11) != 0) return nullptr;
    const char* id = strchr(uri, ':');
    const char* q = id ? strchr(id, '?') : nullptr;
    const char* sid = q ? findNoCase(q, "sid=230") : nullptr;
    if (!sid) return nullptr;
    if (isdigit((unsigned char)sid[7])) return nullptr;          // sid=2301
    if (sid[-1] != '?' && sid[-1] != '&') return nullptr;
    ++id;
    const size_t n = (size_t)(q - id);
    static const struct { const char* svc; const char* alias; } kSvc[] = {
        {"poolside", "poolside"}, {"ambient", "slow-focus"}, {"hip-hop", "100-percent-hip-hop"},
        {"folk", "memory-lane"}, {"dance", "4-to-the-floor"}, {"reggae", "island-time"},
        {"postpunk", "the-tube"}, {"classical", "sheet-music"}, {"soul", "feelings"},
        {"jazz", "expansions"}, {"trap", "rap-house"}, {"labyrinth", "labyrinth"},
        {"sweat", "sweat"}, {"otaku", "otaku"}, {"metal", "the-pit"},
        {"fieldrecordings", "field-recordings"},
    };
    for (const auto& e : kSvc)
        if (strlen(e.svc) == n && strncasecmp(id, e.svc, n) == 0) return e.alias;
    return nullptr;
}

inline const char* streamIdFromUri(const char* uri) {
    const int c = channelFromUri(uri);
    if (c == 1) return "nts1";
    if (c == 2) return "nts2";
    if (const char* alias = mixtapeFromServiceUri(uri)) return alias;
    const char* h = uri ? findNoCase(uri, "ntslive") : nullptr;
    const char* m = h ? findNoCase(h, "mixtape") : nullptr;
    if (!m) return nullptr;
    m += 7;
    int n = 0;
    bool digits = false;
    while (isdigit((unsigned char)*m)) { n = n * 10 + (*m - '0'); ++m; digits = true; }
    if (!digits) n = 1;   // plain ".../mixtape" is Slow Focus
    static const struct { int n; const char* alias; } kMix[] = {
        {1, "slow-focus"}, {2, "100-percent-hip-hop"}, {3, "expansions"}, {4, "poolside"},
        {5, "4-to-the-floor"}, {6, "memory-lane"}, {21, "island-time"}, {22, "rap-house"},
        {23, "field-recordings"}, {24, "sweat"}, {26, "the-tube"}, {27, "feelings"},
        {31, "labyrinth"}, {34, "the-pit"}, {35, "sheet-music"}, {36, "otaku"},
    };
    for (const auto& e : kMix) if (e.n == n) return e.alias;
    return nullptr;
}

// Either source; the URI is the stronger signal so it wins.
inline int detectChannel(const char* uri, const char* stationName, const char* trackTitle) {
    int c = channelFromUri(uri);
    if (c) return c;
    c = channelFromName(stationName);
    if (c) return c;
    return channelFromName(trackTitle);
}

// Days since 1970-01-01 for a proleptic Gregorian date (Howard Hinnant).
inline int64_t daysFromCivil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

// "2026-11-29T22:00:00Z" -> Unix seconds. Only the UTC 'Z' form, which is what
// the NTS API returns. False on anything else.
inline bool parseIsoUtc(const char* s, int64_t* out) {
    if (!s || strlen(s) < 20 || !out) return false;
    auto num = [&](int at, int len, int* v) {
        int r = 0;
        for (int i = 0; i < len; ++i) {
            if (!isdigit((unsigned char)s[at + i])) return false;
            r = r * 10 + (s[at + i] - '0');
        }
        *v = r;
        return true;
    };
    int Y, M, D, h, m, sec;
    if (!num(0, 4, &Y) || s[4] != '-' || !num(5, 2, &M) || s[7] != '-' || !num(8, 2, &D) ||
        s[10] != 'T' || !num(11, 2, &h) || s[13] != ':' || !num(14, 2, &m) || s[16] != ':' ||
        !num(17, 2, &sec) || s[19] != 'Z')
        return false;
    if (M < 1 || M > 12 || D < 1 || D > 31 || h > 23 || m > 59 || sec > 60) return false;
    *out = daysFromCivil(Y, (unsigned)M, (unsigned)D) * 86400 + h * 3600 + m * 60 + sec;
    return true;
}

// Fold UTF-8 text to what the panel fonts can draw: ASCII, U+00A0-U+017F, plus
// typographic punctuation mapped to ASCII (’ “ ” – — …). Anything else (CJK,
// emoji) is dropped rather than rendered as tofu boxes, along with brackets it
// leaves empty, and runs of whitespace collapse to one space.
inline void foldForPanel(const char* in, char* out, size_t outSize) {
    if (!out || outSize == 0) return;
    size_t o = 0;
    auto put = [&](const char* bytes, size_t len) {
        if (o + len >= outSize) return;
        if (len == 1 && bytes[0] == ' ' && (o == 0 || out[o - 1] == ' ')) return;
        if (len == 1 && bytes[0] == ')' && o > 0 && out[o - 1] == '(') {   // "()" -> ""
            --o;
            while (o > 0 && out[o - 1] == ' ') --o;
            return;
        }
        memcpy(out + o, bytes, len);
        o += len;
    };
    const unsigned char* p = (const unsigned char*)(in ? in : "");
    while (*p) {
        uint32_t cp; size_t len;
        if (*p < 0x80)                { cp = *p; len = 1; }
        else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; len = 2; }
        else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; len = 3; }
        else if ((*p & 0xF8) == 0xF0) { cp = *p & 0x07; len = 4; }
        else { ++p; continue; }                                   // stray byte
        bool bad = false;
        for (size_t i = 1; i < len; ++i) {
            if ((p[i] & 0xC0) != 0x80) { bad = true; break; }
            cp = (cp << 6) | (p[i] & 0x3F);
        }
        if (bad) { ++p; continue; }
        if (cp == '\n' || cp == '\r' || cp == '\t') put(" ", 1);
        else if (cp >= 0x20 && cp <= 0x7E) put((const char*)p, 1);
        else if (cp >= 0xA0 && cp <= 0x17F) put((const char*)p, len);
        else if (cp == 0x2018 || cp == 0x2019) put("'", 1);
        else if (cp == 0x201C || cp == 0x201D) put("\"", 1);
        else if (cp >= 0x2010 && cp <= 0x2015) put("-", 1);
        else if (cp == 0x2026) put("...", 3);
        p += len;
    }
    while (o > 0 && out[o - 1] == ' ') --o;
    out[o] = '\0';
}

}  // namespace nts
