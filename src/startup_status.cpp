/**
 * What the player shows before the first speaker answers. See the header.
 */

#include "startup_status.h"
#include "ui_common.h"
#include "config.h"

static bool     s_done         = false;   // a speaker has answered since boot
static uint32_t s_connected_ms = 0;
static String   s_shown;                  // title this file last put on screen

static String   s_tap_id, s_tap_xml, s_tap_title;
static uint32_t s_tap_ms = 0;             // 0 = nothing kept

static void setText(lv_obj_t* lbl, const char* text) {
    if (lbl && strcmp(lv_label_get_text(lbl), text) != 0) lv_label_set_text(lbl, text);
}

static void showWaiting(uint32_t now) {
    static bool     have_wifi = wifiPrefs.getString(NVS_KEY_SSID, "").length() > 0;
    static uint32_t wifi_ms   = 0;        // since when the network is up
    const char* title;
    const char* hint = "";
    if (WiFi.status() == WL_CONNECTED) {
        if (!wifi_ms) wifi_ms = now;
        title = "Finding speakers...";
        if (now - wifi_ms > STARTUP_NO_SPEAKER_MS) {
            title = "No speaker found yet";
            hint  = "Settings > Speakers > Scan";
        }
    } else {
        wifi_ms = 0;
        if (!have_wifi) have_wifi = pending_wifi_ssid.length() > 0;
        title = have_wifi ? "Connecting to Wi-Fi..." : "Wi-Fi is not set up";
        if (!have_wifi) hint = "Settings > Wi-Fi";
    }
    String kept;
    if (s_tap_ms) {
        kept = s_tap_title + " will play when ready";
        hint = kept.c_str();
    }
    setText(lbl_title, title);
    setText(lbl_artist, hint);
    s_shown = title;
}

bool startupKeepTap(const String& id, const String& itemXML) {
    if (s_done) return false;
    s_tap_id    = id;
    s_tap_xml   = itemXML;
    s_tap_title = sonos.decodeHTML(sonos.extractXML(itemXML, "dc:title"));
    s_tap_ms    = millis() | 1;
    Serial.printf("[STARTUP] No speaker yet - keeping '%s'\n", s_tap_title.c_str());
    return true;
}

void startupTick() {
    if (s_done && !s_tap_ms) return;
    static uint32_t last = 0;
    const uint32_t  now  = millis();
    if (now - last < 250) return;
    last = now;

    SonosDevice* d = sonos.getCurrentDevice();
    const bool connected = d && d->connected;
    if (!s_done) {
        if (!connected) { showWaiting(now); return; }
        s_done = true;
        s_connected_ms = now;
        Serial.printf("[STARTUP] Speaker ready after %lus\n", (unsigned long)(now / 1000));
        // updateUI() only writes what changed, so with nothing playing it would
        // leave this text up. It may also have put a real title there already.
        if (lbl_title && s_shown == lv_label_get_text(lbl_title)) {
            lv_label_set_text(lbl_title, "Not Playing");
            setText(lbl_artist, "");
        }
    }
    if (!s_tap_ms) return;

    if (now - s_tap_ms > STARTUP_TAP_KEEP_MS) {
        Serial.printf("[STARTUP] '%s' waited too long - dropped\n", s_tap_title.c_str());
    } else {
        // Until the grouping is known a play command goes to the selected room
        // itself, and that takes it out of the group it is in.
        if (!connected) return;
        if (!sonos.groupingKnown && now - s_connected_ms < STARTUP_GROUPING_MS) return;
        Serial.printf("[STARTUP] Playing '%s', tapped %lus ago\n", s_tap_title.c_str(),
                      (unsigned long)((now - s_tap_ms) / 1000));
        browseActivateItem(s_tap_id, s_tap_xml, false);
    }
    s_tap_ms = 0;
    s_tap_id = s_tap_xml = s_tap_title = String();
}
