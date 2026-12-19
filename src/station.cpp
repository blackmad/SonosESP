/**
 * Station sidebands, network half — see include/station.h. Recognising the
 * station and reading its reply are in include/station_parse.h (host-tested).
 *
 * Replies are 0.5-4KB and are parsed straight off the socket through a filter,
 * as in nts.cpp. The cost of a poll is the TLS session, not the parsing, hence
 * one request per step and at most one a minute once the station is known.
 */

#include "station.h"
#include "config.h"
#include "ui_common.h"
#include "ui_network_guard.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <time.h>

using station::Kind;
using station::Station;

static portMUX_TYPE      s_lock = portMUX_INITIALIZER_UNLOCKED;
static StationNowPlaying s_now  = {};            // guarded by s_lock

// Polling task only.
static const Station*    s_station   = nullptr;
static StationNowPlaying s_work      = {};       // being filled; ~1KB, off the stack
static uint32_t          s_next_ms   = 0;
static uint8_t           s_failures  = 0;
static long              s_kexp_show = 0;        // show id s_work's show fields are for
static long              s_kexp_want = 0;        // show id to look up next, 0 = none

static int64_t clockNow(void) {
    const time_t t = time(nullptr);
    return t > 1700000000 ? (int64_t)t : 0;      // 0 until NTP has set it
}

static void publish(const StationNowPlaying& n) {
    portENTER_CRITICAL(&s_lock);
    s_now = n;
    portEXIT_CRITICAL(&s_lock);
}

bool stationSnapshot(StationNowPlaying* out) {
    if (!out) return false;
    portENTER_CRITICAL(&s_lock);
    *out = s_now;
    portEXIT_CRITICAL(&s_lock);
    station::dropStale(out, clockNow());
    if (!out->station[0] || (!out->show[0] && !out->trackTitle[0])) {
        *out = StationNowPlaying{};
        return false;
    }
    return true;
}

// The network slot every sideband request goes through (nts.cpp, station.cpp):
// the same posture as fetchNow() there, deferring rather than waiting when the
// link is busy.
bool sidebandNetEnter(const char* tag) {
    const unsigned long now = millis();
    if (art_download_in_progress ||
        (last_https_end_ms        && now - last_https_end_ms        < SDIO_HTTPS_COOLDOWN_MS) ||
        (last_art_download_end_ms && now - last_art_download_end_ms < SDIO_HTTPS_COOLDOWN_MS))
        return false;
    if (heap_caps_get_free_size(MALLOC_CAP_DMA) < LYRICS_MIN_FREE_DMA) return false;
    if (!sdioPreWait(tag, SDIO_WAIT_HTTPS_COOLDOWN)) return false;
    return network_mutex && xSemaphoreTake(network_mutex, pdMS_TO_TICKS(500)) == pdTRUE;
}

void sidebandNetLeave(void) {
    vTaskDelay(pdMS_TO_TICKS(SDIO_HTTPS_TCP_CLOSE_MS));
    last_network_end_ms = millis();
    last_https_end_ms   = millis();
    xSemaphoreGive(network_mutex);
}

// GET and parse through the filter. Caller holds the network.
static bool getJson(const char* url, const char* label, JsonDocument& filter, JsonDocument& doc) {
    bool ok = false;
    WiFiClientSecure client;
    client.setInsecure();              // same posture as NTS, lyrics and weather
    HTTPClient http;
    http.useHTTP10(true);              // no chunked encoding -> streamable body
    http.setTimeout(8000);
    http.setConnectTimeout(8000);
    if (http.begin(client, url)) {
        http.setUserAgent("SonosESP/" FIRMWARE_VERSION);
        const int code = http.GET();
        if (code == HTTP_CODE_OK) {
            DeserializationError err = deserializeJson(doc, http.getStream(),
                                                       DeserializationOption::Filter(filter),
                                                       DeserializationOption::NestingLimit(16));
            ok = !err;
            if (err) Serial.printf("[STATION] %s JSON error: %s\n", label, err.c_str());
        } else {
            Serial.printf("[STATION] %s HTTP %d\n", label, code);
        }
        http.end();
    }
    client.stop();                     // free mbedTLS record buffers now
    return ok;
}

// One request for s_station into s_work. Caller holds the network.
static bool fetchStep(void) {
    const Station& st = *s_station;
    JsonDocument filter, doc;

    if (st.kind == Kind::Kexp && s_kexp_want) {
        const long want = s_kexp_want;
        s_kexp_want = 0;               // a failure is retried with the next play
        station::filterKexpShow(filter);
        if (!getJson(STATION_KEXP_SHOW_URL, st.label, filter, doc)) return false;
        if (!station::parseKexpShow(doc, &s_work)) return false;
        s_kexp_show = want;
        return true;
    }

    station::filterFor(st.kind, filter);
    if (!getJson(st.url, st.label, filter, doc)) return false;

    if (st.kind == Kind::Kexp) {
        long show = 0;
        s_work.trackTitle[0] = s_work.trackArtist[0] = '\0';
        if (!station::parseKexpPlay(doc, &s_work, &show)) return false;
        if (show && show != s_kexp_show) {
            station::clearShow(&s_work);   // never the last show's name on the next
            s_kexp_show = 0;
            s_kexp_want = show;
        }
        return true;
    }

    s_work = StationNowPlaying{};
    switch (st.kind) {
        case Kind::WorldwideFm: return station::parseWorldwideFm(doc, &s_work);
        case Kind::Nypr:        return station::parseNypr(doc, &s_work, clockNow());
        case Kind::RadioFrance: return station::parseRadioFrance(doc, &s_work, clockNow());
        case Kind::Kexp:        break;     // above
    }
    return false;
}

bool stationPollStep(bool isRadio, const String& mediaUri, const String& uri) {
    const Station* st = isRadio ? station::find(mediaUri.c_str(), uri.c_str()) : nullptr;
    if (st != s_station) {
        s_station = st;
        s_work = StationNowPlaying{};
        publish(s_work);               // never one station's show on another
        s_failures = 0;
        s_kexp_show = s_kexp_want = 0;
        s_next_ms = millis();
        if (st) Serial.printf("[STATION] %s\n", st->label);
    }
    if (!st || (int32_t)(millis() - s_next_ms) < 0) return false;
    if (WiFi.status() != WL_CONNECTED || !sidebandNetEnter("STATION")) {
        s_next_ms = millis() + STATION_BUSY_RETRY_MS;
        return false;
    }

    const bool ok = fetchStep();
    sidebandNetLeave();

    if (!ok) {
        // What we had stays up for a few tries (dropStale() retires anything with
        // a known end), then the station's own display takes over again.
        if (s_failures < 255) ++s_failures;
        if (s_failures == STATION_MAX_FAILURES) {
            s_work = StationNowPlaying{};
            s_kexp_show = s_kexp_want = 0;
            publish(s_work);
        }
        s_next_ms = millis() + STATION_POLL_MS * (s_failures < STATION_MAX_FAILURES ? 1 : 5);
        return true;
    }
    s_failures = 0;
    strlcpy(s_work.station, st->label, sizeof(s_work.station));

    static char last[260] = "";
    char line[260];
    snprintf(line, sizeof(line), "%s|%s|%s - %s", st->label, s_work.show, s_work.trackArtist, s_work.trackTitle);
    if (strcmp(line, last) != 0) {
        strlcpy(last, line, sizeof(last));
        Serial.printf("[STATION] %s show='%s' track='%s - %s'\n", st->label, s_work.show,
                      s_work.trackArtist, s_work.trackTitle);
    }
    publish(s_work);

    // KEXP's show lookup goes as soon as the TLS cooldown allows.
    s_next_ms = millis() + (s_kexp_want ? SDIO_HTTPS_COOLDOWN_MS + 500UL
        : 1000UL * station::nextPollS(s_work, clockNow(), STATION_POLL_MS / 1000,
                                      STATION_POLL_MAX_MS / 1000, STATION_POLL_MS / 1000));
    return true;
}
