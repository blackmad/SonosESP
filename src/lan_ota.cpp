/**
 * Firmware updates over the local network. See include/lan_ota.h.
 * The sender is scripts/ota_push.py; the two must be changed together.
 *
 * Why not the framework's ArduinoOTA: its login covers two nonces and nothing
 * else, so a device relaying it could substitute its own image, and the image -
 * which holds this password and the NTS token - crosses the network readable.
 *
 * UDP, text, port LAN_OTA_PORT. "mac" is HMAC-SHA256(password, all before it):
 *   computer  SESP1 HELLO <cnonce>
 *   panel     SESP1 PANEL <cnonce> <pnonce> <board> <running build> <mac>
 *   computer  SESP1 OFFER <cnonce> <pnonce> <port> <size> <sha256> <mac>
 * The panel then connects to that port. The image comes in LAN_OTA_CHUNK pieces,
 * encrypted, each answered with 'k' before the next is sent: never enough in
 * flight to hit the SDIO receive stall the GitHub download has to resume around
 * (esp-hosted #184). It ends with 'O' for installed, or 'E' and a reason.
 *
 * The image goes to the app slot that is not running, and only becomes the boot
 * image once its SHA-256 matches the offer. One that crashes in its first minute
 * is rolled back by the bootloader (see "OTA trial run" in main.cpp).
 */

#include "lan_ota.h"
#include "ui_common.h"
#include "config.h"
#include "reboot_log.h"
#include "lyrics.h"          // shutdown flags
#include "clock_screen.h"    // shutdown flags
#include "ui_fonts.h"
#include "display_driver.h"
#include <NetworkClient.h>
#include <NetworkUdp.h>
#include <Update.h>
#include <esp_app_desc.h>
#include <esp_ota_ops.h>
#include <esp_random.h>
#include <esp_task_wdt.h>
#include <mbedtls/md.h>
#include <mbedtls/sha256.h>

// Written by scripts/fav_bundle_prebuild.py from .ota_password. Gitignored;
// empty in CI builds, which turns this feature off.
#if __has_include("generated/ota_auth.h")
#include "generated/ota_auth.h"
#endif
#ifndef LAN_OTA_PASSWORD
#define LAN_OTA_PASSWORD ""
#endif

static lv_obj_t* s_label = nullptr;

static void showStatus(const char* text) {
    if (!s_label) {
        lv_obj_t* bg = lv_obj_create(lv_layer_top());
        lv_obj_remove_style_all(bg);
        lv_obj_set_size(bg, lv_pct(100), lv_pct(100));
        lv_obj_set_style_bg_color(bg, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(bg, LV_OPA_COVER, 0);
        s_label = lv_label_create(bg);
        lv_obj_set_style_text_color(s_label, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_text_font(s_label, &font_text_24, 0);
        lv_obj_set_style_text_align(s_label, LV_TEXT_ALIGN_CENTER, 0);
    }
    lv_label_set_text(s_label, text);
    lv_obj_center(s_label);
    lv_tick_inc(10);
    lv_refr_now(NULL);
}

// The sender looks for this text in the image, so a build for another board is
// refused before anything is sent.
#ifdef CONFIG_ESP32P4_SELECTS_REV_LESS_V3
#define LAN_OTA_REV ""
#else
#define LAN_OTA_REV "r3"
#endif
#define LAN_OTA_STR2(x) #x
#define LAN_OTA_STR(x)  LAN_OTA_STR2(x)
#define LAN_OTA_TAG     "SESP-LANOTA-BOARD="
static const char kBoard[] = LAN_OTA_TAG LAN_OTA_STR(SCREEN_SIZE) LAN_OTA_REV ";";

// ── Crypto ──────────────────────────────────────────────────────────────────
static void hmac(const char* msg, size_t len, uint8_t out[32]) {
    mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
                    (const uint8_t*)LAN_OTA_PASSWORD, strlen(LAN_OTA_PASSWORD),
                    (const uint8_t*)msg, len, out);
}

static void toHex(const uint8_t* in, size_t n, char* out) {
    for (size_t i = 0; i < n; i++) snprintf(out + i * 2, 3, "%02x", in[i]);
}

static bool sameText(const char* a, const char* b) {   // in constant time
    if (strlen(a) != strlen(b)) return false;
    uint8_t diff = 0;
    for (; *a; a++, b++) diff |= (uint8_t)(*a ^ *b);
    return diff == 0;
}

// SHA-256 in counter mode. The key is fresh for every offer. `offset` must be a
// multiple of 32, which LAN_OTA_CHUNK guarantees.
static_assert(LAN_OTA_CHUNK % 32 == 0, "the keystream advances in 32-byte blocks");
static void decrypt(const uint8_t key[32], uint32_t offset, uint8_t* buf, size_t n) {
    uint8_t in[36], ks[32];
    memcpy(in, key, 32);
    for (size_t i = 0; i < n; i++) {
        if (i % 32 == 0) {
            const uint32_t ctr = (offset + i) / 32;
            in[32] = ctr >> 24; in[33] = ctr >> 16; in[34] = ctr >> 8; in[35] = ctr;
            mbedtls_sha256(in, sizeof(in), ks, 0);
        }
        buf[i] ^= ks[i % 32];
    }
}

// ── Transfer ────────────────────────────────────────────────────────────────
struct Offer { IPAddress ip; uint16_t port; uint32_t size; char sha[65]; uint8_t key[32]; };

// Quiet everything that uses the network, and keep it quiet.
//
// Not otaStopTasks(): that one deletes and recreates network_mutex, which is
// only safe at boot, where the GitHub updater runs. Here the favourites art
// worker may be waiting on it. Taking the mutex and never giving it back stops
// every user of it without killing a task halfway through a request. Nothing
// has to be restored, because from here the panel always restarts.
static bool quietNetwork() {
    art_abort_download             = true;
    art_shutdown_requested         = true;
    lyrics_abort_requested         = true;
    lyrics_shutdown_requested      = true;
    clock_bg_shutdown_requested    = true;
    sonos_tasks_shutdown_requested = true;

    const uint32_t t0 = millis();
    bool held = false;
    while (!held && millis() - t0 < LAN_OTA_QUIET_MS) {
        esp_task_wdt_reset();
        held = xSemaphoreTake(network_mutex, pdMS_TO_TICKS(500)) == pdTRUE;
    }
    if (!held) return false;

    esp_task_wdt_reset();
    sonos.suspendTasks();   // up to 5s; its tasks can only be waiting by now
    esp_task_wdt_reset();

    if (xSemaphoreTake(ota_progress_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
        ota_in_progress = true;
        xSemaphoreGive(ota_progress_mutex);
    }
    WiFi.setSleep(false);
    Serial.printf("[LANOTA] Receiving; quiet after %lums, DMA %u\n",
                  (unsigned long)(millis() - t0), (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA));
    return true;
}

// Exactly n bytes, or false once nothing has arrived for LAN_OTA_STALL_MS.
static bool readFully(NetworkClient& c, uint8_t* buf, size_t n) {
    size_t got = 0;
    uint32_t last = millis();
    while (got < n) {
        esp_task_wdt_reset();
        if (c.available() > 0) {
            const int r = c.read(buf + got, n - got);
            if (r > 0) { got += r; last = millis(); continue; }
        } else if (!c.connected()) {
            return false;
        }
        if (millis() - last > LAN_OTA_STALL_MS) return false;
        delay(1);
    }
    return true;
}

// Returns nullptr once the new image is the boot image, or what went wrong.
static const char* receive(NetworkClient& c, const Offer& o) {
    // Then dark until the end. Writing flash switches off the cache the display
    // reads its picture through, so a lit screen flickers hard for the whole
    // minute and reads as a failing power supply; and the backlight is the
    // biggest draw left while the radio and the flash are busy.
    showStatus("Updating. The screen goes dark for about a minute.\nKeep the power on.");
    const uint32_t shownAt = millis();
    if (!quietNetwork())        return "the network stayed busy";
    if (!Update.begin(o.size))  return Update.errorString();
    while (millis() - shownAt < 4000) { esp_task_wdt_reset(); delay(50); }
    display_set_brightness(0);

    static uint8_t buf[LAN_OTA_CHUNK];
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
    const char* err = nullptr;
    int shown = -1;
    for (uint32_t at = 0; at < o.size && !err; ) {
        const size_t n = min((uint32_t)sizeof(buf), o.size - at);
        if (!readFully(c, buf, n)) { err = "the connection was lost"; break; }
        decrypt(o.key, at, buf, n);
        mbedtls_sha256_update(&sha, buf, n);
        if (Update.write(buf, n) != n) { err = Update.errorString(); break; }
        at += n;
        if (c.write((uint8_t)'k') != 1) { err = "the connection was lost"; break; }
        const int pct = (int)((uint64_t)at * 100 / o.size);
        if (pct / 10 != shown) {   // the log only: the screen is dark
            shown = pct / 10;
            Serial.printf("[LANOTA] %d%%\n", pct);
        }
    }
    uint8_t digest[32];
    char    hex[65];
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);
    toHex(digest, sizeof(digest), hex);
    if (!err && !sameText(hex, o.sha)) err = "the file arrived damaged";
    if (err) { Update.abort(); return err; }
    esp_task_wdt_reset();
    return Update.end() ? nullptr : Update.errorString();   // switches the boot slot
}

static void runUpdate(const Offer& o) {
    Serial.printf("[LANOTA] Offer of %u bytes from %s\n", (unsigned)o.size, o.ip.toString().c_str());
    NetworkClient c;
    if (!c.connect(o.ip, o.port, LAN_OTA_CONNECT_MS)) {
        Serial.println("[LANOTA] Could not connect back");   // nothing was stopped yet
        return;
    }
    c.setNoDelay(true);
    const char* err = receive(c, o);
    if (err) c.printf("E%s", err);
    else     c.write((uint8_t)'O');
    // Let the computer read that before the restart cuts the link: it closes first.
    const uint32_t t0 = millis();
    while (c.connected() && millis() - t0 < 3000) { esp_task_wdt_reset(); delay(10); }
    c.stop();

    Serial.printf("[LANOTA] %s - restarting\n", err ? err : "Installed");
    showStatus(err ? "Update failed. Restarting..." : "Restarting...");
    display_set_brightness(brightness_level > 0 ? brightness_level : 50);
    vTaskDelay(pdMS_TO_TICKS(err ? 2000 : 500));
    rebootNoteCause(err ? reboot_log::CAUSE_OTA_FAILED : reboot_log::CAUSE_OTA);
    ESP.restart();
}

// ── Invitations ─────────────────────────────────────────────────────────────
static NetworkUDP s_udp;
static char       s_cnonce[33] = "";
static char       s_pnonce[33] = "";   // ours; a new one for every computer nonce

static bool isHex(const char* s, size_t n) {
    if (strlen(s) != n) return false;
    for (; *s; s++) if (!isxdigit((unsigned char)*s)) return false;
    return true;
}

static void answerHello(const char* cnonce) {
    if (strcmp(cnonce, s_cnonce) != 0) {   // a repeat keeps the nonce it was given
        uint8_t r[16];
        esp_fill_random(r, sizeof(r));
        toHex(r, sizeof(r), s_pnonce);
        strlcpy(s_cnonce, cnonce, sizeof(s_cnonce));
    }
    char msg[256], elf[17];
    toHex(esp_app_get_description()->app_elf_sha256, 8, elf);
    const char* board = kBoard + sizeof(LAN_OTA_TAG) - 1;
    const int n = snprintf(msg, sizeof(msg), "SESP1 PANEL %s %s %.*s %s", s_cnonce, s_pnonce,
                           (int)strlen(board) - 1, board, elf);
    uint8_t mac[32];
    hmac(msg, n, mac);
    msg[n] = ' ';
    toHex(mac, sizeof(mac), msg + n + 1);
    s_udp.beginPacket(s_udp.remoteIP(), s_udp.remotePort());
    s_udp.write((const uint8_t*)msg, n + 65);
    s_udp.endPacket();
}

static bool readOffer(const char* msg, Offer& o) {
    char cn[33], pn[33], mac[65];
    unsigned port, size;
    int body = 0, end = 0;
    if (sscanf(msg, "SESP1 OFFER %32s %32s %u %u %64s%n %64s%n",
               cn, pn, &port, &size, o.sha, &body, mac, &end) != 6 || msg[end] != 0) return false;
    uint8_t want[32];
    char    hex[65];
    hmac(msg, body, want);
    toHex(want, sizeof(want), hex);
    if (!sameText(hex, mac)) { Serial.println("[LANOTA] Offer with a wrong password ignored"); return false; }
    if (!s_pnonce[0] || strcmp(cn, s_cnonce) != 0 || strcmp(pn, s_pnonce) != 0) return false;
    if (port == 0 || port > 65535 || size == 0) return false;
    o.ip = s_udp.remoteIP();
    o.port = port;
    o.size = size;
    char label[96];
    const int n = snprintf(label, sizeof(label), "SESP1 KEY %s %s", cn, pn);
    hmac(label, n, o.key);
    s_cnonce[0] = s_pnonce[0] = 0;   // each offer works once
    return true;
}

// An image on its trial minute must not be updated: the write would go over the
// very build it would roll back to.
static bool onTrial() {
    esp_ota_img_states_t st;
    const esp_partition_t* running = esp_ota_get_running_partition();
    return running && esp_ota_get_state_partition(running, &st) == ESP_OK &&
           st == ESP_OTA_IMG_PENDING_VERIFY;
}

void lanOtaTick() {
    if (sizeof(LAN_OTA_PASSWORD) <= 1) return;

    static uint32_t last = 0;
    static bool     listening = false;
    const uint32_t  now = millis();
    if (now - last < (listening ? LAN_OTA_POLL_MS : 1000)) return;
    last = now;

    if (!listening) {
        if (WiFi.status() != WL_CONNECTED || onTrial()) return;
        listening = s_udp.begin(LAN_OTA_PORT);   // tried again next time if it fails
        if (listening) Serial.printf("[LANOTA] Ready at %s\n", WiFi.localIP().toString().c_str());
        return;
    }
    for (int i = 0; i < 4 && s_udp.parsePacket() > 0; i++) {   // bounded: this is the UI task
        char msg[300];
        const int n = s_udp.read(msg, sizeof(msg) - 1);
        s_udp.clear();
        if (n <= 0) continue;
        msg[n] = 0;
        char  cnonce[34];
        Offer o;
        if (sscanf(msg, "SESP1 HELLO %33s", cnonce) == 1) {
            if (isHex(cnonce, 32)) answerHello(cnonce);
        } else if (readOffer(msg, o)) {
            runUpdate(o);
            return;
        }
    }
}
