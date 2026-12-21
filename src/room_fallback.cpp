// See include/room_fallback.h.
#include "room_fallback.h"
#include "sonos_controller.h"
#include "ui_theme.h"

extern SonosController sonos;

static const uint32_t AWAY_AFTER_MS   = 20000;   // silent this long before standing in
static const uint32_t SEEN_WITHIN_MS  = 30000;   // listed by a topology read this recently = back
static const uint32_t HOLD_MS         = 60000;   // stay with a stand-in at least this long
static const uint32_t RETURN_FAIL_MS  = 120000;  // gone again this soon after a return...
static const uint32_t RETURN_PAUSE_MS = 30UL * 60 * 1000;   // ...then stop returning for this long

static String   s_home;            // the chosen room's RINCON, while a stand-in is in use
static String   s_homeName;
static bool     s_standing  = false;
static uint32_t s_since     = 0;   // stand-in chosen at
static uint32_t s_tried     = 0;   // stand-ins that also went silent
static uint32_t s_seq       = 0;   // sonos.pickSeq when we took over
static uint32_t s_awayMs    = 0;   // current room first seen silent
static uint32_t s_returnedAt = 0;  // last automatic return
static uint32_t s_noReturnUntil = 0;

static int indexOf(const String& rincon) {
    for (int i = 0; i < sonos.getDeviceCount(); i++) {
        SonosDevice* d = sonos.getDevice(i);
        if (d && SonosController::uuidEquals(d->rinconID, rincon)) return i;
    }
    return -1;
}

static void say(const String& msg) {
    Serial.printf("[ROOM] %s\n", msg.c_str());
    showBriefToast(msg.c_str(), 6000);
}

static String nameOf(int idx) {
    String n;
    SonosDevice* d = sonos.getDevice(idx);
    if (d && xSemaphoreTake(sonos.getDeviceMutex(), pdMS_TO_TICKS(100))) {
        n = sonos.groupNameLocked(d);
        xSemaphoreGive(sonos.getDeviceMutex());
    }
    return n;
}

void roomFallbackBegin(const String& home, const String& homeName, int idx) {
    s_home = home;
    s_homeName = homeName;
    s_standing = true;
    s_since = millis();
    s_tried = 0;
    s_awayMs = 0;
    s_seq = sonos.pickSeq;
    say(homeName + " is not answering. Using " + nameOf(idx) + " until it is back.");
}

void roomFallbackTick() {
    static uint32_t last = 0;
    const uint32_t now = millis();
    if (now - last < 2000) return;
    last = now;
    if (sonos.isDiscovering()) return;

    SonosDevice* cur = sonos.getCurrentDevice();
    if (!cur) return;

    // Someone picked a room by hand: that is the room now, stand-in or not.
    if (s_standing && sonos.pickSeq != s_seq) {
        Serial.println("[ROOM] A room was chosen by hand - no longer standing in");
        s_standing = false;
        s_awayMs = 0;
    }

    // The chosen room is back: listed by the speakers' own topology again.
    if (s_standing && now - s_since >= HOLD_MS && (int32_t)(now - s_noReturnUntil) >= 0) {
        const int home = indexOf(s_home);
        SonosDevice* h = sonos.getDevice(home);
        const uint32_t seen = h ? h->topoSeenMs : 0;
        if (h && seen && now - seen < SEEN_WITHIN_MS) {
            sonos.selectDevice(home, false);   // already the saved room
            s_standing = false;
            s_awayMs = 0;
            s_returnedAt = now;
            say(s_homeName + " is back.");
            return;
        }
    }

    if (cur->connected) { s_awayMs = 0; return; }
    if (s_awayMs == 0) { s_awayMs = now; return; }
    if (now - s_awayMs < AWAY_AFTER_MS) return;

    // The current room has been silent long enough. Which room it is standing
    // in for: the chosen one, unless we are already standing in.
    const String away = cur->rinconID;
    if (!s_standing) {
        String nm;
        if (xSemaphoreTake(sonos.getDeviceMutex(), pdMS_TO_TICKS(100))) {
            nm = cur->roomName;
            xSemaphoreGive(sonos.getDeviceMutex());
        }
        // Back from a return that did not hold: do not keep bouncing.
        if (s_returnedAt && now - s_returnedAt < RETURN_FAIL_MS && SonosController::uuidEquals(away, s_home)) {
            s_noReturnUntil = now + RETURN_PAUSE_MS;
            Serial.println("[ROOM] The chosen room went quiet again straight after returning - "
                           "not returning to it on its own for 30 minutes");
        }
        const int idx = sonos.fallbackIndex(away, 0);
        if (idx < 0) return;   // nowhere to go; the screen says not connected
        sonos.selectDevice(idx, false);
        roomFallbackBegin(away, nm, idx);
        s_returnedAt = 0;
        return;
    }

    // The stand-in itself went quiet: try another, remembering this one.
    const int curIdx = indexOf(away);
    if (curIdx >= 0 && curIdx < 32) s_tried |= 1u << curIdx;
    int idx = sonos.fallbackIndex(s_home, s_tried);
    if (idx < 0) { s_tried = 0; return; }   // all tried: start the round again later
    sonos.selectDevice(idx, false);
    s_since = now;
    s_awayMs = 0;
    say(s_homeName + " is not answering. Using " + nameOf(idx) + " until it is back.");
}
