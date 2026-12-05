/**
 * NTS Radio now-playing — see include/nts.h.
 *
 * Network posture is the same as every other HTTPS path in this firmware
 * (lyrics, weather, analytics): a non-blocking "would we have to wait?" check
 * first, then sdioPreWait() and network_mutex, a DMA floor before any TLS
 * allocation, and both drain timestamps stamped afterwards.
 *
 * The response is ~23KB covering both channels with a lot we do not want, so it
 * is parsed straight off the socket through an ArduinoJson filter: the document
 * only ever holds the handful of fields below, and no body String is allocated.
 * HTTP/1.0 keeps the body un-chunked so it can be streamed.
 */

#include "nts.h"
#include "nts_parse.h"
#include "config.h"
#include "ui_common.h"
#include "ui_network_guard.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <time.h>
#include <esp_random.h>

// The account's Firebase refresh token, written by scripts/fav_bundle_prebuild.py
// from .nts_auth.json (scripts/nts_login.py). Gitignored; empty in CI builds.
#if __has_include("generated/nts_auth.h")
#include "generated/nts_auth.h"
#endif
#ifndef NTS_REFRESH_TOKEN
#define NTS_REFRESH_TOKEN ""
#endif

static portMUX_TYPE   s_lock = portMUX_INITIALIZER_UNLOCKED;
static NtsNowPlaying  s_now  = {};          // guarded by s_lock

// Polling-task-only state, no lock needed.
static int      s_channel       = 0;        // channel we are tracking, 0 = none
static uint32_t s_next_fetch_ms = 0;
static bool     s_fetch_due     = false;
static String   s_last_logged_uri;

static void publish(const NtsNowPlaying& n) {
    portENTER_CRITICAL(&s_lock);
    s_now = n;
    portEXIT_CRITICAL(&s_lock);
}

static void clearPublished() {
    NtsNowPlaying empty = {};
    publish(empty);
}

bool ntsSnapshot(NtsNowPlaying* out) {
    if (!out) return false;
    portENTER_CRITICAL(&s_lock);
    *out = s_now;
    portEXIT_CRITICAL(&s_lock);
    if (out->channel == 0) {
        *out = NtsNowPlaying{};
        return false;
    }
    return true;
}

static void scheduleIn(uint32_t ms) {
    s_next_fetch_ms = millis() + ms;
    s_fetch_due     = true;
}

// Called on success: next look is just after this show ends, bounded.
static void scheduleAfterShow(int64_t end_epoch) {
    uint32_t wait = NTS_REFRESH_MAX_MS;
    const time_t now = time(nullptr);
    if (end_epoch > 0 && now > 1700000000) {           // clock is NTP-synced
        int64_t secs = end_epoch - (int64_t)now + NTS_SHOW_END_SLACK_S;
        if (secs < 0) secs = 0;
        if ((uint64_t)secs * 1000ULL < wait) wait = (uint32_t)(secs * 1000);
    }
    if (wait < NTS_REFRESH_MIN_MS) wait = NTS_REFRESH_MIN_MS;
    scheduleIn(wait);
}

// One fetch. Returns true if the network was used (success or not).
static bool fetchNow(int channel) {
    // Would sdioPreWait() block for long? Defer instead: this runs on the polling
    // task and every second spent here is a second without transport updates.
    //
    // The 200ms general cooldown is NOT a reason to defer. The polling task
    // calls us straight after its GetTransportInfo SOAP, so that check failed
    // on nearly every cycle; a fetch only got through when a 5s retry happened
    // to land after one of the loop's own 200ms pauses. The first fetch on
    // tune-in worked (a station change adds such a pause), but the top-of-the-
    // hour refresh could slip by many minutes. sdioPreWait() below waits the
    // <=200ms out, the same pause the loop takes after any other extra request.
    const unsigned long now = millis();
    const bool busy =
        art_download_in_progress ||
        (last_https_end_ms        && now - last_https_end_ms        < SDIO_HTTPS_COOLDOWN_MS)   ||
        (last_art_download_end_ms && now - last_art_download_end_ms < SDIO_HTTPS_COOLDOWN_MS);
    if (busy) {
        static uint32_t last_busy_log_ms = 0;
        if (now - last_busy_log_ms > 30000) {
            last_busy_log_ms = now;
            Serial.println("[NTS] Fetch deferred - network busy (art/HTTPS cooldown)");
        }
        scheduleIn(NTS_BUSY_RETRY_MS);
        return false;
    }

    // TLS costs ~32KB DMA; artwork matters more than this does.
    if (heap_caps_get_free_size(MALLOC_CAP_DMA) < LYRICS_MIN_FREE_DMA) {
        scheduleIn(NTS_BUSY_RETRY_MS * 6);
        return false;
    }

    if (!sdioPreWait("NTS", SDIO_WAIT_HTTPS_COOLDOWN)) { scheduleIn(NTS_BUSY_RETRY_MS); return false; }
    if (!network_mutex || xSemaphoreTake(network_mutex, pdMS_TO_TICKS(500)) != pdTRUE) {
        scheduleIn(NTS_BUSY_RETRY_MS);
        return false;
    }

    // Only what we use. A filter on results[0] applies to every element.
    JsonDocument filter;
    JsonObject f_now = filter["results"][0].to<JsonObject>();
    f_now["channel_name"] = true;
    JsonObject f_n = f_now["now"].to<JsonObject>();
    f_n["broadcast_title"] = true;
    f_n["start_timestamp"] = true;
    f_n["end_timestamp"]   = true;
    JsonObject f_d = f_n["embeds"]["details"].to<JsonObject>();
    f_d["name"]          = true;
    f_d["location_long"] = true;
    f_d["description"]   = true;
    f_d["genres"][0]["value"] = true;
    f_d["moods"][0]["value"]  = true;
    f_d["media"]["picture_medium"] = true;
    f_d["show_alias"]    = true;
    f_d["episode_alias"] = true;

    // static, not stack: ~1.3KB, and this runs on the polling task's 6KB stack
    // beside WiFiClientSecure, HTTPClient and a JsonDocument mid-TLS. Only the
    // polling task calls fetchNow().
    static NtsNowPlaying got;
    got = NtsNowPlaying{};
    int64_t end_epoch = 0;
    bool ok = false;

    {
        WiFiClientSecure client;
        client.setInsecure();          // same posture as lyrics, weather and OTA
        HTTPClient http;
        http.useHTTP10(true);          // no chunked encoding -> streamable body
        http.setTimeout(8000);
        http.setConnectTimeout(8000);
        if (http.begin(client, NTS_API_URL)) {
            http.setUserAgent("SonosESP/" FIRMWARE_VERSION);
            const int code = http.GET();
            if (code == HTTP_CODE_OK) {
                JsonDocument doc;
                DeserializationError err = deserializeJson(
                    doc, http.getStream(),
                    DeserializationOption::Filter(filter),
                    DeserializationOption::NestingLimit(32));
                if (!err) {
                    char want[2] = { (char)('0' + channel), '\0' };
                    for (JsonObject r : doc["results"].as<JsonArray>()) {
                        const char* cn = r["channel_name"] | "";
                        if (strcmp(cn, want) != 0) continue;
                        JsonObject n = r["now"];
                        JsonObject d = n["embeds"]["details"];
                        // details.name is the episode in its proper case;
                        // broadcast_title is often the same in capitals.
                        const char* title = d["name"] | (const char*)nullptr;
                        if (!title || !*title) title = n["broadcast_title"] | "";
                        nts::foldForPanel(title,                     got.title,       sizeof(got.title));
                        nts::foldForPanel(d["location_long"] | "",   got.location,    sizeof(got.location));
                        nts::foldForPanel(d["description"] | "",     got.description, sizeof(got.description));
                        strlcpy(got.artUrl, d["media"]["picture_medium"] | "", sizeof(got.artUrl));
                        // Links for the QR codes. Aliases are URL slugs already.
                        const char* show_alias = d["show_alias"] | "";
                        const char* ep_alias   = d["episode_alias"] | "";
                        // A link cut short to fit would encode a QR code that opens
                        // a 404, so one that does not fit is left empty, which
                        // hides that QR code.
                        strlcpy(got.showAlias, show_alias, sizeof(got.showAlias));
                        strlcpy(got.episodeAlias, ep_alias, sizeof(got.episodeAlias));
                        if (*show_alias) {
                            int w = snprintf(got.showUrl, sizeof(got.showUrl),
                                             "https://www.nts.live/shows/%s", show_alias);
                            if (w < 0 || w >= (int)sizeof(got.showUrl)) got.showUrl[0] = '\0';
                            if (*ep_alias) {
                                w = snprintf(got.episodeUrl, sizeof(got.episodeUrl),
                                             "https://www.nts.live/shows/%s/episodes/%s",
                                             show_alias, ep_alias);
                                if (w < 0 || w >= (int)sizeof(got.episodeUrl)) got.episodeUrl[0] = '\0';
                            } else {
                                strlcpy(got.episodeUrl, got.showUrl, sizeof(got.episodeUrl));
                            }
                        }

                        // Tags: genres first (the more specific), then moods.
                        char raw[sizeof(got.tags)] = "";
                        auto addTags = [&](JsonArray arr) {
                            for (JsonObject t : arr) {
                                const char* v = t["value"] | "";
                                if (!*v) continue;
                                if (raw[0] && strlcat(raw, " \xC2\xB7 ", sizeof(raw)) >= sizeof(raw)) return;
                                if (strlcat(raw, v, sizeof(raw)) >= sizeof(raw)) return;
                            }
                        };
                        addTags(d["genres"].as<JsonArray>());
                        addTags(d["moods"].as<JsonArray>());
                        nts::foldForPanel(raw, got.tags, sizeof(got.tags));

                        int64_t start_epoch = 0;
                        nts::parseIsoUtc(n["start_timestamp"] | "", &start_epoch);
                        nts::parseIsoUtc(n["end_timestamp"] | "", &end_epoch);
                        if (start_epoch > 0 && end_epoch > 0) {
                            time_t a = (time_t)start_epoch, b = (time_t)end_epoch;
                            struct tm ta, tb;
                            localtime_r(&a, &ta);
                            localtime_r(&b, &tb);
                            snprintf(got.slot, sizeof(got.slot), "%02d:%02d-%02d:%02d",
                                     ta.tm_hour, ta.tm_min, tb.tm_hour, tb.tm_min);
                        }
                        got.channel = (uint8_t)channel;
                        ok = got.title[0] != '\0';
                        break;
                    }
                    if (!ok) Serial.printf("[NTS] Channel %d not in response\n", channel);
                } else {
                    Serial.printf("[NTS] JSON error: %s\n", err.c_str());
                }
            } else {
                Serial.printf("[NTS] HTTP %d\n", code);
            }
            http.end();
        } else {
            Serial.println("[NTS] begin() failed");
        }
        client.stop();                 // free mbedTLS record buffers now
    }

    vTaskDelay(pdMS_TO_TICKS(SDIO_HTTPS_TCP_CLOSE_MS));
    last_network_end_ms = millis();
    last_https_end_ms   = millis();
    xSemaphoreGive(network_mutex);

    // The station may have changed while we were fetching.
    if (channel != s_channel) return true;

    if (ok) {
        Serial.printf("[NTS] %d: '%s' (%s, %s) tags='%s' art=%s\n", channel, got.title,
                      got.location, got.slot, got.tags, got.artUrl);
        publish(got);
        scheduleAfterShow(end_epoch);
    } else {
        scheduleIn(NTS_RETRY_MS);
    }
    return true;
}

// ── Live tracklist ──────────────────────────────────────────────────────────
// What NTS's own site shows under "Live tracklist": live_tracks in the
// nts-ios-app Firestore, newest per stream_id. Reading it needs a signed-in
// account, so an hour-long ID token is traded for the embedded refresh token.
static NtsTrack    s_track = {};             // guarded by s_lock
static const char* s_track_sid = nullptr;    // polling task only
static uint32_t    s_track_next_ms = 0;
static char        s_id_token[1600];         // static: ~1KB JWT, off the 6KB stack
static char        s_uid[64];                // the account's Firebase uid (device_id)
static uint32_t    s_id_token_until_ms = 0;

bool ntsTrackSnapshot(NtsTrack* out) {
    if (!out) return false;
    portENTER_CRITICAL(&s_lock);
    *out = s_track;
    portEXIT_CRITICAL(&s_lock);
    return out->title[0] != '\0';
}

static void publishTrack(const NtsTrack& t) {
    portENTER_CRITICAL(&s_lock);
    s_track = t;
    portEXIT_CRITICAL(&s_lock);
}

// Same posture as fetchNow(): defer rather than wait when the link is busy.
static bool netEnter(void) {
    const unsigned long now = millis();
    if (art_download_in_progress ||
        (last_https_end_ms        && now - last_https_end_ms        < SDIO_HTTPS_COOLDOWN_MS) ||
        (last_art_download_end_ms && now - last_art_download_end_ms < SDIO_HTTPS_COOLDOWN_MS))
        return false;
    if (heap_caps_get_free_size(MALLOC_CAP_DMA) < LYRICS_MIN_FREE_DMA) return false;
    if (!sdioPreWait("NTS", SDIO_WAIT_HTTPS_COOLDOWN)) return false;
    return network_mutex && xSemaphoreTake(network_mutex, pdMS_TO_TICKS(500)) == pdTRUE;
}

static void netLeave(void) {
    vTaskDelay(pdMS_TO_TICKS(SDIO_HTTPS_TCP_CLOSE_MS));
    last_network_end_ms = millis();
    last_https_end_ms   = millis();
    xSemaphoreGive(network_mutex);
}

// POST and parse the reply into doc. Caller holds the network.
static int postJson(const char* url, const char* ctype, const String& body, const char* bearer,
                    JsonDocument& filter, JsonDocument& doc) {
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.useHTTP10(true);
    http.setTimeout(8000);
    http.setConnectTimeout(8000);
    int code = -1;
    if (http.begin(client, url)) {
        http.addHeader("Content-Type", ctype);
        if (bearer) http.addHeader("Authorization", String("Bearer ") + bearer);
        code = http.POST(body);
        if (code == HTTP_CODE_OK) {
            DeserializationError err = deserializeJson(doc, http.getStream(),
                                                       DeserializationOption::Filter(filter));
            if (err) { Serial.printf("[NTS] track JSON error: %s\n", err.c_str()); code = -2; }
        }
        http.end();
    }
    client.stop();
    return code;
}

static bool refreshIdToken(void) {
    JsonDocument filter, doc;
    filter["id_token"] = true;
    filter["expires_in"] = true;
    filter["user_id"] = true;
    const int code = postJson("https://securetoken.googleapis.com/v1/token?key=" NTS_FIREBASE_KEY,
                              "application/x-www-form-urlencoded",
                              String("grant_type=refresh_token&refresh_token=") + NTS_REFRESH_TOKEN,
                              nullptr, filter, doc);
    const char* t = doc["id_token"] | "";
    if (code != HTTP_CODE_OK || !*t || strlen(t) >= sizeof(s_id_token)) {
        Serial.printf("[NTS] token refresh failed (HTTP %d)\n", code);
        return false;
    }
    strlcpy(s_id_token, t, sizeof(s_id_token));
    strlcpy(s_uid, doc["user_id"] | "", sizeof(s_uid));
    const long secs = atol(doc["expires_in"] | "3600");
    s_id_token_until_ms = millis() + (uint32_t)((secs > 300 ? secs - 300 : secs) * 1000);
    return true;
}

// Caller holds the network. A valid ID token afterwards, or false.
static bool ensureToken(void) {
    if (s_id_token[0] && s_uid[0] && (int32_t)(s_id_token_until_ms - millis()) > 0) return true;
    if (!refreshIdToken()) return false;
    vTaskDelay(pdMS_TO_TICKS(SDIO_HTTPS_TCP_CLOSE_MS));
    return true;
}

static bool fetchTrack(const char* sid) {
    if (!netEnter()) { s_track_next_ms = millis() + NTS_BUSY_RETRY_MS; return false; }

    bool have_token = ensureToken();

    NtsTrack got = {};
    strlcpy(got.stream, sid, sizeof(got.stream));
    int code = -1;
    if (have_token) {
        static char body[400];   // polling task only; keep it off the stack
        snprintf(body, sizeof(body),
                 "{\"structuredQuery\":{\"from\":[{\"collectionId\":\"live_tracks\"}],"
                 "\"where\":{\"fieldFilter\":{\"field\":{\"fieldPath\":\"stream_id\"},"
                 "\"op\":\"EQUAL\",\"value\":{\"stringValue\":\"%s\"}}},"
                 "\"orderBy\":[{\"field\":{\"fieldPath\":\"start_time\"},\"direction\":\"DESCENDING\"}],"
                 "\"limit\":1}}", sid);
        JsonDocument filter, doc;
        JsonObject f = filter[0]["document"]["fields"].to<JsonObject>();
        f["song_title"]["stringValue"] = true;
        f["start_time"]["timestampValue"] = true;
        f["artist_names"]["arrayValue"]["values"][0]["stringValue"] = true;
        code = postJson(NTS_FIRESTORE_QUERY, "application/json", body, s_id_token, filter, doc);
        if (code == 401 || code == 403) s_id_token[0] = '\0';   // stale: refresh next time
        if (code == HTTP_CODE_OK) {
            JsonObject fl = doc[0]["document"]["fields"];
            nts::foldForPanel(fl["song_title"]["stringValue"] | "", got.title, sizeof(got.title));
            char raw[sizeof(got.artists)] = "";
            for (JsonObject v : fl["artist_names"]["arrayValue"]["values"].as<JsonArray>()) {
                const char* a = v["stringValue"] | "";
                if (!*a) continue;
                if (raw[0] && strlcat(raw, ", ", sizeof(raw)) >= sizeof(raw)) break;
                if (strlcat(raw, a, sizeof(raw)) >= sizeof(raw)) break;
            }
            nts::foldForPanel(raw, got.artists, sizeof(got.artists));
            nts::parseIsoUtc(fl["start_time"]["timestampValue"] | "", &got.start);
        }
    }
    netLeave();

    if (sid != s_track_sid) return true;        // station changed meanwhile
    // A blank newest entry is NTS marking talk / an unidentified record; an
    // old one means the tracklist stopped. Either way, nothing to show.
    const time_t now = time(nullptr);
    if (got.start && now > 1700000000 && (int64_t)now - got.start > NTS_TRACK_MAX_AGE_S)
        got.title[0] = '\0';
    if (code == HTTP_CODE_OK || code == -1) {
        static char last[220] = "";
        char line[220];
        snprintf(line, sizeof(line), "%s|%s|%s", sid, got.artists, got.title);
        if (strcmp(line, last) != 0) {
            strlcpy(last, line, sizeof(last));
            Serial.printf("[NTS] track %s: %s - %s\n", sid,
                          got.artists[0] ? got.artists : "?", got.title[0] ? got.title : "(none)");
        }
        if (code == HTTP_CODE_OK) publishTrack(got);
    } else {
        Serial.printf("[NTS] tracklist HTTP %d\n", code);
    }
    s_track_next_ms = millis() + NTS_TRACK_POLL_MS;
    return true;
}

// ── Follow / bookmark ───────────────────────────────────────────────────────
static NtsSaved       s_saved = {};          // guarded by s_lock
static char           s_follow_id[32];       // polling task: the documents behind the flags
static char           s_bookmark_id[32];
static volatile bool  s_want_follow = false;     // set by the UI, taken by the poller
static volatile bool  s_want_bookmark = false;
static bool           s_saved_due = false;

bool ntsSavedSnapshot(NtsSaved* out) {
    if (!out) return false;
    portENTER_CRITICAL(&s_lock);
    *out = s_saved;
    const bool cur = s_saved.show[0] && strcmp(s_saved.show, s_now.showAlias) == 0;
    portEXIT_CRITICAL(&s_lock);
    return cur;
}

static void setBusy(bool b) {
    portENTER_CRITICAL(&s_lock);
    s_saved.busy = b;
    portEXIT_CRITICAL(&s_lock);
}
void ntsRequestFollowToggle(void)   { s_want_follow = true;   setBusy(true); }
void ntsRequestBookmarkToggle(void) { s_want_bookmark = true; setBusy(true); }

#define NTS_DOCS "https://firestore.googleapis.com/v1/projects/nts-ios-app/databases/(default)/documents"

// Which of this show's favourites exist: the follow (episode_alias "") and a
// bookmark of the episode on air. Caller holds the network and a token.
static bool querySaved(const char* show, const char* ep, NtsSaved* out) {
    static char body[600];   // polling task only
    snprintf(body, sizeof(body),
             "{\"structuredQuery\":{\"from\":[{\"collectionId\":\"favourites\"}],"
             "\"where\":{\"compositeFilter\":{\"op\":\"AND\",\"filters\":["
             "{\"fieldFilter\":{\"field\":{\"fieldPath\":\"device_id\"},\"op\":\"EQUAL\",\"value\":{\"stringValue\":\"%s\"}}},"
             "{\"fieldFilter\":{\"field\":{\"fieldPath\":\"show_alias\"},\"op\":\"EQUAL\",\"value\":{\"stringValue\":\"%s\"}}}]}},"
             "\"limit\":50}}", s_uid, show);
    JsonDocument filter, doc;
    filter[0]["document"]["name"] = true;
    filter[0]["document"]["fields"]["episode_alias"]["stringValue"] = true;
    const int code = postJson(NTS_FIRESTORE_QUERY, "application/json", body, s_id_token, filter, doc);
    if (code != HTTP_CODE_OK) { Serial.printf("[NTS] saved query HTTP %d\n", code); return false; }
    *out = NtsSaved{};
    strlcpy(out->show, show, sizeof(out->show));
    strlcpy(out->episode, ep, sizeof(out->episode));
    s_follow_id[0] = s_bookmark_id[0] = '\0';
    for (JsonObject row : doc.as<JsonArray>()) {
        const char* name = row["document"]["name"] | "";
        if (!*name) continue;
        const char* id = strrchr(name, '/');
        id = id ? id + 1 : name;
        const char* e = row["document"]["fields"]["episode_alias"]["stringValue"] | "";
        if (!*e)                      { out->followed = true;   strlcpy(s_follow_id, id, sizeof(s_follow_id)); }
        else if (*ep && !strcmp(e, ep)) { out->bookmarked = true; strlcpy(s_bookmark_id, id, sizeof(s_bookmark_id)); }
    }
    return true;
}

// Create the favourite nts.live would (same fields), or delete it.
static bool writeSaved(bool create, const char* id, const char* show, const char* ep) {
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.setTimeout(8000);
    http.setConnectTimeout(8000);
    int code = -1;
    if (create) {
        char doc_id[21];
        static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
        for (int i = 0; i < 20; i++) doc_id[i] = abc[esp_random() % 62];
        doc_id[20] = '\0';
        String url = String("https://www.nts.live/shows/") + show;
        if (*ep) url += String("/episodes/") + ep;
        String body = String("{\"writes\":[{\"update\":{\"name\":\"projects/nts-ios-app/databases/(default)/documents/favourites/")
            + doc_id + "\",\"fields\":{"
            "\"device_id\":{\"stringValue\":\"" + s_uid + "\"},"
            "\"client\":{\"stringValue\":\"NTSWebApp\"},"
            "\"version\":{\"stringValue\":\"2.0.0\"},"
            "\"url\":{\"stringValue\":\"" + url + "\"},"
            "\"show_alias\":{\"stringValue\":\"" + show + "\"},"
            "\"episode_alias\":{\"stringValue\":\"" + ep + "\"}}},"
            "\"updateTransforms\":[{\"fieldPath\":\"created_at\",\"setToServerValue\":\"REQUEST_TIME\"}],"
            "\"currentDocument\":{\"exists\":false}}]}";
        if (http.begin(client, NTS_DOCS ":commit")) {
            http.addHeader("Content-Type", "application/json");
            http.addHeader("Authorization", String("Bearer ") + s_id_token);
            code = http.POST(body);
            http.end();
        }
    } else if (id && *id) {
        if (http.begin(client, String(NTS_DOCS "/favourites/") + id)) {
            http.addHeader("Authorization", String("Bearer ") + s_id_token);
            code = http.sendRequest("DELETE");
            http.end();
        }
    }
    client.stop();
    Serial.printf("[NTS] %s %s%s%s -> HTTP %d\n", create ? "save" : "remove", show,
                  *ep ? " / " : "", ep, code);
    return code == HTTP_CODE_OK;
}

// Polling task: follow/bookmark state and changes. Returns true if it used the network.
static bool savedStep(void) {
    if (!NTS_REFRESH_TOKEN[0]) return false;
    char show[64], ep[128];
    portENTER_CRITICAL(&s_lock);
    strlcpy(show, s_now.showAlias, sizeof(show));
    strlcpy(ep, s_now.episodeAlias, sizeof(ep));
    const bool known = s_saved.show[0] && !strcmp(s_saved.show, show) && !strcmp(s_saved.episode, ep);
    portEXIT_CRITICAL(&s_lock);
    if (!show[0]) { s_want_follow = s_want_bookmark = false; return false; }
    const bool want = s_want_follow || s_want_bookmark;
    if (known && !want && !s_saved_due) return false;
    if (WiFi.status() != WL_CONNECTED || !netEnter()) return false;

    bool ok = ensureToken();
    NtsSaved st = {};
    if (ok) ok = querySaved(show, ep, &st);   // fresh state before changing it
    if (ok && want) {
        vTaskDelay(pdMS_TO_TICKS(SDIO_HTTPS_TCP_CLOSE_MS));
        if (s_want_follow) {
            s_want_follow = false;
            if (writeSaved(!st.followed, s_follow_id, show, "")) st.followed = !st.followed;
        }
        if (s_want_bookmark && ep[0]) {
            s_want_bookmark = false;
            vTaskDelay(pdMS_TO_TICKS(SDIO_HTTPS_TCP_CLOSE_MS));
            if (writeSaved(!st.bookmarked, s_bookmark_id, show, ep)) st.bookmarked = !st.bookmarked;
        }
        s_want_bookmark = false;
        // Re-read next cycle for the new documents' ids.
        s_saved_due = true;
    } else if (ok) {
        s_saved_due = false;
    }
    netLeave();
    if (ok) {
        st.busy = s_want_follow || s_want_bookmark;
        portENTER_CRITICAL(&s_lock);
        s_saved = st;
        portEXIT_CRITICAL(&s_lock);
    } else {
        setBusy(false);
        s_want_follow = s_want_bookmark = false;
    }
    return true;
}

// Polling task: the tracklist half. Returns true if the network was used.
static bool trackStep(bool isRadio, const String& mediaUri, const String& uri) {
    const char* sid = nullptr;
    if (isRadio && NTS_REFRESH_TOKEN[0]) {
        sid = nts::streamIdFromUri(mediaUri.c_str());
        if (!sid) sid = nts::streamIdFromUri(uri.c_str());
    }
    if (sid != s_track_sid) {
        s_track_sid = sid;
        NtsTrack none = {};
        publishTrack(none);
        s_track_next_ms = millis();
    }
    if (!sid || (int32_t)(millis() - s_track_next_ms) < 0) return false;
    if (WiFi.status() != WL_CONNECTED) { s_track_next_ms = millis() + NTS_BUSY_RETRY_MS; return false; }
    return fetchTrack(sid);
}

bool ntsPollStep(bool isRadio, const String& mediaUri, const String& uri,
                 const String& stationName, const String& trackTitle) {
    if (trackStep(isRadio, mediaUri, uri)) return true;   // one network use per cycle
    if (savedStep()) return true;
    int ch = isRadio ? nts::channelFromUri(mediaUri.c_str()) : 0;
    if (isRadio && !ch) ch = nts::detectChannel(uri.c_str(), stationName.c_str(), trackTitle.c_str());

    if (isRadio && uri != s_last_logged_uri) {
        // Once per station: lets a user report what their speaker sends if
        // detection misses it.
        s_last_logged_uri = uri;
        Serial.printf("[NTS] Radio media='%s' uri='%s' station='%s' title='%s' -> channel %d\n",
                      mediaUri.c_str(), uri.c_str(), stationName.c_str(), trackTitle.c_str(), ch);
    }

    if (ch != s_channel) {
        s_channel = ch;
        clearPublished();              // never show channel 1's show on channel 2
        if (ch == 0) { s_fetch_due = false; return false; }
        s_next_fetch_ms = millis();
        s_fetch_due     = true;
    }
    if (ch == 0 || !s_fetch_due) return false;
    if ((int32_t)(millis() - s_next_fetch_ms) < 0) return false;
    if (WiFi.status() != WL_CONNECTED) { scheduleIn(NTS_BUSY_RETRY_MS); return false; }

    s_fetch_due = false;
    return fetchNow(ch);
}
