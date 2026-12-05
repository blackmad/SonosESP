/**
 * Stream keys — framework-free (host-tested in test/test_stream_key)
 *
 * A key that is equal for a favourite's <res> and the URI the speaker reports
 * for the same station, so the player can find the favourite it came from.
 *
 *  - A plain stream: the speaker says x-rincon-mp3radio://http://host/path
 *    where the favourite says x-rincon-mp3radio://host/path, so the Sonos
 *    scheme, http(s)://, query and trailing slashes go: "host/path".
 *  - A music service's station (x-sonosapi-stream:r%3A407147?sid=268&flags=
 *    8292&sn=11): the speaker reports other flags and lower-case escapes
 *    (r%3a407147, flags=8232), so only the item id and the service count:
 *    "sid268:r%3a407147". The service is kept because ids are only unique
 *    within one ("jazz" on NTS is not "jazz" elsewhere).
 *
 * Lower-cased throughout.
 */
#pragma once

#include <stddef.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

namespace streamkey {

// Writes the key for `uri` into out (always NUL-terminated). Empty for
// nullptr or an empty URI.
inline void make(const char* uri, char* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!uri) return;
    while (*uri && isspace((unsigned char)*uri)) ++uri;
    size_t len = strlen(uri);
    while (len && isspace((unsigned char)uri[len - 1])) --len;
    size_t o = 0;
    auto put = [&](char c) { if (o + 1 < cap) out[o++] = (char)tolower((unsigned char)c); };

    if (strncasecmp(uri, "x-sonosapi-", 11) == 0) {
        const char* colon = (const char*)memchr(uri, ':', len);
        if (colon) {
            const char* end = uri + len;
            const char* q = (const char*)memchr(colon, '?', (size_t)(end - colon));
            const char* idEnd = q ? q : end;
            // sid=<digits> from the query, if any
            const char* sid = nullptr;
            for (const char* p = q; p && p + 4 <= end; ++p) {
                if ((p[0] == '?' || p[0] == '&') && strncasecmp(p + 1, "sid=", 4) == 0) { sid = p + 5; break; }
            }
            if (sid) {
                put('s'); put('i'); put('d');
                for (const char* p = sid; p < end && isdigit((unsigned char)*p); ++p) put(*p);
                put(':');
            }
            for (const char* p = colon + 1; p < idEnd; ++p) put(*p);
            out[o] = 0;
            return;
        }
    }

    const char* s = uri;
    const char* end = uri + len;
    // Sonos scheme ("x-rincon-mp3radio:"), then "//"
    if (strncasecmp(s, "x-", 2) == 0) {
        const char* colon = (const char*)memchr(s, ':', len);
        if (colon) {
            s = colon + 1;
            if (end - s >= 2 && s[0] == '/' && s[1] == '/') s += 2;
        }
    }
    if ((size_t)(end - s) >= 7 && strncasecmp(s, "http://", 7) == 0) s += 7;
    else if ((size_t)(end - s) >= 8 && strncasecmp(s, "https://", 8) == 0) s += 8;
    const char* q = (const char*)memchr(s, '?', (size_t)(end - s));
    if (q) end = q;
    while (end > s && end[-1] == '/') --end;
    for (const char* p = s; p < end; ++p) put(*p);
    out[o] = 0;
}

}  // namespace streamkey
