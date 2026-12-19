/**
 * Favorites — a standalone grid of the household's Sonos Favorites with art.
 *
 * Not part of the settings shell: a header (back to the player, "All sources")
 * over a scrolling grid of square tiles. Tapping a tile plays it exactly as the
 * Sources > Favorites list does (browseActivateItem()).
 *
 * ── Caching ────────────────────────────────────────────────────────────────
 * Everything is cached on the "spiffs" flash partition (LittleFS), so the grid
 * comes up instantly with art, across reboots:
 *   /fav/list.xml     the last Browse("FV:2") DIDL; shown first, then refreshed
 *   /fav/<key>.565    each tile's art, already scaled: u16 w, u16 h, RGB565
 * plus an in-PSRAM copy of every thumbnail shown this boot. Underneath both
 * sits a bundle built into the firmware (fav_bundle.h): the favourites and
 * their thumbnails as they were when the firmware was built, so a fresh board
 * shows the grid with art before it has downloaded anything.
 *
 * ── Threads ────────────────────────────────────────────────────────────────
 * Flash writes must not run on a task whose stack is in PSRAM, and mainAppTask
 * is the only task on an internal stack. So the work splits:
 *   - a worker task (PSRAM stack) only downloads and decodes. It takes jobs
 *     from a queue and posts finished pixel buffers back;
 *   - the UI task does every LittleFS read and write, one file per timer tick
 *     so the screen never stalls, and owns the cache and the widgets.
 * The worker's network calls use the same envelope as nts.cpp: wait out the
 * art download and SDIO cooldowns, sdioPreWait(), network_mutex, a DMA floor
 * before TLS, and the drain timestamps afterwards.
 */

#include "ui_common.h"
#include "ui_network_guard.h"
#include "amber.h"
#include "amber_icons.h"
#include "ui_icons.h"
#include "fav_bundle.h"   // favourites + art bundled at build time
#include "stream_key.h"
#include "station_parse.h"   // the same station under another address
#include <LittleFS.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <JPEGDEC.h>

// stb_jpeg.cpp: progressive JPEGs (JPEGDEC can't). stb_png.cpp: every PNG here.
bool decodeJPEGProgressiveStb(const uint8_t* buf, size_t len, uint16_t** out, int* out_w, int* out_h);
bool decodePNGStb(const uint8_t* buf, size_t len, uint32_t bg, uint16_t** out, int* out_w, int* out_h,
                  uint32_t dark, uint32_t light);
#define PNG_STB_BG_AUTO 0xFFFFFFFFu
#define FAV_LOGO_LIGHT  0xEDE9E1   // warm white tile behind dark transparent logos

// ui_album_art.cpp
void scaleImageBilinear(uint16_t* src, int src_w, int src_h, int src_stride,
                        uint16_t* dst, int dst_w, int dst_h);

#define FAV_MAX        48
#define FAV_DIR        "/fav"
#define FAV_LIST_PATH  "/fav/list.xml"
#define FAV_DL_MAX     (640 * 1024)
#define FAV_URL_MAX    480
static const int FAV_TILE = SMIN(140);

// ── Storage ─────────────────────────────────────────────────────────────────
static bool fs_tried = false, fs_ok = false;

static bool favFs(void) {
    if (!fs_tried) {
        fs_tried = true;
        // formatOnFail: the partition has never held a filesystem on most boards,
        // so the first mount formats it (a few seconds, once).
        fs_ok = LittleFS.begin(true, "/littlefs", 10, "spiffs");
        if (fs_ok && !LittleFS.exists(FAV_DIR)) LittleFS.mkdir(FAV_DIR);
        Serial.printf("[FAV] Storage %s (%u/%u KB used)\n", fs_ok ? "mounted" : "UNAVAILABLE",
                      fs_ok ? (unsigned)(LittleFS.usedBytes() / 1024) : 0,
                      fs_ok ? (unsigned)(LittleFS.totalBytes() / 1024) : 0);
    }
    return fs_ok;
}

static uint32_t fnv1a(const String& s) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < s.length(); i++) { h ^= (uint8_t)s[i]; h *= 16777619u; }
    return h ? h : 1;
}

static void artPath(char* out, size_t n, uint32_t key) { snprintf(out, n, FAV_DIR "/%08lx.565", (unsigned long)key); }

// ── Art URL ─────────────────────────────────────────────────────────────────
static String urlDecode(const String& in) {
    String out;
    out.reserve(in.length());
    for (size_t i = 0; i < in.length(); i++) {
        char c = in[i];
        if (c == '%' && i + 2 < in.length() && isxdigit((unsigned char)in[i + 1]) && isxdigit((unsigned char)in[i + 2])) {
            char hex[3] = { in[i + 1], in[i + 2], 0 };
            out += (char)strtol(hex, nullptr, 16);
            i += 2;
        } else {
            out += c;
        }
    }
    return out;
}

// The URL actually fetched for a favourite's upnp:albumArtURI.
//  - relative /getaa paths are the speaker's own art proxy;
//  - sali.sonos.* "image?w=60&image=<url>" is only a redirect to <url> (it does
//    not resize), so go to <url> directly;
//  - TuneIn logos come in a 145px "q" variant, which is tile-sized already
//    (tile=false keeps the larger one, for the player).
static String favFetchUrl(const String& raw, bool tile = true) {
    String u = decodeHTMLEntities(raw);
    u.trim();
    if (u.length() == 0) return u;

    if (u.startsWith("/")) {
        SonosDevice* d = sonos.getCurrentDevice();
        if (!d) return "";
        u = "http://" + d->ip.toString() + ":1400" + u;
        if (u.indexOf("/getaa?") >= 0) u += "&maxWidth=300&maxHeight=300";
        return u;
    }

    if (u.indexOf("://sali.") >= 0) {
        int p = u.indexOf("image=");
        if (p >= 0) {
            int e = u.indexOf('&', p + 6);
            u = urlDecode(u.substring(p + 6, e < 0 ? u.length() : e));
        }
    }

    if (!tile) return u;
    if (u.indexOf("cdn-profiles.tunein.com") >= 0) u.replace("/logog.", "/logoq.");
    if (u.indexOf("cdn-radiotime-logos.tunein.com") >= 0) {
        int dot = u.lastIndexOf('.');
        if (dot >= 2 && u[dot - 1] == 'g' && isdigit((unsigned char)u[dot - 2])) u.setCharAt(dot - 1, 'q');
    }
    return u;
}

// ── Worker: download + decode (no flash access here) ────────────────────────
struct FavJob    { uint32_t key; char url[FAV_URL_MAX]; };
struct FavResult { uint32_t key; uint16_t* px; };   // px == nullptr: no art

static QueueHandle_t job_q = nullptr, result_q = nullptr;
static TaskHandle_t  worker = nullptr;
static StaticTask_t  worker_tcb;
static StackType_t*  worker_stack = nullptr;
#define FAV_WORKER_STACK (20 * 1024)

static uint8_t*  dl_buf = nullptr;

// Returns bytes read, 0 on a hard failure, -1 when the link was busy (retry).
static int favHttpGet(const String& url, bool tls) {
    // Never compete with the now-playing art, and respect the SDIO cooldowns.
    uint32_t waited = 0;
    for (;;) {
        const unsigned long now = millis();
        const bool busy =
            art_download_in_progress ||
            (last_network_end_ms      && now - last_network_end_ms      < SDIO_GENERAL_COOLDOWN_MS) ||
            (last_https_end_ms        && now - last_https_end_ms        < SDIO_HTTPS_COOLDOWN_MS)   ||
            (last_art_download_end_ms && now - last_art_download_end_ms < SDIO_HTTPS_COOLDOWN_MS);
        if (!busy) break;
        if (waited > 20000) return -1;
        vTaskDelay(pdMS_TO_TICKS(250));
        waited += 250;
    }
    if (tls && heap_caps_get_free_size(MALLOC_CAP_DMA) < LYRICS_MIN_FREE_DMA) return -1;
    if (!sdioPreWait("FAV", tls ? SDIO_WAIT_HTTPS_COOLDOWN : 0)) return -1;
    if (!network_mutex || xSemaphoreTake(network_mutex, pdMS_TO_TICKS(500)) != pdTRUE) return -1;

    int total = 0;
    {
        WiFiClient plain;
        WiFiClientSecure secure;
        if (tls) secure.setInsecure();          // same posture as lyrics, weather, NTS
        WiFiClient& client = tls ? (WiFiClient&)secure : plain;
        HTTPClient http;
        http.useHTTP10(true);                   // un-chunked, so the body is raw bytes
        http.setTimeout(8000);
        http.setConnectTimeout(6000);
        http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
        if (http.begin(client, url)) {
            http.setUserAgent("SonosESP/" FIRMWARE_VERSION);
            const int code = http.GET();
            if (code == HTTP_CODE_OK) {
                int len = http.getSize();
                if (len > FAV_DL_MAX) len = -2;  // too big: give up below
                if (len != -2) {
                    WiFiClient* s = http.getStreamPtr();
                    const uint32_t t0 = millis();
                    while (total < FAV_DL_MAX && (len < 0 || total < len) && millis() - t0 < 10000) {
                        int avail = s->available();
                        if (avail <= 0) {
                            if (!s->connected()) break;
                            vTaskDelay(pdMS_TO_TICKS(5));
                            continue;
                        }
                        int want = min(avail, FAV_DL_MAX - total);
                        int got = s->read(dl_buf + total, want);
                        if (got > 0) total += got;
                    }
                    if (len > 0 && total < len) total = 0;   // truncated
                }
            } else {
                Serial.printf("[FAV] HTTP %d for %s\n", code, url.c_str());
            }
            http.end();
        }
        client.stop();
    }
    if (tls) vTaskDelay(pdMS_TO_TICKS(SDIO_HTTPS_TCP_CLOSE_MS));
    last_network_end_ms = millis();
    if (tls) last_https_end_ms = millis();
    xSemaphoreGive(network_mutex);
    return total;
}

// Decoder scratch: one worker, so plain statics are enough.
static uint16_t* dec_out = nullptr;
static int       dec_w = 0, dec_h = 0;

static int favJpegDraw(JPEGDRAW* d) {
    for (int y = 0; y < d->iHeight; y++) {
        int dy = d->y + y;
        if (dy < 0 || dy >= dec_h || d->x >= dec_w) continue;
        int cw = min(d->iWidth, dec_w - d->x);
        memcpy(&dec_out[dy * dec_w + d->x], &d->pPixels[y * d->iWidth], cw * 2);
    }
    return 1;
}

// Full image -> FAV_TILE square (centre crop, bilinear). nullptr on failure.
static uint16_t* favDecode(uint8_t* buf, int len) {
    dec_out = nullptr; dec_w = dec_h = 0;
    if (len > 3 && buf[0] == 0xFF && buf[1] == 0xD8) {
        JPEGDEC* j = (JPEGDEC*)heap_caps_malloc(sizeof(JPEGDEC), MALLOC_CAP_SPIRAM);
        if (!j) return nullptr;
        new (j) JPEGDEC();
        bool progressive = false;
        if (j->openRAM(buf, len, favJpegDraw)) {
          // JPEGDEC only renders a progressive JPEG's 1/8-scale DC pass.
          progressive = j->getJPEGType() == JPEG_MODE_PROGRESSIVE;
          if (progressive) {
            j->close();
          } else {
            int w = j->getWidth(), h = j->getHeight();
            int s = 0;   // decode-time downscale, keeping both sides >= the tile
            while (s < 3 && (w >> (s + 1)) >= FAV_TILE && (h >> (s + 1)) >= FAV_TILE) s++;
            const int flags = s == 1 ? JPEG_SCALE_HALF : s == 2 ? JPEG_SCALE_QUARTER : s == 3 ? JPEG_SCALE_EIGHTH : 0;
            dec_w = (w + (1 << s) - 1) >> s;
            dec_h = (h + (1 << s) - 1) >> s;
            if (w > 0 && h > 0 && w <= 4096 && h <= 4096)
                dec_out = (uint16_t*)heap_caps_calloc((size_t)dec_w * dec_h, 2, MALLOC_CAP_SPIRAM);
            if (dec_out) {
                j->setPixelType(RGB565_LITTLE_ENDIAN);
                if (j->decode(0, 0, flags) != 1) { heap_caps_free(dec_out); dec_out = nullptr; }
            }
            j->close();
          }
        }
        j->~JPEGDEC();
        heap_caps_free(j);
        if (!dec_out && progressive && !decodeJPEGProgressiveStb(buf, len, &dec_out, &dec_w, &dec_h))
            dec_out = nullptr;
    } else if (len > 8 && buf[0] == 0x89 && buf[1] == 'P' && buf[2] == 'N' && buf[3] == 'G') {
        // stb rather than PNGdec: it reads interlaced PNGs (NTS's logos), and it
        // hands back alpha, so a logo's backdrop can be chosen for contrast -
        // a black logo on a transparent ground would vanish on the dark tile.
        if (!decodePNGStb(buf, len, PNG_STB_BG_AUTO, &dec_out, &dec_w, &dec_h, AMB_HEX_CARD, FAV_LOGO_LIGHT))
            dec_out = nullptr;
    }
    if (!dec_out) return nullptr;

    uint16_t* tile = (uint16_t*)heap_caps_malloc((size_t)FAV_TILE * FAV_TILE * 2, MALLOC_CAP_SPIRAM);
    if (tile) {
        const int side = min(dec_w, dec_h);
        const int ox = (dec_w - side) / 2, oy = (dec_h - side) / 2;
        scaleImageBilinear(dec_out + oy * dec_w + ox, side, side, dec_w, tile, FAV_TILE, FAV_TILE);
    }
    heap_caps_free(dec_out);
    dec_out = nullptr;
    return tile;
}

static void favWorker(void*) {
    static FavJob job;
    for (;;) {
        if (xQueueReceive(job_q, &job, portMAX_DELAY) != pdTRUE) continue;
        String url = job.url;
        uint16_t* px = nullptr;
        // Plain HTTP first: no TLS means no DMA pressure on the SDIO link. Fall
        // back to HTTPS only for hosts that refuse it (they answer with a 301).
        bool https = url.startsWith("https://");
        String plain = https ? "http://" + url.substring(8) : url;
        int n = favHttpGet(plain, false);
        if (n <= 0 && https) n = favHttpGet(url, true);
        if (n == -1) {
            // Link busy for a long stretch: put it back and try again later.
            vTaskDelay(pdMS_TO_TICKS(3000));
            xQueueSend(job_q, &job, 0);
            continue;
        }
        if (n > 0) px = favDecode(dl_buf, n);
        Serial.printf("[FAV] Art %s (%d bytes): %s\n", px ? "ok" : "FAILED", n, url.c_str());
        FavResult r = { job.key, px };
        xQueueSend(result_q, &r, portMAX_DELAY);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static bool favWorkerStart(void) {
    if (worker) return true;
    if (!dl_buf) dl_buf = (uint8_t*)heap_caps_malloc(FAV_DL_MAX, MALLOC_CAP_SPIRAM);
    if (!job_q)    job_q    = xQueueCreate(FAV_MAX, sizeof(FavJob));
    if (!result_q) result_q = xQueueCreate(8, sizeof(FavResult));
    if (!worker_stack) worker_stack = (StackType_t*)heap_caps_malloc(FAV_WORKER_STACK, MALLOC_CAP_SPIRAM);
    if (!dl_buf || !job_q || !result_q || !worker_stack) return false;
    worker = xTaskCreateStaticPinnedToCore(favWorker, "FavArt", FAV_WORKER_STACK / sizeof(StackType_t),
                                           nullptr, 1, worker_stack, &worker_tcb, 0);
    return worker != nullptr;
}

// ── Thumbnail cache (UI task only) ──────────────────────────────────────────
struct ArtEntry { uint32_t key; uint16_t* px; lv_image_dsc_t dsc; };
static ArtEntry art_cache[FAV_MAX];
static int      art_cache_n = 0;
static uint32_t art_missing[FAV_MAX];   // keys known to have no usable art this boot
static int      art_missing_n = 0;
static uint32_t art_inflight[FAV_MAX];  // keys queued to the worker
static int      art_inflight_n = 0;

static ArtEntry* artFind(uint32_t key) {
    for (int i = 0; i < art_cache_n; i++) if (art_cache[i].key == key) return &art_cache[i];
    return nullptr;
}
static bool keyIn(const uint32_t* a, int n, uint32_t k) { for (int i = 0; i < n; i++) if (a[i] == k) return true; return false; }
static void keyAdd(uint32_t* a, int* n, uint32_t k) { if (*n < FAV_MAX && !keyIn(a, *n, k)) a[(*n)++] = k; }
static void keyDel(uint32_t* a, int* n, uint32_t k) {
    for (int i = 0; i < *n; i++) if (a[i] == k) { a[i] = a[--(*n)]; return; }
}

// ── Screen state ────────────────────────────────────────────────────────────
struct FavItem {
    String   id, title, xml;
    bool     isContainer;
    uint32_t key;        // 0 = no art URL
    String   artUrl;     // fetch URL
    lv_obj_t* box;       // art square
    lv_obj_t* icon;      // placeholder glyph
    bool     attached;
};
static FavItem*  items = nullptr;      // PSRAM array of FAV_MAX
static int       item_n = 0;
static String    shown_didl;           // DIDL the grid was built from
static lv_obj_t* scr_fav = nullptr;
static lv_obj_t* grid = nullptr;
static lv_obj_t* lbl_state = nullptr;
static lv_timer_t* fav_timer = nullptr;
static bool      refresh_pending = false;
static bool      list_loaded = false;  // cached list read (or found absent) this boot
static int       scan_idx = 0;         // next item the art pass looks at

static void attachArt(FavItem& it, ArtEntry* e) {
    if (it.attached || !it.box) return;
    lv_obj_t* img = lv_image_create(it.box);
    lv_image_set_src(img, &e->dsc);
    lv_obj_center(img);
    lv_obj_set_clickable(img, false);
    if (it.icon) lv_obj_set_hidden(it.icon, true);
    it.attached = true;
}

static bool shelfUses(uint32_t key);   // the player's favourites row, below

static ArtEntry* cacheInsert(uint32_t key, uint16_t* px) {
    if (ArtEntry* e = artFind(key)) { heap_caps_free(px); return e; }
    if (art_cache_n >= FAV_MAX) {
        // Evict one that no current tile shows.
        for (int i = 0; i < art_cache_n; i++) {
            bool used = false;
            for (int k = 0; k < item_n; k++) if (items[k].key == art_cache[i].key) { used = true; break; }
            if (shelfUses(art_cache[i].key)) used = true;
            if (!used) { heap_caps_free(art_cache[i].px); art_cache[i] = art_cache[--art_cache_n]; break; }
        }
        if (art_cache_n >= FAV_MAX) { heap_caps_free(px); return nullptr; }
    }
    ArtEntry* e = &art_cache[art_cache_n++];
    memset(e, 0, sizeof(*e));
    e->key = key;
    e->px  = px;
    e->dsc.header.w      = FAV_TILE;
    e->dsc.header.h      = FAV_TILE;
    e->dsc.header.cf     = LV_COLOR_FORMAT_RGB565;
    e->dsc.header.stride = FAV_TILE * 2;
    e->dsc.data_size     = FAV_TILE * FAV_TILE * 2;
    e->dsc.data          = (const uint8_t*)px;
    return e;
}

static uint16_t* readArtFile(uint32_t key) {
    char path[32];
    artPath(path, sizeof(path), key);
    if (!LittleFS.exists(path)) return nullptr;
    File f = LittleFS.open(path, "r");
    if (!f) return nullptr;
    uint16_t hdr[2] = { 0, 0 };
    uint16_t* px = nullptr;
    if (f.read((uint8_t*)hdr, 4) == 4 && hdr[0] == FAV_TILE && hdr[1] == FAV_TILE) {
        px = (uint16_t*)heap_caps_malloc((size_t)FAV_TILE * FAV_TILE * 2, MALLOC_CAP_SPIRAM);
        if (px && f.read((uint8_t*)px, (size_t)FAV_TILE * FAV_TILE * 2) != (size_t)FAV_TILE * FAV_TILE * 2) {
            heap_caps_free(px);
            px = nullptr;
        }
    }
    f.close();
    if (!px) LittleFS.remove(path);   // wrong size (other panel) or corrupt: refetch
    return px;
}

// A thumbnail from the firmware bundle, matched on the URL we would fetch.
// Copied to PSRAM so it is owned like every other cache entry.
static uint16_t* bundledArt(const String& url) {
    if (FAV_BUNDLE_TILE != FAV_TILE || url.length() == 0) return nullptr;
    for (int i = 0; i < FAV_BUNDLE_COUNT; i++) {
        if (strcmp(FAV_BUNDLE_TILES[i].url, url.c_str()) != 0) continue;
        const size_t bytes = (size_t)FAV_TILE * FAV_TILE * 2;
        uint16_t* px = (uint16_t*)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
        if (px) memcpy(px, FAV_BUNDLE_TILES[i].px, bytes);
        return px;
    }
    return nullptr;
}

static void writeArtFile(uint32_t key, const uint16_t* px) {
    char path[32];
    artPath(path, sizeof(path), key);
    File f = LittleFS.open(path, "w");
    if (!f) return;
    uint16_t hdr[2] = { (uint16_t)FAV_TILE, (uint16_t)FAV_TILE };
    f.write((const uint8_t*)hdr, 4);
    f.write((const uint8_t*)px, (size_t)FAV_TILE * FAV_TILE * 2);
    f.close();
}

// ── Grid ────────────────────────────────────────────────────────────────────
static void favPressDbg(lv_event_t* e) {
    lv_event_code_t c = lv_event_get_code(e);
    Serial.printf("[FAV] tile %d %s\n", (int)(intptr_t)lv_event_get_user_data(e),
                  c == LV_EVENT_PRESSED ? "pressed" : c == LV_EVENT_PRESS_LOST ? "press lost" : "released");
}
static void favScrollDbg(lv_event_t*) { Serial.println("[FAV] list scroll began (tap cancelled)"); }

static void tileClicked(lv_event_t* e) {
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= item_n) return;
    // Nested favourites open in the Sources browser; make Favorites its root so
    // its Back arrow comes back here rather than to a stale container.
    browseSetRoot("FV:2", "Favorites");
    Serial.printf("[FAV] Tap: %s\n", items[i].title.c_str());
    browseActivateItem(items[i].id, items[i].xml, items[i].isContainer);
}

static const char* iconFor(const String& xml) {
    String cls = sonos.extractXML(xml, "upnp:class");
    String res = sonos.extractXML(xml, "res");
    if (cls.indexOf("audioBroadcast") >= 0 || res.indexOf("stream") >= 0 || xml.indexOf("radio") >= 0)
        return AMB_IC_RADIO;
    return AMB_IC_MUSIC;
}

// Parse a Browse("FV:2") DIDL into items[].
static void parseDidl(const String& didl) {
    for (int i = 0; i < item_n; i++) items[i].~FavItem();
    item_n = 0;
    int pos = 0;
    while (item_n < FAV_MAX) {
        int c = didl.indexOf("<container", pos), it = didl.indexOf("<item", pos);
        if (c < 0 && it < 0) break;
        bool isC = c >= 0 && (it < 0 || c < it);
        int start = isC ? c : it;
        int end = didl.indexOf(isC ? "</container>" : "</item>", start);
        if (end < 0) break;
        end += isC ? 12 : 7;
        String xml = didl.substring(start, end);
        pos = end;

        int idS = xml.indexOf("id=\"") + 4;
        FavItem* f = new (&items[item_n]) FavItem();
        f->id          = xml.substring(idS, xml.indexOf("\"", idS));
        f->title       = sonos.decodeHTML(sonos.extractXML(xml, "dc:title"));
        f->xml         = xml;
        f->isContainer = isC;
        f->artUrl      = favFetchUrl(sonos.extractXML(xml, "upnp:albumArtURI"));
        // "v2:" = thumbnail format version; bump to invalidate every cached tile.
        f->key         = f->artUrl.length() ? fnv1a("v2:" + f->artUrl) : 0;
        f->box = f->icon = nullptr;
        f->attached    = false;
        item_n++;
    }
}

static void buildGrid(void) {
    lv_obj_clean(grid);
    scan_idx = 0;
    if (item_n == 0) {
        lv_label_set_text(lbl_state, (list_loaded && !refresh_pending) ? "No favorites yet - add some in the Sonos app" : "Loading...");
        lv_obj_set_hidden(lbl_state, false);
        return;
    }
    lv_obj_set_hidden(lbl_state, true);
    for (int i = 0; i < item_n; i++) {
        FavItem& f = items[i];
        lv_obj_t* tile = lv_obj_create(grid);
        lv_obj_remove_style_all(tile);
        lv_obj_set_size(tile, FAV_TILE, FAV_TILE + SY(30));
        lv_obj_set_clickable(tile, true);
        lv_obj_set_scrollable(tile, false);
        lv_obj_set_style_opa(tile, LV_OPA_60, LV_STATE_PRESSED);
        lv_obj_add_event_cb(tile, tileClicked, LV_EVENT_CLICKED, (void*)(intptr_t)i);
        lv_obj_add_event_cb(tile, favPressDbg, LV_EVENT_PRESSED, (void*)(intptr_t)i);
        lv_obj_add_event_cb(tile, favPressDbg, LV_EVENT_PRESS_LOST, (void*)(intptr_t)i);
        lv_obj_add_event_cb(tile, favPressDbg, LV_EVENT_RELEASED, (void*)(intptr_t)i);

        f.box = lv_obj_create(tile);
        lv_obj_remove_style_all(f.box);
        lv_obj_set_size(f.box, FAV_TILE, FAV_TILE);
        lv_obj_set_style_bg_color(f.box, AMB_CARD, 0);
        lv_obj_set_style_bg_opa(f.box, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(f.box, SMIN(12), 0);
        lv_obj_set_style_clip_corner(f.box, true, 0);
        lv_obj_set_clickable(f.box, false);
        lv_obj_set_scrollable(f.box, false);

        f.icon = lv_label_create(f.box);
        lv_label_set_text(f.icon, iconFor(f.xml));
        lv_obj_set_style_text_font(f.icon, &font_icon_24, 0);
        lv_obj_set_style_text_color(f.icon, AMB_TEXT3, 0);
        lv_obj_center(f.icon);
        f.attached = false;

        lv_obj_t* name = lv_label_create(tile);
        lv_obj_set_width(name, FAV_TILE);
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
        lv_obj_set_height(name, lv_font_get_line_height(&font_text_14));
        lv_label_set_text(name, f.title.c_str());
        lv_obj_set_style_text_font(name, &font_text_14, 0);
        lv_obj_set_style_text_color(name, AMB_TEXT2, 0);
        lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(name, 0, FAV_TILE + SY(8));

        // Already in memory (an earlier visit, or the player's favourites
        // row): show it now rather than one tile per tick.
        if (f.key) if (ArtEntry* e = artFind(f.key)) attachArt(f, e);
    }
}

// Delete thumbnails no current favourite uses (removed favourites, or an older
// thumbnail format after the key's version salt changes). Once per boot.
static void pruneArtFiles(void) {
    static bool done = false;
    if (done || !favFs()) return;
    done = true;
    File dir = LittleFS.open(FAV_DIR);
    if (!dir || !dir.isDirectory()) return;
    String doomed[FAV_MAX];
    int n = 0;
    for (File f = dir.openNextFile(); f && n < FAV_MAX; f = dir.openNextFile()) {
        String name = f.name();                     // "<key>.565"
        f.close();
        if (!name.endsWith(".565")) continue;
        uint32_t key = strtoul(name.c_str(), nullptr, 16);
        bool used = false;
        for (int i = 0; i < item_n; i++) if (items[i].key == key) { used = true; break; }
        if (!used) doomed[n++] = String(FAV_DIR "/") + name;
    }
    dir.close();
    for (int i = 0; i < n; i++) LittleFS.remove(doomed[i]);
    if (n) Serial.printf("[FAV] Pruned %d stale thumbnail(s)\n", n);
}

static void showDidl(const String& didl) {
    shown_didl = didl;
    parseDidl(didl);
    buildGrid();
}

// One unit of work per tick, so nothing here blocks the UI for long.
static void favTick(lv_timer_t*) {
    // 1. Finished art from the worker: keep it, persist it, show it.
    FavResult r;
    if (result_q && xQueueReceive(result_q, &r, 0) == pdTRUE) {
        keyDel(art_inflight, &art_inflight_n, r.key);
        if (!r.px) { keyAdd(art_missing, &art_missing_n, r.key); return; }
        if (favFs()) writeArtFile(r.key, r.px);
        if (ArtEntry* e = cacheInsert(r.key, r.px))
            for (int i = 0; i < item_n; i++) if (items[i].key == r.key) attachArt(items[i], e);
        return;
    }

    if (lv_screen_active() != scr_fav) return;

    // 2. Cached list first (instant), then the live one.
    if (!list_loaded) {
        list_loaded = true;
        String didl;
        if (favFs() && LittleFS.exists(FAV_LIST_PATH)) {
            File f = LittleFS.open(FAV_LIST_PATH, "r");
            if (f) { didl = f.readString(); f.close(); }
        }
        // First boot (or a wiped cache): the list as it was at build time.
        if (!didl.length() && FAV_BUNDLE_DIDL[0]) didl = FAV_BUNDLE_DIDL;
        if (didl.length()) showDidl(didl);
        else buildGrid();
        return;
    }
    // 3. Art already on the device - memory, the firmware bundle, flash - for
    //    as many tiles as fit in ~20ms, before anything touches the network.
    //    Opening the screen used to run the blocking live-list Browse first and
    //    then attach one tile per 30ms tick, so it opened on blank squares.
    const uint32_t t0 = millis();
    bool local_left = false;
    for (int i = 0; i < item_n; i++) {
        FavItem& f = items[i];
        if (f.attached || !f.key || keyIn(art_missing, art_missing_n, f.key) ||
            keyIn(art_inflight, art_inflight_n, f.key)) continue;
        if (ArtEntry* e = artFind(f.key)) { attachArt(f, e); continue; }
        if (millis() - t0 > 20) { local_left = true; break; }
        uint16_t* px = bundledArt(f.artUrl);
        if (!px && favFs()) px = readArtFile(f.key);
        if (px) {
            if (ArtEntry* e = cacheInsert(f.key, px))
                for (int k = 0; k < item_n; k++) if (items[k].key == f.key) attachArt(items[k], e);
            continue;
        }
        // Not on the device: fetch it.
        if (favWorkerStart()) {
            FavJob j;
            j.key = f.key;
            strlcpy(j.url, f.artUrl.c_str(), sizeof(j.url));
            if (xQueueSend(job_q, &j, 0) == pdTRUE) keyAdd(art_inflight, &art_inflight_n, f.key);
        }
    }
    if (local_left) return;

    // 4. Then check the speaker for a changed list.
    if (refresh_pending) {
        refresh_pending = false;
        String didl = sonos.browseContent("FV:2", 0, 100);
        Serial.printf("[FAV] Browse FV:2 -> %d bytes%s\n", didl.length(),
                      didl == shown_didl ? " (unchanged)" : "");
        if (didl.length() && didl != shown_didl) {
            if (favFs()) {
                File f = LittleFS.open(FAV_LIST_PATH, "w");
                if (f) { f.print(didl); f.close(); }
            }
            showDidl(didl);
        } else if (!didl.length() && item_n == 0) {
            lv_label_set_text(lbl_state, "Couldn't load favorites");
        }
        if (didl.length()) pruneArtFiles();
        return;
    }
}

static void createFavoritesScreen(void) {
    if (!items) items = (FavItem*)heap_caps_calloc(FAV_MAX, sizeof(FavItem), MALLOC_CAP_SPIRAM);

    scr_fav = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(scr_fav, AMB_BG, 0);
    lv_obj_set_style_bg_opa(scr_fav, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(scr_fav, false);

    // Header: back to the player, title, and a way into every other source.
    lv_obj_t* back = lv_button_create(scr_fav);
    lv_obj_set_size(back, SMIN(44), SMIN(44));
    lv_obj_set_pos(back, SX(18), SY(14));
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(back, AMB_CARD, 0);
    lv_obj_set_style_border_width(back, 1, 0);
    lv_obj_set_style_border_color(back, AMB_BORDER, 0);
    lv_obj_set_style_shadow_width(back, 0, 0);
    lv_obj_set_ext_click_area(back, 10);
    lv_obj_add_event_cb(back, [](lv_event_t*) { lv_screen_load(scr_main); }, LV_EVENT_CLICKED, NULL);
    lv_obj_t* ico = lv_label_create(back);
    lv_label_set_text(ico, MDI_ARROW_LEFT);
    lv_obj_set_style_text_font(ico, &font_icon_24, 0);
    lv_obj_set_style_text_color(ico, AMB_TEXT, 0);
    lv_obj_center(ico);

    lv_obj_t* title = lv_label_create(scr_fav);
    lv_label_set_text(title, "Favorites");
    lv_obj_set_style_text_font(title, &font_text_24, 0);
    lv_obj_set_style_text_color(title, AMB_TEXT, 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, SX(76), SY(22));

    lv_obj_t* all = lv_button_create(scr_fav);
    lv_obj_set_size(all, LV_SIZE_CONTENT, SMIN(40));
    lv_obj_align(all, LV_ALIGN_TOP_RIGHT, -SX(18), SY(16));
    lv_obj_set_style_radius(all, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(all, AMB_CARD, 0);
    lv_obj_set_style_border_width(all, 1, 0);
    lv_obj_set_style_border_color(all, AMB_BORDER, 0);
    lv_obj_set_style_shadow_width(all, 0, 0);
    lv_obj_set_style_pad_hor(all, SX(16), 0);
    lv_obj_add_event_cb(all, [](lv_event_t*) { lv_screen_load(scr_sources); }, LV_EVENT_CLICKED, NULL);
    lv_obj_t* all_l = lv_label_create(all);
    lv_label_set_text(all_l, "All sources");
    lv_obj_set_style_text_font(all_l, &font_text_14, 0);
    lv_obj_set_style_text_color(all_l, AMB_TEXT2, 0);
    lv_obj_center(all_l);

    // Grid: centred columns of square tiles, scrolling vertically.
    grid = lv_obj_create(scr_fav);
    lv_obj_add_event_cb(grid, favScrollDbg, LV_EVENT_SCROLL_BEGIN, NULL);
    lv_obj_remove_style_all(grid);
    lv_obj_set_pos(grid, 0, SY(72));
    lv_obj_set_size(grid, DISPLAY_WIDTH, DISPLAY_HEIGHT - SY(72));
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(grid, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    const int gap  = SX(16);
    const int cols = max(1, (int)((DISPLAY_WIDTH - SX(24) + gap) / (FAV_TILE + gap)));
    const int side = (DISPLAY_WIDTH - (cols * FAV_TILE + (cols - 1) * gap)) / 2;
    lv_obj_set_style_pad_left(grid, side, 0);
    lv_obj_set_style_pad_right(grid, side, 0);
    lv_obj_set_style_pad_top(grid, SY(4), 0);
    lv_obj_set_style_pad_bottom(grid, SY(20), 0);
    lv_obj_set_style_pad_column(grid, gap, 0);
    lv_obj_set_style_pad_row(grid, SY(12), 0);
    lv_obj_set_scroll_dir(grid, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(grid, LV_SCROLLBAR_MODE_OFF);

    lbl_state = lv_label_create(scr_fav);
    lv_obj_set_style_text_font(lbl_state, &font_text_16, 0);
    lv_obj_set_style_text_color(lbl_state, AMB_TEXT3, 0);
    lv_obj_align(lbl_state, LV_ALIGN_CENTER, 0, SY(20));
    lv_label_set_text(lbl_state, "Loading...");

    fav_timer = lv_timer_create(favTick, 30, NULL);
}

// ── Player fallback: a favourite's art for the stream that is loaded ────────
// Radio favourites made from a bare stream URL carry no logo in their stream
// metadata, so a stopped or paused station has nothing for the player to show.
// The favourite it was started from does. Matched on a key that is equal for
// the favourite's <res> and what the speaker reports (include/stream_key.h):
// for a bare stream the speaker says x-rincon-mp3radio://http://host/path
// where the favourite says x-rincon-mp3radio://host/path; for a music
// service's station only the transport (media) URI names it, as the track URI
// is the stream the service resolved it to, so callers pass both.
static String streamKey(const String& raw) {
    char buf[256];
    streamkey::make(decodeHTMLEntities(raw).c_str(), buf, sizeof(buf));
    return String(buf);
}

// The favourites list for lookups from the player: what the grid has shown,
// else the flash copy (read once), else the bundle. Re-checked at most every
// 10s while empty. Sets *changed when the text it returns is new.
static uint32_t fav_didl_gen = 0;   // bumps whenever favLookupDidl's text changes

static const String& favLookupDidl(bool* changed) {
    static String didl;
    static uint32_t didl_from_ms = 0;
    *changed = false;
    if (shown_didl.length() && shown_didl != didl) { didl = shown_didl; *changed = true; fav_didl_gen++; }
    else if (!didl.length() && (didl_from_ms == 0 || millis() - didl_from_ms > 10000)) {
        didl_from_ms = millis() | 1;
        if (favFs() && LittleFS.exists(FAV_LIST_PATH)) {
            File f = LittleFS.open(FAV_LIST_PATH, "r");
            if (f) { didl = f.readString(); f.close(); }
        }
        if (!didl.length() && FAV_BUNDLE_DIDL[0]) didl = FAV_BUNDLE_DIDL;
        *changed = didl.length() > 0;
        if (*changed) fav_didl_gen++;
    }
    return didl;
}

// Walks the <item>s of a favourites DIDL. fn(start, end, resStart, resEnd)
// returns false to stop. Containers (playlists) are skipped: neither caller
// wants them.
template <typename F>
static void forEachFavItem(const String& didl, F fn) {
    int pos = 0;
    while (true) {
        int s = didl.indexOf("<item", pos);
        if (s < 0) break;
        int e = didl.indexOf("</item>", s);
        if (e < 0) break;
        pos = e + 7;
        int r = didl.indexOf("<res", s);
        if (r < 0 || r > e) continue;
        r = didl.indexOf('>', r);
        int re = didl.indexOf("</res>", r);
        if (r < 0 || re < 0 || re > e) continue;
        if (!fn(s, e + 7, r + 1, re)) break;
    }
}

// The favourite holding the station that plays: the one whose <res> matches
// the media URI, else the track URI, else one for the same known station under
// another address (FIP's bare stream, with a Radio France favourite). False when
// none does.
static bool favFind(const String& didl, const String& media, const String& track, int* s0, int* e0) {
    const String wantMedia = streamKey(media), wantTrack = streamKey(track);
    if (!wantMedia.length() && !wantTrack.length()) return false;
    const station::Station* wantSt = station::find(media.c_str(), track.c_str());
    int ts = -1, te = -1, ss = -1, se = -1;
    bool hit = false;
    forEachFavItem(didl, [&](int s, int e, int rs, int re) {
        const String k = streamKey(didl.substring(rs, re));
        if (wantMedia.length() && k == wantMedia) { *s0 = s; *e0 = e; hit = true; return false; }
        if (ts < 0 && wantTrack.length() && k == wantTrack) { ts = s; te = e; }
        if (wantSt && ss < 0 &&
            station::find(decodeHTMLEntities(didl.substring(rs, re)).c_str()) == wantSt) { ss = s; se = e; }
        return true;
    });
    if (hit) return true;
    if (ts < 0) { ts = ss; te = se; }
    if (ts < 0) return false;
    *s0 = ts; *e0 = te;
    return true;
}

// The favourite's own name for the station playing, or "". UI task only.
String favoriteTitleForUri(const String& mediaUri, const String& uri) {
    static String last_uri, last_title;
    static uint32_t last_gen = 0;
    if (uri.length() == 0 && mediaUri.length() == 0) return "";
    bool changed;
    const String& didl = favLookupDidl(&changed);
    const String both = mediaUri + "\n" + uri;
    if (both == last_uri && fav_didl_gen == last_gen) return last_title;
    last_uri = both;
    last_gen = fav_didl_gen;
    last_title = "";
    int s, e;
    if (favFind(didl, mediaUri, uri, &s, &e))
        last_title = sonos.decodeHTML(sonos.extractXML(didl.substring(s, e), "dc:title"));
    return last_title;
}

String favoriteArtForUri(const String& mediaUri, const String& uri) {
    static String last_uri, last_art;
    if (uri.length() == 0 && mediaUri.length() == 0) return "";
    bool changed;
    const String& didl = favLookupDidl(&changed);
    const String both = mediaUri + "\n" + uri;
    if (!changed && both == last_uri) return last_art;

    last_uri = both;
    last_art = "";
    int s, e;
    if (favFind(didl, mediaUri, uri, &s, &e)) {
        int a = didl.indexOf("<upnp:albumArtURI>", s);
        if (a >= 0 && a < e) {
            a += 18;
            int ae = didl.indexOf("</upnp:albumArtURI>", a);
            if (ae >= 0 && ae < e) last_art = favFetchUrl(didl.substring(a, ae), false);
        }
    }
    return last_art;
}

// Radio "skip": play the favourite station before/after the one on air, in the
// favourites' own order, wrapping. Only streams count (radio favourites), so
// skipping from a station never lands on a playlist. Returns false when the
// current stream is not a favourite and there is nothing sensible to step to.
static bool isStreamRes(const String& res) {
    return res.startsWith("x-rincon-mp3radio:") || res.startsWith("x-sonosapi-stream:") ||
           res.startsWith("x-sonosapi-radio:")  || res.startsWith("x-sonosapi-hls:") ||
           res.startsWith("aac:")               || res.startsWith("hls-radio:");
}

bool favoriteStep(const String& mediaUri, const String& uri, int dir) {
    bool changed;
    const String& didl = favLookupDidl(&changed);
    int curS = -1, curE;
    if (!favFind(didl, mediaUri, uri, &curS, &curE)) curS = -1;
    int starts[FAV_MAX], ends[FAV_MAX], n = 0, cur = -1;
    forEachFavItem(didl, [&](int s, int e, int rs, int re) {
        String res = decodeHTMLEntities(didl.substring(rs, re));
        if (!isStreamRes(res)) return true;
        if (s == curS) cur = n;
        starts[n] = s; ends[n] = e; n++;
        return n < FAV_MAX;
    });
    if (n == 0) return false;
    int next = cur < 0 ? (dir > 0 ? 0 : n - 1) : (cur + dir + n) % n;
    if (n == 1 && cur == 0) return false;
    String xml = didl.substring(starts[next], ends[next]);
    int idS = xml.indexOf("id=\"") + 4;
    String id = xml.substring(idS, xml.indexOf("\"", idS));
    Serial.printf("[FAV] Station %s: %s\n", dir > 0 ? "next" : "prev",
                  sonos.decodeHTML(sonos.extractXML(xml, "dc:title")).c_str());
    browseActivateItem(id, xml, false);
    return true;
}

// ── Player shelf: a row of favourite tiles (Glass, while paused) ────────────
// Same thumbnails as the grid (bundle, then flash cache), copied so the row
// owns them: the grid's cache can evict an entry the row still shows. Tiles
// with no thumbnail yet show their name. Rebuilt only when the list or the
// station on air changes; the one on air is left out.
#define SHELF_MAX 24
struct ShelfTile { String id, xml; uint32_t key; const lv_image_dsc_t* dsc; };
static ShelfTile shelf_tiles[SHELF_MAX];
static int       shelf_n = 0;
static uint32_t  shelf_gen = 0;
static String    shelf_key = "\x01";
static lv_obj_t* shelf_row = nullptr;

static void shelfTileClicked(lv_event_t* e) {
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= shelf_n) return;
    Serial.printf("[FAV] Shelf tap: %s\n",
                  sonos.decodeHTML(sonos.extractXML(shelf_tiles[i].xml, "dc:title")).c_str());
    browseActivateItem(shelf_tiles[i].id, shelf_tiles[i].xml, false);
}

static bool shelfUses(uint32_t key) {
    for (int i = 0; i < shelf_n; i++) if (shelf_tiles[i].key == key) return true;
    return false;
}

static void shelfClear(void) {
    if (shelf_row) lv_obj_clean(shelf_row);
    for (int i = 0; i < shelf_n; i++) {   // pixels belong to art_cache
        shelf_tiles[i].~ShelfTile();
        new (&shelf_tiles[i]) ShelfTile();
    }
    shelf_n = 0;
}

void favShelfForget(void) {   // the row's screen is being deleted
    shelf_row = nullptr;
    shelfClear();
    shelf_key = "\x01";
}

int favShelfRefresh(lv_obj_t* row, const String& uri, int n, int tile, bool labels) {
    if (n > SHELF_MAX) n = SHELF_MAX;
    bool changed;
    const String& didl = favLookupDidl(&changed);
    const String key = streamKey(uri);
    if (row == shelf_row && fav_didl_gen == shelf_gen && key == shelf_key) return shelf_n;

    if (row != shelf_row) { shelf_row = row; shelf_n = 0; }   // old row's objects are gone
    shelfClear();
    shelf_gen = fav_didl_gen;
    shelf_key = key;

    forEachFavItem(didl, [&](int s, int e, int rs, int re) {
        if (key.length() && streamKey(didl.substring(rs, re)) == key) return true;
        ShelfTile& t = shelf_tiles[shelf_n];
        t.xml = didl.substring(s, e);
        int idS = t.xml.indexOf("id=\"") + 4;
        t.id  = t.xml.substring(idS, t.xml.indexOf("\"", idS));
        String art = favFetchUrl(sonos.extractXML(t.xml, "upnp:albumArtURI"));
        // Through the Favorites screen's cache, so what this row loads is
        // already in memory when that screen opens.
        t.key = art.length() ? fnv1a("v2:" + art) : 0;
        t.dsc = nullptr;
        if (t.key) {
            ArtEntry* e = artFind(t.key);
            if (!e) {
                uint16_t* px = bundledArt(art);
                if (!px && favFs()) px = readArtFile(t.key);
                if (px) e = cacheInsert(t.key, px);
            }
            if (e) t.dsc = &e->dsc;
        }
        shelf_n++;
        return shelf_n < n;
    });

    for (int i = 0; i < shelf_n; i++) {
        ShelfTile& t = shelf_tiles[i];
        lv_obj_t* parent = row;
        if (labels) {
            // Tile above, name below; the column is the tap target.
            lv_obj_t* col = lv_obj_create(row);
            lv_obj_remove_style_all(col);
            lv_obj_set_size(col, tile, LV_SIZE_CONTENT);
            lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_style_pad_row(col, SMIN(6), 0);
            lv_obj_set_scrollable(col, false);
            parent = col;
        }
        lv_obj_t* cell = lv_obj_create(parent);
        lv_obj_remove_style_all(cell);
        lv_obj_set_size(cell, tile, tile);
        lv_obj_set_style_radius(cell, SMIN(12), 0);
        lv_obj_set_style_clip_corner(cell, true, 0);
        lv_obj_set_style_bg_color(cell, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_bg_opa(cell, LV_OPA_20, 0);
        lv_obj_set_style_opa(cell, LV_OPA_60, LV_STATE_PRESSED);
        lv_obj_set_scrollable(cell, false);
        lv_obj_set_clickable(cell, true);
        lv_obj_add_event_cb(cell, shelfTileClicked, LV_EVENT_CLICKED, (void*)(intptr_t)i);
        lv_obj_add_event_cb(cell, favPressDbg, LV_EVENT_PRESSED, (void*)(intptr_t)i);
        lv_obj_add_event_cb(cell, favPressDbg, LV_EVENT_PRESS_LOST, (void*)(intptr_t)i);
        lv_obj_add_event_cb(cell, favPressDbg, LV_EVENT_RELEASED, (void*)(intptr_t)i);
        if (t.dsc) {
            lv_obj_t* img = lv_image_create(cell);
            lv_image_set_src(img, t.dsc);
            lv_image_set_scale(img, (LV_SCALE_NONE * tile) / FAV_TILE);
            lv_obj_set_size(img, tile, tile);
            lv_image_set_inner_align(img, LV_IMAGE_ALIGN_CENTER);
            lv_obj_center(img);
            lv_obj_set_clickable(img, false);
        } else {
            lv_obj_t* l = lv_label_create(cell);
            lv_label_set_text(l, sonos.decodeHTML(sonos.extractXML(t.xml, "dc:title")).c_str());
            lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
            lv_obj_set_width(l, tile - SMIN(10));
            lv_obj_set_style_text_font(l, &font_text_12, 0);
            lv_obj_set_style_text_color(l, lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_center(l);
        }
        if (labels) {
            lv_obj_t* name = lv_label_create(parent);
            lv_label_set_text(name, sonos.decodeHTML(sonos.extractXML(t.xml, "dc:title")).c_str());
            lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
            lv_obj_set_size(name, tile, lv_font_get_line_height(&font_text_12));
            lv_obj_set_style_text_font(name, &font_text_12, 0);
            lv_obj_set_style_text_color(name, lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_text_opa(name, LV_OPA_60, 0);
        }
    }
    return shelf_n;
}

void openFavorites(void) {
    if (!scr_fav) createFavoritesScreen();
    refresh_pending = true;   // show what we have, then check the speaker
    lv_obj_scroll_to_y(grid, 0, LV_ANIM_OFF);
    lv_screen_load(scr_fav);
}
