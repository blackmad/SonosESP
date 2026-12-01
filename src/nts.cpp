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

bool ntsPollStep(bool isRadio, const String& uri, const String& stationName,
                 const String& trackTitle) {
    const int ch = isRadio ? nts::detectChannel(uri.c_str(), stationName.c_str(),
                                                trackTitle.c_str())
                           : 0;

    if (isRadio && uri != s_last_logged_uri) {
        // Once per station: lets a user report what their speaker sends if
        // detection misses it.
        s_last_logged_uri = uri;
        Serial.printf("[NTS] Radio uri='%s' station='%s' title='%s' -> channel %d\n",
                      uri.c_str(), stationName.c_str(), trackTitle.c_str(), ch);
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
