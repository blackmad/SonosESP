/**
 * "Amber" player theme — artboard 1a of "SonosESP Amber".
 *
 * A flat two-column panel: artwork edge to edge down the left with a shelf
 * beneath it, and every control permanently visible on the right. Nothing here
 * tints from the album; the ground is fixed (THEME_BG_FLAT) and gold is the only
 * action colour.
 *
 * ── What the canvas changed, and why it is built this way ──────────────────
 *   - Artwork runs to the panel edges: no margin, no rounded card floating on
 *     black. The registry row therefore places it at the origin at 344 square.
 *   - The title WRAPS to two lines and ellipsises rather than side-scrolling.
 *     The other themes use LV_LABEL_LONG_SCROLL_CIRCULAR, which walks a long
 *     title past the edge forever; the canvas note calls that out specifically.
 *   - Lyrics live in the artwork column's shelf instead of taking the screen, so
 *     the transport never disappears behind a lyric.
 *   - The shelf shows Next-up OR lyrics, never both — see shelfSwapCb().
 *
 * ── Grid (800x480 design space, wrapped in SX/SY/SMIN) ──────────────────────
 *   left column   x   0 .. 344   artwork 344 square at the origin
 *   shelf         y 344 .. 480   next-up / lyrics
 *   right column  x 370 .. 778
 *   transport     y 288, 78 tall, space-between across the column
 *
 * CONTRACT (ui_theme.h): a builder MUST assign every player widget global —
 * updateUI() and the line-in/TV handlers dereference them without null checks.
 * Widgets this layout does not show are created and parked off-canvas.
 */

#include "ui_common.h"
#include "ui_battery.h"
#include "lyrics.h"
#include "ui_icons.h"
#include "ui_theme.h"
#include "ui_fonts.h"
#include "amber_icons.h"
#include "amber.h"
#include "ui_sleep_button.h"   // the sleep timer, shared with the other players
#include "clock_screen.h"      // clock_12h, for the shelf clock (#199)
#include <time.h>
#include <ctype.h>

// ── Grid ────────────────────────────────────────────────────────────────────
// Glass ("wide") moves the controls up beside a smaller cover and gives the
// whole bottom of the screen to the shelf. The geometry below therefore reads
// g_glass at each use; it is only ever set by the two builders.
static bool g_glass = false;
static void glassLayout(void);
#define GL_TILE       128                // Glass: favourite tile edge

#define AP_ART        344                  // artwork column width AND art edge
#define AP_ART_C      (g_glass ? 154 : AP_ART / 2)   // centre of the cover
#define AP_SHELF_Y    (g_glass ? 308 : AP_ART)       // Amber 344
#define AP_SHELF_H    (480 - AP_SHELF_Y)             // Amber 136, Glass 168
#define AP_SHELF_W    (g_glass ? 800 : AP_ART)       // Glass: edge to edge
#define AP_SHELF_PAD  (g_glass ? 28 : 20)

#define AP_R          (g_glass ? 308 : 370) // right column content origin
#define AP_RIGHT      (g_glass ? 772 : 778)
#define AP_RW         (AP_RIGHT - AP_R)    // 408

// 52px header controls (were 44): easier to hit on the 4". Same centre line
// as before (y 40). Three chips now the queue button is gone, so the room
// pill comes out wider than it was (224 vs 190).
#define AP_HEAD_Y     (g_glass ? 28 : 14)
#define AP_HEAD_H     (g_glass ? 44 : 52)
#define AP_HEAD_GAP   8                    // between the chips
#define AP_HEAD_CHIPS 3                    // party, favorites, settings
#define AP_PILL_W     (AP_RW - AP_HEAD_CHIPS * AP_HEAD_H - (AP_HEAD_CHIPS - 1) * AP_HEAD_GAP - 12)
// 80, not 92 (issue #159 -> #151). The artist line sat 22px above a title
// whose font is 35px tall, leaving 7px of real clearance on the 4" - and LVGL
// leaves a LONG_DOT label's TOP unclipped by design ("extra draw area to not
// clip characters with italic, handwritten and other less standard fonts",
// lv_label.c), so the title can paint upward into that gap.
//
// The old SonosESP theme never showed this: it steps title -> artist by 44px
// and puts the small text BELOW the large one. Amber inverted the order and
// tightened the step, so it has been running on luck.
//
// The room pill ended at 62 then, so there were 30px of dead space above the
// artist and 7px below it. Moving up 12 spent some of the former on the
// latter: clearance went 7px -> 19px on the 4", 9px -> 24px on the 7". The
// header now ends at 66 (52px controls), leaving the pill a 14px gap.
#define AP_ARTIST_Y   (g_glass ? 72 : 80)
#define AP_TITLE_Y    (g_glass ? 84 : 114)
#define AP_TITLE_H    (g_glass ? 42 : 78)
#define AP_ALBUM_Y    (g_glass ? 130 : 198)
#define AP_PROG_Y     (g_glass ? 158 : 230)
#define AP_TIME_Y     (g_glass ? 168 : 244)
#define AP_CTRL_Y     (g_glass ? 186 : 288)
#define AP_CTRL_H     78
#define AP_VOL_Y      (g_glass ? 274 : 404)   // Glass: row sits on the cover's foot, 280

static lv_obj_t* g_art_box = nullptr;   // Glass: rounded, clipped frame around img_album
static lv_obj_t* ap_shelf_fav  = nullptr;   // Glass: favourite tiles while paused
static lv_obj_t* ap_shelf_next = nullptr;   // the "NEXT" block
static lv_obj_t* ap_next_rule  = nullptr;   // the hairline after "NEXT"
static lv_obj_t* ap_shelf_qr_box = nullptr; // NTS: light card holding the QR
static lv_obj_t* ap_shelf_qr   = nullptr;
static char      ap_qr_url[128] = "";      // what ap_shelf_qr encodes
static lv_obj_t* ap_lyric_slot = nullptr;   // the lyrics overlay's wrapper
static lv_obj_t* ap_lyric_cur  = nullptr;   // the current line, auto-fitted
static lv_timer_t* ap_shelf_timer = nullptr;

// ── Shelf clock (#199) ──────────────────────────────────────────────────────
// A third, mutually exclusive occupant of the shelf. Built unconditionally and
// parked hidden so the Settings toggle takes effect on the next 200ms tick
// without rebuilding the screen.
static lv_obj_t* ap_shelf_clock = nullptr;
static lv_obj_t* ap_clk_time    = nullptr;
static lv_obj_t* ap_clk_ampm    = nullptr;
static lv_obj_t* ap_clk_date    = nullptr;
static lv_obj_t* ap_clk_sec     = nullptr;
static lv_obj_t* ap_clk_wx      = nullptr;   // the weather column, hidden when stale
static lv_obj_t* ap_clk_wx_icon = nullptr;
static lv_obj_t* ap_clk_wx_temp = nullptr;
static void shelfClockTick(void);


// Defined below, next to the reasoning for it; used by shelfSwapCb() above it.
static void spFitLyric(lv_obj_t* lbl, const char* text);

// ── Shelf ownership ─────────────────────────────────────────────────────────
// The canvas shows Next-up and the lyrics as mutually exclusive occupants of the
// same shelf (`shelfNext: !s.lyrics`), but nothing in the project broadcasts a
// "lyrics became visible" event: setLyricsVisible() just toggles the overlay's
// hidden flag, and updateUI() independently toggles the four lbl_next_* widgets.
// Polling the overlay's flag is the only way to reconcile the two without
// reaching into lyrics.cpp or updateUI(), both of which every other theme shares.
// 200ms is far below the rate either side actually changes.
static void shelfSwapCb(lv_timer_t*) {
    if (!ap_shelf_next || !ap_lyric_slot) return;

    // The clock takes the WHOLE shelf when it is on - it replaces Next-up and
    // the lyrics both, which is the point of it (#199). Checked before either,
    // so neither can claim the space back on a later tick.
    if (ap_shelf_clock && amber_shelf_clock) {
        lv_obj_set_hidden(ap_shelf_clock, false);
        lv_obj_set_hidden(ap_shelf_next,  true);
        lv_obj_set_hidden(ap_lyric_slot,  true);
        shelfClockTick();
        return;
    }
    if (ap_shelf_clock) lv_obj_set_hidden(ap_shelf_clock, true);

    glassLayout();

    // Glass: nothing loaded means no position to show - drop the bar and the
    // two zero clocks rather than draw "0:00 / -0:00". Radio mode owns them
    // while a station is on.
    if (g_glass && !radioModeActive()) {
        const bool idle = ui_title.isEmpty();
        if (slider_progress)    lv_obj_set_hidden(slider_progress, idle);
        if (lbl_time)           lv_obj_set_hidden(lbl_time, idle);
        if (lbl_time_remaining) lv_obj_set_hidden(lbl_time_remaining, idle);
    }

    // Glass: while paused, or on a station with nothing else to show there,
    // the shelf offers other favourites - one tap to switch.
    if (ap_shelf_fav) {
        lv_obj_t* lyr0 = lv_obj_get_child(ap_lyric_slot, 0);
        const bool lyrics_on = lyr0 && !lv_obj_is_hidden(lyr0);
        const bool want = !lyrics_on && !ap_qr_url[0] && (!ui_playing || radioModeActive());
        int shown = 0;
        if (want) {
            String uri;
            SonosDevice* d = sonos.getCurrentDevice();
            if (d && xSemaphoreTake(sonos.getDeviceMutex(), pdMS_TO_TICKS(20))) {
                uri = d->currentURI;
                xSemaphoreGive(sonos.getDeviceMutex());
            }
            shown = favShelfRefresh(ap_shelf_fav, uri, 24, SMIN(GL_TILE), false);
        }
        lv_obj_set_hidden(ap_shelf_fav, shown == 0);
        if (shown) {
            lv_obj_set_hidden(ap_shelf_next, true);
            return;
        }
    }
    lv_obj_set_hidden(ap_lyric_slot, false);

    lv_obj_t* lyr = lv_obj_get_child(ap_lyric_slot, 0);
    const bool lyrics_showing = lyr && !lv_obj_is_hidden(lyr);
    if (lyrics_showing) lv_obj_set_hidden(ap_shelf_next, true);
    else                lv_obj_set_hidden(ap_shelf_next, false);

    // Refit when the line changes. Compared by content rather than by index so a
    // repeated line (choruses repeat) does not re-measure, and a track change
    // that lands on the same index does.
    if (!lyrics_showing || !ap_lyric_cur) return;
    static String last;
    const char* cur = lyricsCurrentText();
    if (cur && last != cur) {
        last = cur;
        spFitLyric(ap_lyric_cur, cur);
    }
}

// ── Shelf clock tick (#199) ─────────────────────────────────────────────────
// Driven from shelfSwapCb, so it inherits that timer's 200ms rather than adding
// a second one. getLocalTime() is called with a ZERO timeout: this runs on the
// LVGL task, which is the watchdog-subscribed one, and the blocking form would
// park the whole UI for its timeout every tick before NTP has synced.
static void shelfClockTick(void) {
    if (!ap_clk_time) return;

    static int last_min = -1;
    static int last_day = -1;

    struct tm t;
    if (!getLocalTime(&t, 0)) {
        if (last_min != -1) {              // only repaint on the transition
            lv_label_set_text(ap_clk_time, "--:--");
            if (ap_clk_ampm) lv_label_set_text(ap_clk_ampm, "");
            if (ap_clk_date) lv_label_set_text(ap_clk_date, "WAITING FOR TIME");
            last_min = -1;
            last_day = -1;
        }
        if (ap_clk_sec) lv_obj_set_width(ap_clk_sec, 1);
        return;
    }

    char buf[64];

    if (t.tm_min != last_min) {
        last_min = t.tm_min;
        strftime(buf, sizeof(buf), clock_12h ? "%I:%M" : "%H:%M", &t);
        // 12h drops the leading zero - "9:05", not "09:05". 24h keeps it, since
        // a 24-hour clock without it reads as a typo.
        const char* shown = (clock_12h && buf[0] == '0') ? buf + 1 : buf;
        lv_label_set_text(ap_clk_time, shown);

        if (ap_clk_ampm) {
            if (clock_12h) {
                strftime(buf, sizeof(buf), "%p", &t);
                lv_label_set_text(ap_clk_ampm, buf);
            } else {
                lv_label_set_text(ap_clk_ampm, "");
            }
        }
    }

    if (ap_clk_date && t.tm_yday != last_day) {
        last_day = t.tm_yday;
        // "%-d" is not portable to newlib, so the zero-padded day stays and the
        // whole string is uppercased in place - same as amberFaceTick().
        strftime(buf, sizeof(buf), "%A %d %B", &t);
        for (char* c = buf; *c; c++) *c = (char)toupper((unsigned char)*c);
        lv_label_set_text(ap_clk_date, buf);
    }

    // ── Weather ─────────────────────────────────────────────────────────────
    // Re-read every tick rather than cached: clockBgTask writes these from
    // another task whenever the screensaver is up, so there is no event to hang
    // a refresh off, and relabelling two short strings at 5Hz costs nothing
    // next to the 48px digits above.
    if (ap_clk_wx) {
        // Keep the data coming without the screensaver. Rate-limited inside,
        // and we are on the LVGL task here, which is what it requires.
        clockRequestWeatherRefresh();

        const bool have_wx = clock_weather_enabled && clock_wx_valid;
        lv_obj_set_hidden(ap_clk_wx, !have_wx);
        if (have_wx) {
            // amberSky(), NOT wmoGlyph(). The lv_font_amber_wx_* faces carry
            // exactly three glyphs, at U+E000..U+E002. wmoGlyph() returns
            // Weather-Icons codepoints at U+F0xx, which live in a different
            // font entirely — pairing the two renders a tofu box, which is
            // precisely what the first cut of this did. It also keeps the
            // player's sky icon identical to the Amber screensaver face.
            lv_label_set_text(ap_clk_wx_icon, amberSky(clock_wx_wmo));
            // Bare degree, no C/F suffix: clock_wx_temp is already in the unit
            // the user picked (Open-Meteo is queried with it), and the Amber
            // face prints "18°" the same way.
            lv_label_set_text_fmt(ap_clk_wx_temp, "%d°", clock_wx_temp);
        }
    }

    // +1 so the bar is full on :59 rather than one step short of the minute.
    if (ap_clk_sec) {
        const int32_t w = SX(AP_SHELF_W - AP_SHELF_PAD * 2) * (t.tm_sec + 1) / 60;
        lv_obj_set_width(ap_clk_sec, w > 1 ? w : 1);
    }
}

// ── Fitting the lyric to its box ────────────────────────────────────────────
// A lyric line is whatever the songwriter wrote — "Now I see your thinned face at
// the window" is 44 characters, and plenty run to 60. At 20px in a 304px column
// that is three rows, and a fixed font can only answer by ellipsising, which is
// the worst outcome available: the END of the line is the part that rhymes, and
// it is the part "..." eats.
//
// So the font is chosen per line instead. Measure the string at each size and
// take the largest that fits the box in full. Most lines keep 20px, a long one
// steps to 16, a very long one to 14 — and at 14px in three rows the box holds
// roughly 165 characters, which no sung line reaches. In practice nothing
// truncates any more.
//
// Cheap enough to do per line change: lv_text_get_size() is a glyph-metric walk
// over ~50 characters, and lines change every few seconds at most.
static void spFitLyric(lv_obj_t* lbl, const char* text) {
    if (!lbl || !text || !*text) return;

    static const lv_font_t* const ladder_amber[] = {
        &font_text_20, &font_text_16, &font_text_14, &font_text_12
    };
    // Glass gives lyrics the full width of the screen: read from across the room.
    static const lv_font_t* const ladder_glass[] = {
        &font_text_32, &font_text_24, &font_text_20, &font_text_16
    };
    const lv_font_t* const* ladder = g_glass ? ladder_glass : ladder_amber;
    const int32_t w = lv_obj_get_width(lbl);
    const int32_t h = lv_obj_get_height(lbl);
    if (w <= 0 || h <= 0) return;   // not laid out yet

    for (uint8_t i = 0; i < (sizeof(ladder_amber) / sizeof(ladder_amber[0])); i++) {
        lv_point_t sz;
        lv_text_get_size(&sz, text, ladder[i], 0, 0, w, LV_TEXT_FLAG_NONE);
        if (sz.y <= h || i == (sizeof(ladder_amber) / sizeof(ladder_amber[0])) - 1) {
            lv_obj_set_style_text_font(lbl, ladder[i], 0);
            return;
        }
    }
}

// The timer outlives no screen: themeSet() deletes the old scr_main wholesale,
// so it has to be torn down with it or it fires on freed widgets.
static void ap_screen_deleted(lv_event_t*) {
    if (ap_shelf_timer) { lv_timer_delete(ap_shelf_timer); ap_shelf_timer = nullptr; }
    ap_shelf_next = nullptr;
    ap_next_rule  = nullptr;
    ap_shelf_qr_box = nullptr;
    ap_shelf_qr   = nullptr;
    ap_qr_url[0]  = '\0';
    ap_lyric_slot = nullptr;
    ap_lyric_cur  = nullptr;
    g_art_box     = nullptr;
    if (ap_shelf_fav) { ap_shelf_fav = nullptr; favShelfForget(); }
}

// ── NTS QR code on the shelf ────────────────────────────────────────────────
// While NTS is on air the shelf is the ON AIR card; this puts a QR code for the
// show's nts.live page at its right edge and narrows the text to make room.
// The shelf is 136px tall on the 4", so the code gets ~104px: the show URL
// (shorter than the episode's) keeps it to 29 modules at 3px each, which a
// phone reads from a hand's length. The tap-to-open popup carries a bigger
// one for the full episode link.
bool amberShelfQr(const char* url) {
    if (!ap_shelf_next) return false;
    const bool show = url && *url;
    const int  shelf_w = AP_SHELF_W - AP_SHELF_PAD * 2;    // Amber 304
    const int  box     = AP_SHELF_H - 20;              // 116: light card
    const int  pad     = 6;                            // quiet zone inside it
    const int  text_w  = show ? shelf_w - box - 14 : shelf_w;

    if (show && !ap_shelf_qr) {
        ap_shelf_qr_box = lv_obj_create(ap_shelf_next);
        lv_obj_remove_style_all(ap_shelf_qr_box);
        lv_obj_set_size(ap_shelf_qr_box, SMIN(box), SMIN(box));
        lv_obj_set_pos(ap_shelf_qr_box, SX(AP_SHELF_W - AP_SHELF_PAD) - SMIN(box),
                       (SY(AP_SHELF_H) - SMIN(box)) / 2);
        lv_obj_set_style_bg_color(ap_shelf_qr_box, lv_color_hex(0xEDE9E1), 0);
        lv_obj_set_style_bg_opa(ap_shelf_qr_box, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(ap_shelf_qr_box, SMIN(8), 0);
        lv_obj_set_scrollable(ap_shelf_qr_box, false);
        lv_obj_set_clickable(ap_shelf_qr_box, false);

        ap_shelf_qr = lv_qrcode_create(ap_shelf_qr_box);
        lv_qrcode_set_size(ap_shelf_qr, SMIN(box) - 2 * SMIN(pad));
        lv_qrcode_set_dark_color(ap_shelf_qr, lv_color_hex(0x000000));
        lv_qrcode_set_light_color(ap_shelf_qr, lv_color_hex(0xEDE9E1));
        lv_obj_center(ap_shelf_qr);
        ap_qr_url[0] = '\0';
    }
    if (show && strcmp(url, ap_qr_url) != 0) {
        lv_qrcode_update(ap_shelf_qr, url, strlen(url));
        strlcpy(ap_qr_url, url, sizeof(ap_qr_url));
    }
    if (ap_shelf_qr_box) lv_obj_set_hidden(ap_shelf_qr_box, !show);

    // Text beside it. Only on a change, so this costs nothing per tick.
    static int last_w = -1;
    if (text_w != last_w || (lbl_next_title && lv_obj_get_width(lbl_next_title) != SX(text_w))) {
        last_w = text_w;
        if (lbl_next_title)  lv_obj_set_width(lbl_next_title,  SX(text_w));
        if (lbl_next_artist) lv_obj_set_width(lbl_next_artist, SX(text_w));
        if (ap_next_rule)    lv_obj_set_width(ap_next_rule,    SX(text_w - 60));
    }
    return true;
}

// ── Helpers ─────────────────────────────────────────────────────────────────
static void pressFade(lv_obj_t* b) {
    lv_obj_set_style_bg_color(b, AMB_RAISED, LV_STATE_PRESSED);
}

// ── Glass variant ───────────────────────────────────────────────────────────
// The same layout and the same shelf (lyrics, next-up, NTS QR, clock), drawn
// the iOS way: blurred artwork behind a dark scrim, rounded art with a shadow
// that eases back when paused, bare white glyphs instead of carded chips, white
// at falling opacities instead of gold, a frosted play disc, and volume as
// - / slider / +. Set by the two public builders below; read while building.
#define GL_ART        252                // cover edge (wide layout)
#define GL_ART_XY     28                 // the one margin
#define GL_ART_PAUSED 218                // transform scale when paused (~85%)
#define GL_WHITE      lv_color_hex(0xFFFFFF)
#define GL_FROST      LV_OPA_20          // frosted fill on the scrim

static void glassFrost(lv_obj_t* b) {
    lv_obj_set_style_bg_color(b, GL_WHITE, 0);
    lv_obj_set_style_bg_opa(b, GL_FROST, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_40, LV_STATE_PRESSED);
    lv_obj_set_style_border_width(b, 0, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
}

// Paused art eases back to ~85%; playing brings it forward. Called from
// updateUI() on a play-state change (themeOnPlayState).
void glassOnPlayState(bool playing) {
    if (!g_glass || !g_art_box) return;
    // The cover no longer eases back when paused: shrunk, its edges left the
    // margins everything else lines up on. Kept as a hook for the next idea.
    const int32_t to   = LV_SCALE_NONE;
    (void)playing;
    const int32_t from = lv_obj_get_style_transform_scale_x(g_art_box, LV_PART_MAIN);
    if (from == to) return;
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, g_art_box);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_duration(&a, 320);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, [](void* o, int32_t v) {
        lv_obj_set_style_transform_scale((lv_obj_t*)o, v, 0);
    });
    lv_anim_start(&a);
}

// Round icon button: the 44px card-backed chips in the header, and the bare
// transport glyphs, differ only in whether they carry a surface.
static lv_obj_t* roundBtn(lv_obj_t* parent, const char* icon, const lv_font_t* font,
                          int x, int y, int d, lv_event_cb_t cb, bool carded,
                          lv_color_t icon_col) {
    lv_obj_t* b = lv_button_create(parent);
    lv_obj_set_size(b, SMIN(d), SMIN(d));
    lv_obj_set_pos(b, SX(x), SY(y));
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_pad_all(b, 0, 0);
    if (carded && g_glass) {
        // Bare glyph; a faint frost only while pressed.
        lv_obj_set_style_bg_color(b, GL_WHITE, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_TRANSP, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_20, LV_STATE_PRESSED);
        lv_obj_set_style_border_width(b, 0, 0);
        icon_col = GL_WHITE;
    } else if (carded) {
        lv_obj_set_style_bg_color(b, AMB_CARD, 0);
        lv_obj_set_style_border_color(b, AMB_BORDER, 0);
        lv_obj_set_style_border_width(b, 1, 0);
        pressFade(b);
    } else {
        lv_obj_set_style_bg_opa(b, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(b, 0, 0);
    }
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t* ico = lv_label_create(b);
    lv_label_set_text(ico, icon);
    lv_obj_set_style_text_font(ico, font, 0);
    lv_obj_set_style_text_color(ico, icon_col, 0);
    lv_obj_center(ico);
    return b;
}

// Progress and volume share a spec: 6px groove, 18px knob ringed in the ground
// colour so it reads as lifted off the track.
static lv_obj_t* amberSlider(lv_obj_t* parent, int x, int y, int w,
                              lv_color_t fill, lv_event_cb_t cb) {
    lv_obj_t* s = lv_slider_create(parent);
    lv_obj_set_pos(s, SX(x), SY(y));
    lv_obj_set_size(s, SX(w), SY(6));
    lv_slider_set_range(s, 0, 100);
    lv_obj_set_style_bg_color(s, AMB_BORDER, LV_PART_MAIN);
    lv_obj_set_style_radius(s, SMIN(3), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s, fill, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s, SMIN(3), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s, fill, LV_PART_KNOB);
    lv_obj_set_style_border_color(s, AMB_BG, LV_PART_KNOB);
    lv_obj_set_style_border_width(s, SMIN(3), LV_PART_KNOB);
    lv_obj_set_style_pad_all(s, SMIN(6), LV_PART_KNOB);
    if (g_glass) {
        // Capsule: white on frosted white, a plain white knob.
        lv_obj_set_style_bg_color(s, GL_WHITE, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(s, LV_OPA_30, LV_PART_MAIN);
        lv_obj_set_style_bg_color(s, GL_WHITE, LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(s, GL_WHITE, LV_PART_KNOB);
        lv_obj_set_style_border_width(s, 0, LV_PART_KNOB);
        lv_obj_set_style_pad_all(s, SMIN(5), LV_PART_KNOB);
        // Knob only while a finger is on it: a resting bar is just a line.
        lv_obj_set_style_bg_opa(s, LV_OPA_TRANSP, LV_PART_KNOB);
        lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_KNOB | LV_STATE_PRESSED);
        lv_obj_set_height(s, SY(4));
        lv_obj_set_ext_click_area(s, SMIN(14));
    }
    if (cb) lv_obj_add_event_cb(s, cb, LV_EVENT_ALL, NULL);
    return s;
}

static void park(lv_obj_t* o) {
    if (!o) return;
    lv_obj_set_pos(o, SX(900), SY(600));
    lv_obj_set_hidden(o, true);
}

// ── Track label geometry (issues #151, #177) ────────────────────────────────
// Re-applies what the builder below sets, for themeRestoreTrackLabels() when a
// radio, line-in or TV mode ends. Those handlers used to write Classic's own
// numbers back on every theme: after one radio station this title sat 26px
// high, on top of the artist, until the panel was rebooted (issue #177).
//
// Same AP_* constants and the same font-derived heights as the builder, so
// moving a row moves both.
void amberRestoreTrackLabels(void) {
    if (lbl_artist) {
        lv_obj_set_pos(lbl_artist, SX(AP_R), SY(AP_ARTIST_Y));
        lv_obj_set_size(lbl_artist, SX(AP_RW), lv_font_get_line_height(&font_text_12));
        lv_label_set_long_mode(lbl_artist, LV_LABEL_LONG_SCROLL_CIRCULAR);
    }
    if (lbl_title) {
        lv_obj_set_pos(lbl_title, SX(AP_R), SY(AP_TITLE_Y));
        lv_obj_set_size(lbl_title, SX(AP_RW), SY(AP_TITLE_H));
        lv_label_set_long_mode(lbl_title, LV_LABEL_LONG_DOT);
    }
    if (lbl_album) {
        lv_obj_set_pos(lbl_album, SX(AP_R), SY(AP_ALBUM_Y));
        lv_obj_set_size(lbl_album, SX(AP_RW), lv_font_get_line_height(&font_text_14));
        lv_label_set_long_mode(lbl_album, LV_LABEL_LONG_SCROLL_CIRCULAR);
    }
}

// ── Glass: live layout ──────────────────────────────────────────────────────
// The right column is a stack whose height depends on the text in it: a title
// of one or two lines, an artist line or none, a progress bar or none. Stacked
// from the title down, then the transport is centred in whatever is left above
// the volume row. Runs from the shelf timer; each move is skipped when nothing
// changed, so a still screen does no work.
static void glassPlace(lv_obj_t* o, int32_t x, int32_t y) {
    if (o && (lv_obj_get_x(o) != x || lv_obj_get_y(o) != y)) lv_obj_set_pos(o, x, y);
}
static void glassHeight(lv_obj_t* o, int32_t h) {
    if (o && lv_obj_get_style_height(o, LV_PART_MAIN) != h) lv_obj_set_height(o, h);
}

static void glassLayout(void) {
    if (!g_glass || !lbl_title || !btn_play) return;
    const int32_t x = SX(AP_R);

    const lv_font_t* tf = &font_text_32;
    const int32_t lh = lv_font_get_line_height(tf);
    lv_point_t sz;
    lv_text_get_size(&sz, lv_label_get_text(lbl_title), tf, 0, 0, SX(AP_RW), LV_TEXT_FLAG_NONE);
    // One line when a progress bar follows: two lines of title, the artist, the
    // bar and its times leave no room for the play button above the volume.
    const bool prog = slider_progress && !lv_obj_is_hidden(slider_progress);
    const int32_t th = LV_MIN(LV_MAX(sz.y, lh), (prog ? 1 : 2) * lh);
    int32_t y = SY(AP_TITLE_Y);
    glassPlace(lbl_title, x, y);
    glassHeight(lbl_title, th);
    y += th;

    // The artist, under the title. Radio's "Live Radio" placeholder says
    // nothing the station name does not, so it is dropped.
    if (lbl_artist) {
        const char* a = lv_label_get_text(lbl_artist);
        const bool show = a && *a && strcmp(a, "Live Radio") != 0;
        if (lv_obj_is_hidden(lbl_artist) == show) lv_obj_set_hidden(lbl_artist, !show);
        glassHeight(lbl_artist, lv_font_get_line_height(&font_text_16));
        if (show) {
            y += SY(2);
            glassPlace(lbl_artist, x, y);
            y += lv_font_get_line_height(&font_text_16);
        }
    }
    if (lbl_album && !lv_obj_is_hidden(lbl_album)) lv_obj_set_hidden(lbl_album, true);

    if (prog) {
        y += SY(12);
        glassPlace(slider_progress, x, y);
        y += SY(4) + SY(6);
        glassPlace(lbl_time, x, y);
        if (lbl_time_remaining)
            glassPlace(lbl_time_remaining, SX(AP_RIGHT - 60), y);
        y += SY(18);
    }

    // Transport, centred between the text and the volume row, and smaller when
    // that gap is short (a track with a progress bar) rather than over the
    // volume bar, which is where a fixed 80px disc ended up.
    const int32_t vol_top = SY(AP_VOL_Y) - SMIN(22);
    const int32_t room = vol_top - y - 2 * SY(6);
    const int32_t pd = LV_MAX(SMIN(52), LV_MIN(SMIN(80), room));
    if (lv_obj_get_style_height(btn_play, LV_PART_MAIN) != pd) {
        lv_obj_set_size(btn_play, pd, pd);
        lv_obj_t* ico = lv_obj_get_child(btn_play, 0);
        if (ico) lv_obj_set_style_transform_scale(ico, 320 * pd / SMIN(80), 0);
        if (btn_prev) lv_obj_set_size(btn_prev, pd * 3 / 4, pd * 3 / 4);
        if (btn_next) lv_obj_set_size(btn_next, pd * 3 / 4, pd * 3 / 4);
    }
    const int32_t cy = (y + vol_top) / 2;
    // The disc changes size, so its x does too: keep it on the column's centre,
    // and the skips 30 from its edge. In pixels: pd already is.
    const int32_t sd = pd * 3 / 4;
    const int32_t px = SX(AP_R + AP_RW / 2) - pd / 2;
    glassPlace(btn_play, px, cy - pd / 2);
    if (btn_prev) glassPlace(btn_prev, px - SX(30) - sd, cy - sd / 2);
    if (btn_next) glassPlace(btn_next, px + pd + SX(30), cy - sd / 2);
}

// ── Builder ─────────────────────────────────────────────────────────────────
static void buildAmberCommon();
void buildAmberPlayer() { g_glass = false; buildAmberCommon(); }
void buildGlassPlayer() { g_glass = true;  buildAmberCommon(); }

static void buildAmberCommon() {
    scr_main = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(scr_main, g_glass ? lv_color_hex(0x000000) : AMB_BG, 0);
    lv_obj_set_style_pad_all(scr_main, 0, 0);
    lv_obj_set_style_border_width(scr_main, 0, 0);
    lv_obj_set_scrollable(scr_main, false);
    lv_obj_add_event_cb(scr_main, ap_screen_deleted, LV_EVENT_DELETE, nullptr);

    // Created for API compatibility — THEME_BG_FLAT keeps the blurred art off.
    img_blur_bg = lv_image_create(scr_main);
    lv_obj_set_size(img_blur_bg, SX(800), SY(480));
    lv_obj_set_pos(img_blur_bg, 0, 0);
    lv_obj_set_hidden(img_blur_bg, true);
    if (g_glass) {
        // Dark scrim over the blurred art: keeps white text readable on a
        // pale sleeve (FIP's grey) without losing the colour.
        lv_obj_t* scrim = lv_obj_create(scr_main);
        lv_obj_remove_style_all(scrim);
        lv_obj_set_size(scrim, SX(800), SY(480));
        lv_obj_set_style_bg_color(scrim, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(scrim, LV_OPA_50, 0);
        lv_obj_set_clickable(scrim, false);
        lv_obj_set_scrollable(scrim, false);
    }

    // Transparent layers, matching Classic's parenting so setLineInMode() and
    // setTvAudioMode() keep working untouched.
    auto mkLayer = [&](void) {
        lv_obj_t* p = lv_obj_create(scr_main);
        lv_obj_set_size(p, SX(800), SY(480));
        lv_obj_set_pos(p, 0, 0);
        lv_obj_set_style_bg_opa(p, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(p, 0, 0);
        lv_obj_set_style_pad_all(p, 0, 0);
        lv_obj_set_scrollable(p, false);
        lv_obj_set_clickable(p, false);
        return p;
    };
    panel_art   = mkLayer();
    panel_right = mkLayer();

    // ── Left column ground ──────────────────────────────────────────────────
    if (!g_glass) {
        lv_obj_t* col = ambRect(panel_art, AP_ART, 480, AMB_BG_ART);
        lv_obj_set_pos(col, 0, 0);
        lv_obj_t* col_edge = ambRect(panel_art, 1, 480, AMB_LINE);
        lv_obj_set_pos(col_edge, SX(AP_ART), 0);
    }

    // ── Artwork, edge to edge (Glass: a rounded, shadowed card) ─────────────
    lv_obj_t* art_parent = panel_art;
    if (g_glass) {
        // The image is scaled from its 420px decode, and lv_image cannot round
        // a scaled image's corners, so the rounding comes from this frame.
        g_art_box = lv_obj_create(panel_art);
        lv_obj_remove_style_all(g_art_box);
        lv_obj_set_size(g_art_box, SMIN(GL_ART), SMIN(GL_ART));
        lv_obj_set_pos(g_art_box, SX(GL_ART_XY), SY(GL_ART_XY));
        lv_obj_set_style_radius(g_art_box, SMIN(18), 0);
        lv_obj_set_style_clip_corner(g_art_box, true, 0);
        lv_obj_set_style_bg_color(g_art_box, GL_WHITE, 0);
        lv_obj_set_style_bg_opa(g_art_box, LV_OPA_10, 0);
        lv_obj_set_style_shadow_width(g_art_box, SMIN(36), 0);
        lv_obj_set_style_shadow_offset_y(g_art_box, SMIN(12), 0);
        lv_obj_set_style_shadow_color(g_art_box, lv_color_hex(0x000000), 0);
        lv_obj_set_style_shadow_opa(g_art_box, LV_OPA_50, 0);
        lv_obj_set_style_transform_pivot_x(g_art_box, LV_PCT(50), 0);
        lv_obj_set_style_transform_pivot_y(g_art_box, LV_PCT(50), 0);
        lv_obj_set_style_transform_scale(g_art_box, LV_SCALE_NONE, 0);
        lv_obj_set_scrollable(g_art_box, false);
        lv_obj_set_clickable(g_art_box, false);
        art_parent = g_art_box;
    }
    img_album = lv_image_create(art_parent);
    lv_obj_set_size(img_album, SMIN(AP_ART), SMIN(AP_ART));
    lv_obj_set_pos(img_album, 0, 0);
    lv_obj_set_style_radius(img_album, 0, 0);
    lv_obj_set_style_shadow_width(img_album, 0, 0);
    lv_obj_set_style_border_width(img_album, 0, 0);

    art_placeholder = lv_label_create(panel_art);
    lv_label_set_text(art_placeholder, AMB_IC_MUSIC);
    lv_obj_set_style_text_font(art_placeholder, &font_icon_32, 0);
    lv_obj_set_style_text_color(art_placeholder, AMB_TEXT3, 0);
    lv_obj_set_pos(art_placeholder, SX(AP_ART_C - 16), SY(AP_ART_C - 16));

    // Mode heroes (line-in / TV), centred on the artwork square.
    struct { lv_obj_t** icon; lv_obj_t** sub; const char* glyph; const char* text; } modes[] = {
        { &lbl_linein_icon, &lbl_linein_subtitle, MDI_WAVEFORM,   "LIVE AUDIO" },
        { &lbl_tv_icon,     &lbl_tv_subtitle,     MDI_TELEVISION, "TV AUDIO"   },
    };
    for (auto& m : modes) {
        *m.icon = lv_label_create(panel_art);
        lv_label_set_text(*m.icon, m.glyph);
        lv_obj_set_style_text_font(*m.icon, &lv_font_mdi_80, 0);
        lv_obj_set_style_text_color(*m.icon, AMB_ACCENT, 0);
        lv_obj_set_pos(*m.icon, SX(AP_ART_C - 40), SY(AP_ART_C - 60));
        lv_obj_set_hidden(*m.icon, true);

        *m.sub = lv_label_create(panel_art);
        lv_label_set_text(*m.sub, m.text);
        lv_obj_set_style_text_font(*m.sub, &font_text_14, 0);
        lv_obj_set_style_text_color(*m.sub, AMB_TEXT3, 0);
        lv_obj_set_style_text_letter_space(*m.sub, 3, 0);
        lv_obj_set_pos(*m.sub, SX(AP_ART_C - 44), SY(AP_ART_C + 40));
        lv_obj_set_hidden(*m.sub, true);
    }

    // ── Shelf: the divider, then Next-up and lyrics stacked in the same box ──
    if (!g_glass) {
        lv_obj_t* shelf_rule = ambRect(panel_art, AP_ART, 1, AMB_LINE);
        lv_obj_set_pos(shelf_rule, 0, SY(AP_SHELF_Y));
    }

    if (g_glass) {
        // The band: a slightly darker strip across the whole bottom.
        lv_obj_t* band = lv_obj_create(panel_art);
        lv_obj_remove_style_all(band);
        lv_obj_set_size(band, SX(800), SY(AP_SHELF_H));
        lv_obj_set_pos(band, 0, SY(AP_SHELF_Y));
        lv_obj_set_style_bg_color(band, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(band, LV_OPA_TRANSP, 0);   // space, not a box
        lv_obj_set_clickable(band, false);
        lv_obj_set_scrollable(band, false);
    }
    ap_shelf_next = lv_obj_create(panel_art);
    lv_obj_remove_style_all(ap_shelf_next);
    lv_obj_set_size(ap_shelf_next, SX(AP_SHELF_W), SY(AP_SHELF_H));
    lv_obj_set_pos(ap_shelf_next, 0, SY(AP_SHELF_Y));
    lv_obj_set_scrollable(ap_shelf_next, false);

    const int shelf_w = AP_SHELF_W - AP_SHELF_PAD * 2;   // Amber 304

    lbl_next_header = ambCaption(ap_shelf_next, AMB_TEXT3, "NEXT", 3);
    lv_obj_set_pos(lbl_next_header, SX(AP_SHELF_PAD), SY(22));

    ap_next_rule = ambRect(ap_shelf_next, shelf_w - 60, 1, AMB_LINE);
    lv_obj_set_pos(ap_next_rule, SX(AP_SHELF_PAD + 52), SY(28));

    // Height bounded and scrolling, for the same two reasons as the track
    // labels above: DOT with an unbounded height wraps instead of truncating,
    // and a next-track title long enough to need it is worth reading.
    lbl_next_title = lv_label_create(ap_shelf_next);
    lv_label_set_text(lbl_next_title, "");
    lv_obj_set_pos(lbl_next_title, SX(AP_SHELF_PAD), SY(44));
    lv_obj_set_size(lbl_next_title, SX(shelf_w), lv_font_get_line_height(&font_text_16));
    lv_label_set_long_mode(lbl_next_title, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_font(lbl_next_title, &font_text_16, 0);
    lv_obj_set_style_text_color(lbl_next_title, AMB_TEXT2, 0);

    lbl_next_artist = lv_label_create(ap_shelf_next);
    lv_label_set_text(lbl_next_artist, "");
    lv_obj_set_pos(lbl_next_artist, SX(AP_SHELF_PAD), SY(70));
    lv_obj_set_size(lbl_next_artist, SX(shelf_w), lv_font_get_line_height(&font_text_12));
    lv_label_set_long_mode(lbl_next_artist, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_font(lbl_next_artist, &font_text_12, 0);
    lv_obj_set_style_text_color(lbl_next_artist, AMB_TEXT3, 0);

    // The canvas shows a 40px thumbnail of the next track here. There is no
    // second decoded bitmap to point it at — the art task decodes only the
    // current track — so it stays parked, as it is on Ambient and Immersive.
    img_next_album = lv_image_create(ap_shelf_next);
    lv_obj_set_size(img_next_album, SMIN(40), SMIN(40));
    park(img_next_album);

    // Lyrics occupy the same shelf. createLyricsOverlay() bottom-aligns itself
    // inside its parent, so a positioned wrapper places it without touching
    // lyrics.cpp.
    ap_lyric_slot = lv_obj_create(panel_art);
    lv_obj_remove_style_all(ap_lyric_slot);
    lv_obj_set_size(ap_lyric_slot, SX(AP_SHELF_W), SY(AP_SHELF_H));
    lv_obj_set_pos(ap_lyric_slot, 0, SY(AP_SHELF_Y));
    lv_obj_set_scrollable(ap_lyric_slot, false);
    lv_obj_set_clickable(ap_lyric_slot, false);
    createLyricsOverlay(ap_lyric_slot);
    if (lv_obj_t* lyr = lv_obj_get_child(ap_lyric_slot, 0)) {
        // Flatten the overlay's own dark gradient: the shelf already has a
        // surface, and here the lyrics are not sitting over artwork.
        lv_obj_set_style_bg_opa(lyr, LV_OPA_TRANSP, 0);
        lv_obj_set_style_bg_grad_opa(lyr, LV_OPA_TRANSP, 0);
        lv_obj_set_style_radius(lyr, 0, 0);
        lv_obj_set_style_pad_all(lyr, 0, 0);
        lv_obj_set_size(lyr, SX(AP_SHELF_W), SY(AP_SHELF_H - 14));
        // Pin it to the top of the slot. createLyricsOverlay() bottom-aligns with
        // a -30 offset, which for a 122-tall block in a 136-tall slot put its top
        // edge 16px ABOVE the slot — so the first row was clipped by the shelf's
        // own boundary before anything else got a say.
        lv_obj_align(lyr, LV_ALIGN_TOP_LEFT, 0, SY(8));
        lv_obj_set_style_pad_left(lyr, SX(AP_SHELF_PAD), 0);
        lv_obj_set_style_pad_right(lyr, SX(AP_SHELF_PAD), 0);
        lv_obj_set_style_pad_row(lyr, SY(4), 0);

        // Children are prev / current / next, in creation order. The canvas sets
        // the current line at 21/600 with the neighbours at 13.
        //
        // ── Long lines ──────────────────────────────────────────────────────
        // The shared overlay uses LV_LABEL_LONG_SCROLL_CIRCULAR, which side-
        // scrolls anything too wide. For a lyric that is exactly wrong: the line
        // is only on screen for a few seconds, so a scroll means you are reading
        // a moving target and the end arrives after the line has already changed.
        //
        // LONG_DOT wraps within the label's width and ellipsises once it runs out
        // of HEIGHT, so a normal line sits still, a long one takes the second row,
        // and a pathological one truncates rather than animating. The current line
        // gets two rows; the neighbours get one each, which is all the shelf has.
        //
        // ── Two lines, not three ────────────────────────────────────────────
        // The PREVIOUS line is hidden. The shelf is 136 tall and the overlay
        // bottom-aligns inside it, so with three lines the block grew upward and
        // the previous line's descenders were clipped by the shelf's top edge —
        // which is the row of half-characters showing above the current lyric.
        // It is also the least useful of the three: it has already been sung.
        // Ambient hides it for the same reason.
        //
        // The current line is PURE WHITE rather than AMB_TEXT (#F5F1EA). Against
        // #0E0D0C at 20px this is the one string on the panel worth the extra
        // contrast, and the neighbours sit a tier down so the eye lands on it.
        // THREE rows for the current line, not two, and the font is fitted to them
        // per line by spFitLyric(). LONG_DOT stays as a backstop only — at the
        // bottom of the ladder the box holds far more than any sung line, so it
        // should never actually trim.
        const lv_font_t* fonts[3] = { &font_text_12, &font_text_20,
                                      g_glass ? &font_text_20 : &font_text_12 };
        const lv_color_t cols[3]  = { AMB_TEXT3, AMB_TEXT_HI, AMB_TEXT2 };
        const int        rows[3]  = { 0, g_glass ? 100 : 78, g_glass ? 28 : 20 };
        for (int i = 0; i < 3; i++) {
            lv_obj_t* l = lv_obj_get_child(lyr, i);
            if (!l) continue;
            if (i == 0) { lv_obj_set_hidden(l, true); continue; }
            lv_obj_set_style_text_font(l, fonts[i], 0);
            lv_obj_set_style_text_color(l, cols[i], 0);
            lv_obj_set_size(l, SX(shelf_w), SY(rows[i]));
            lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
            lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_LEFT, 0);
        }
        ap_lyric_cur = lv_obj_get_child(lyr, 1);
    }

    // ── Shelf clock (#199) ──────────────────────────────────────────────────
    // Same box as the other two shelf occupants. Laid out with FLEX rather than
    // the SY() constants used elsewhere in this file: the type here is large and
    // font_text_48 does not scale at the same rate as SY() between the two
    // panels (the AP_ARTIST_Y note above is the bug that causes), so letting
    // LVGL stack the rows keeps the digits and their box together on both.
    ap_shelf_clock = lv_obj_create(panel_art);
    lv_obj_remove_style_all(ap_shelf_clock);
    lv_obj_set_size(ap_shelf_clock, SX(AP_SHELF_W), SY(AP_SHELF_H));
    lv_obj_set_pos(ap_shelf_clock, 0, SY(AP_SHELF_Y));
    lv_obj_set_scrollable(ap_shelf_clock, false);
    lv_obj_set_clickable(ap_shelf_clock, false);
    lv_obj_set_style_pad_left(ap_shelf_clock, SX(AP_SHELF_PAD), 0);
    lv_obj_set_style_pad_right(ap_shelf_clock, SX(AP_SHELF_PAD), 0);
    lv_obj_set_style_pad_top(ap_shelf_clock, SY(14), 0);
    // Two columns: time + date on the left, weather on the right, pushed apart.
    // The shelf is 344 wide and the time only needs about 130 of it, so the
    // right half was dead space - which is what makes the weather worth adding
    // here rather than stacking it under the date.
    lv_obj_set_flex_flow(ap_shelf_clock, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ap_shelf_clock, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_hidden(ap_shelf_clock, true);   // shelfSwapCb owns visibility

    lv_obj_t* clk_left = lv_obj_create(ap_shelf_clock);
    lv_obj_remove_style_all(clk_left);
    lv_obj_set_size(clk_left, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_scrollable(clk_left, false);
    lv_obj_set_flex_flow(clk_left, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(clk_left, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(clk_left, SY(2), 0);

    // Time + AM/PM on one baseline. A row container rather than absolute
    // positions because the digits change width ("9:05" vs "12:45") and the
    // meridiem has to follow them.
    lv_obj_t* clk_row = lv_obj_create(clk_left);
    lv_obj_remove_style_all(clk_row);
    lv_obj_set_width(clk_row, LV_SIZE_CONTENT);
    lv_obj_set_height(clk_row, lv_font_get_line_height(&font_text_48));
    lv_obj_set_scrollable(clk_row, false);
    lv_obj_set_flex_flow(clk_row, LV_FLEX_FLOW_ROW);
    // Cross-axis END puts the small meridiem on the big digits' baseline
    // instead of floating at their cap height.
    lv_obj_set_flex_align(clk_row, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_column(clk_row, SX(8), 0);

    ap_clk_time = ambLabel(clk_row, &font_text_48, AMB_TEXT_HI, "--:--");
    // Tightened: at 48px Montserrat's default tracking makes a 5-glyph time read
    // as five separate numbers rather than one reading.
    lv_obj_set_style_text_letter_space(ap_clk_time, -1, 0);

    ap_clk_ampm = ambCaption(clk_row, AMB_TEXT3, "", 2);
    // Lifted off the baseline so it sits with the digits' lower half rather than
    // hanging below them, which is where a descender-free glyph lands.
    lv_obj_set_style_pad_bottom(ap_clk_ampm, SY(10), 0);

    // "SUNDAY 05 OCTOBER" - same formatting as the Amber screensaver face, so
    // the two clocks in this product read as the same clock.
    ap_clk_date = ambCaption(clk_left, AMB_TEXT3, "", 3);

    // ── Weather, right column ───────────────────────────────────────────
    // DISPLAY ONLY. clock_wx_* is filled by clockBgTask, which is created on
    // screensaver entry and exits on leave, so these are the values from the
    // last time the clock screen was up. Deliberately NOT fetched from here:
    // that would put an HTTPS call on the player screen, and every network path
    // in this project goes through the SDIO crash-defence cooldowns for reasons
    // documented in sdioPreWait(). A stale temperature is worth far less than
    // the risk of adding a new radio path to the busiest screen.
    //
    // Hidden outright when there is nothing real to show - a weather slot
    // reading "--°" looks broken, whereas time and date alone look finished.
    ap_clk_wx = lv_obj_create(ap_shelf_clock);
    lv_obj_remove_style_all(ap_clk_wx);
    lv_obj_set_size(ap_clk_wx, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_scrollable(ap_clk_wx, false);
    lv_obj_set_flex_flow(ap_clk_wx, LV_FLEX_FLOW_COLUMN);
    // Cross-axis END right-aligns the icon over the temperature, so the column
    // has a clean right edge against the shelf padding.
    lv_obj_set_flex_align(ap_clk_wx, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_row(ap_clk_wx, SY(2), 0);
    lv_obj_set_style_pad_top(ap_clk_wx, SY(4), 0);
    lv_obj_set_hidden(ap_clk_wx, true);

    ap_clk_wx_icon = ambLabel(ap_clk_wx, &font_icon_wx_32, AMB_TEXT2, "");
    ap_clk_wx_temp = ambLabel(ap_clk_wx, &font_text_20,    AMB_TEXT,  "");

    // Seconds, as a hairline that fills across the minute. Lifted straight from
    // the Amber face (AF_SEC_W) - it is the detail that makes a static time
    // feel live without a ticking colon redrawing 5 glyphs every second.
    // IGNORE_LAYOUT keeps both out of the flex column so they can hold the
    // bottom edge regardless of how tall the rows above come out.
    ap_clk_sec = nullptr;
    {
        lv_obj_t* groove = ambRect(ap_shelf_clock, shelf_w, 1, AMB_LINE);
        lv_obj_set_ignore_layout(groove, true);
        // X offset 0: lv_obj_align() resolves against the parent's CONTENT area,
        // which the pad_left above has already inset by AP_SHELF_PAD. Passing
        // the pad again here would indent it twice.
        lv_obj_align(groove, LV_ALIGN_BOTTOM_LEFT, 0, -SY(16));

        ap_clk_sec = ambRect(ap_shelf_clock, shelf_w, 1, AMB_ACCENT);
        lv_obj_set_ignore_layout(ap_clk_sec, true);
        lv_obj_align(ap_clk_sec, LV_ALIGN_BOTTOM_LEFT, 0, -SY(16));
    }

    lbl_lyrics_status = lv_label_create(panel_art);
    lv_label_set_text(lbl_lyrics_status, "");
    lv_obj_set_pos(lbl_lyrics_status, SX(AP_SHELF_PAD), SY(AP_SHELF_Y + 4));
    lv_obj_set_style_text_color(lbl_lyrics_status, AMB_TEXT3, 0);
    lv_obj_set_style_text_font(lbl_lyrics_status, &font_text_12, 0);

    if (g_glass) {
        ap_shelf_fav = lv_obj_create(panel_art);
        lv_obj_remove_style_all(ap_shelf_fav);
        // Edge to edge and scrollable sideways; the 28px margin is padding, so
        // the first tile lines up with the cover and the sixth peeks in.
        lv_obj_set_size(ap_shelf_fav, SX(800), SMIN(GL_TILE));
        lv_obj_set_pos(ap_shelf_fav, 0, SY(480 - GL_ART_XY) - SMIN(GL_TILE));
        lv_obj_set_flex_flow(ap_shelf_fav, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(ap_shelf_fav, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_left(ap_shelf_fav, SX(GL_ART_XY), 0);
        lv_obj_set_style_pad_right(ap_shelf_fav, SX(GL_ART_XY), 0);
        lv_obj_set_style_pad_column(ap_shelf_fav, SX(16), 0);
        lv_obj_set_scroll_dir(ap_shelf_fav, LV_DIR_HOR);
        lv_obj_set_scrollbar_mode(ap_shelf_fav, LV_SCROLLBAR_MODE_OFF);
        lv_obj_add_event_cb(ap_shelf_fav, [](lv_event_t*) { Serial.println("[FAV] row scroll began (tap cancelled)"); }, LV_EVENT_SCROLL_BEGIN, NULL);
        lv_obj_set_hidden(ap_shelf_fav, true);
    }
    ap_shelf_timer = lv_timer_create(shelfSwapCb, 200, nullptr);

    // ── Right column header ─────────────────────────────────────────────────
    lv_obj_t* pill = lv_button_create(panel_right);
    lv_obj_set_size(pill, SX(AP_PILL_W), SY(AP_HEAD_H));
    lv_obj_set_pos(pill, SX(AP_R), SY(AP_HEAD_Y));
    lv_obj_set_style_radius(pill, SMIN(AP_HEAD_H / 2), 0);
    lv_obj_set_style_bg_color(pill, AMB_CARD, 0);
    lv_obj_set_style_border_color(pill, AMB_BORDER, 0);
    lv_obj_set_style_border_width(pill, 1, 0);
    lv_obj_set_style_shadow_width(pill, 0, 0);
    lv_obj_set_style_pad_all(pill, 0, 0);
    if (g_glass) {
        // Plain text, flush with the column edge: a capsule here was the
        // heaviest thing on the screen. Frost shows only under a finger.
        glassFrost(pill);
        lv_obj_set_style_bg_opa(pill, LV_OPA_TRANSP, 0);
    }
    // A row: dot, name, chevron. The padding puts them where their absolute
    // positions used to be. The battery badge sat between name and chevron
    // until v2.0.7; it now has the bottom row, with the sleep timer.
    lv_obj_set_flex_flow(pill, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(pill, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(pill, g_glass ? 0 : SX(14), 0);
    lv_obj_set_style_pad_right(pill, SX(7), 0);
    lv_obj_set_style_pad_column(pill, SX(8), 0);
    if (!g_glass) pressFade(pill);
    lv_obj_add_event_cb(pill, ev_devices, LV_EVENT_CLICKED, NULL);

    // Green is reserved for live playback state - this dot, and a healthy
    // battery in the bottom row (issue #165), are the only places it appears.
    lv_obj_t* dot = ambRoundRect(pill, 7, 7, 4, AMB_LIVE);

    lbl_device_name = lv_label_create(pill);
    lv_label_set_text(lbl_device_name, "Now Playing");
    // Grows into whatever the row leaves. DOT needs a bounded height as well.
    lv_obj_set_flex_grow(lbl_device_name, 1);
    lv_obj_set_height(lbl_device_name, lv_font_get_line_height(&font_text_14));
    lv_label_set_long_mode(lbl_device_name, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(lbl_device_name, AMB_TEXT, 0);
    lv_obj_set_style_text_font(lbl_device_name, &font_text_14, 0);
    if (g_glass) lv_obj_set_style_text_color(lbl_device_name, GL_WHITE, 0);

    lv_obj_t* chev = lv_label_create(pill);
    lv_label_set_text(chev, AMB_IC_CHEV);
    lv_obj_set_style_text_font(chev, &font_icon_16, 0);
    lv_obj_set_style_text_color(chev, AMB_TEXT3, 0);
    if (g_glass) {
        // Text, not a box: the row hugs the name so the chevron follows it.
        lv_obj_set_flex_grow(lbl_device_name, 0);
        lv_obj_set_width(lbl_device_name, LV_SIZE_CONTENT);
        lv_obj_set_style_max_width(lbl_device_name, SX(AP_PILL_W - 40), 0);
        lv_obj_set_width(pill, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_right(pill, SX(10), 0);
        lv_obj_set_style_text_opa(chev, LV_OPA_60, 0);
    }

    // Party / favorites / settings, right-aligned in that order. (No LRC
    // lyrics-indicator chip, and no queue button - unused, removed; btn_lyrics
    // and btn_queue stay NULL, which every user of them already handles.)
    const int chip = AP_HEAD_H, gap = AP_HEAD_GAP;
    btn_queue = nullptr;   // the builder contract: assign every global, even to NULL
    // Party mode: one tap groups every speaker with this room. Queued to the
    // network task, so the tap returns at once; the room pill picks up the new
    // group when the topology refresh lands.
    lv_obj_t* party = roundBtn(panel_right, AMB_IC_GROUPS, &font_icon_24,
                               AP_RIGHT - chip * 3 - gap * 2, AP_HEAD_Y, chip,
                               [](lv_event_t* e) { (void)e; startPartyMode(); }, true, AMB_TEXT2);
    lv_obj_set_ext_click_area(party, 8);
    lv_obj_t* fav = roundBtn(panel_right, AMB_IC_STAR, &font_icon_24,
                             AP_RIGHT - chip * 2 - gap, AP_HEAD_Y, chip,
                             [](lv_event_t* e) { (void)e; openFavorites(); }, true, AMB_TEXT2);
    lv_obj_set_ext_click_area(fav, 8);

    // The gear had no ext_click_area while the queue button beside it got 8
    // (#203). It sits hard in the top-right corner, where GT911 reports land
    // slightly outside the glyph, so it was the one header control people
    // missed. The corner means the extra area on the top and right simply
    // falls off-screen and costs nothing.
    lv_obj_t* gear = roundBtn(panel_right, AMB_IC_GEAR, &font_icon_24,
             AP_RIGHT - chip, AP_HEAD_Y, chip, ev_settings, true, AMB_TEXT2);
    lv_obj_set_ext_click_area(gear, 8);

    // ── Track meta ──────────────────────────────────────────────────────────
    // Geometry for all three comes from amberRestoreTrackLabels(), below.
    lbl_artist = lv_label_create(panel_right);
    lv_obj_set_pos(lbl_artist, SX(AP_R), SY(AP_ARTIST_Y));
    // Height from the FONT, not a design-space constant. SY() scales by 1.25 on
    // the 7" while font_text_12 goes montserrat_12 -> montserrat_16 (line height
    // 15 -> 18): two knobs moving at different rates, so a fixed SY(18) box only
    // ever fitted by luck. Deriving it keeps box and glyphs together on both
    // panels, and makes `size.y > height` - the vertical-scroll trigger in
    // lv_label.c - unreachable.
    lv_obj_set_size(lbl_artist, SX(AP_RW), lv_font_get_line_height(&font_text_12));
    // Scrolls, like the SonosESP and Immersive themes have always done. Amber
    // was the only player that ellipsised instead, so a radio stream - where
    // this line carries the programme name, not a short artist - was cut off
    // with no way to read the rest (issue #151). LVGL only animates when the
    // text actually overflows, so anything that fits still sits perfectly still.
    lv_label_set_long_mode(lbl_artist, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(lbl_artist, "");
    lv_obj_set_style_text_color(lbl_artist, g_glass ? GL_WHITE : AMB_ACCENT, 0);
    lv_obj_set_style_text_font(lbl_artist, g_glass ? &font_text_16 : &font_text_12, 0);
    lv_obj_set_style_text_letter_space(lbl_artist, g_glass ? 0 : 3, 0);
    if (g_glass) lv_obj_set_style_text_opa(lbl_artist, LV_OPA_70, 0);

    // WRAP, not SCROLL_CIRCULAR: the canvas note is explicit that the title
    // should break to a second line and truncate rather than scroll past the
    // edge. Two lines of font_text_32 fit AP_TITLE_H exactly.
    lbl_title = lv_label_create(panel_right);
    lv_obj_set_pos(lbl_title, SX(AP_R), SY(AP_TITLE_Y));
    lv_obj_set_size(lbl_title, SX(AP_RW), SY(AP_TITLE_H));
    lv_label_set_long_mode(lbl_title, LV_LABEL_LONG_DOT);
    lv_label_set_text(lbl_title, "Not Playing");
    lv_obj_set_style_text_color(lbl_title, g_glass ? GL_WHITE : AMB_TEXT, 0);
    lv_obj_set_style_text_font(lbl_title, &font_text_32, 0);

    lbl_album = lv_label_create(panel_right);
    lv_obj_set_pos(lbl_album, SX(AP_R), SY(AP_ALBUM_Y));
    lv_obj_set_size(lbl_album, SX(AP_RW), lv_font_get_line_height(&font_text_14));
    lv_label_set_long_mode(lbl_album, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(lbl_album, "");
    lv_obj_set_style_text_color(lbl_album, g_glass ? GL_WHITE : AMB_TEXT3, 0);
    if (g_glass) lv_obj_set_style_text_opa(lbl_album, LV_OPA_60, 0);
    lv_obj_set_style_text_font(lbl_album, &font_text_14, 0);

    // ── Progress ────────────────────────────────────────────────────────────
    slider_progress = amberSlider(panel_right, AP_R, AP_PROG_Y, AP_RW,
                                  g_glass ? GL_WHITE : AMB_ACCENT, ev_progress);
    // Overrides amberSlider()'s 0-100, which is right for the volume below and
    // far too coarse for a track position — see PROGRESS_SLIDER_MAX.
    lv_slider_set_range(slider_progress, 0, PROGRESS_SLIDER_MAX);

    lbl_time = lv_label_create(panel_right);
    lv_obj_set_pos(lbl_time, SX(AP_R), SY(AP_TIME_Y));
    lv_label_set_text(lbl_time, "0:00");
    lv_obj_set_style_text_color(lbl_time, g_glass ? GL_WHITE : AMB_TEXT3, 0);
    if (g_glass) lv_obj_set_style_text_opa(lbl_time, LV_OPA_60, 0);
    lv_obj_set_style_text_font(lbl_time, &font_text_14, 0);

    lbl_time_remaining = lv_label_create(panel_right);
    lv_obj_set_pos(lbl_time_remaining, SX(AP_RIGHT - 60), SY(AP_TIME_Y));
    lv_obj_set_size(lbl_time_remaining, SX(60), SY(18));
    // CLIP, not DOT: this is a clock value in a fixed box and an ellipsised time
    // reads as a glitch.
    lv_label_set_long_mode(lbl_time_remaining, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(lbl_time_remaining, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_text(lbl_time_remaining, "-0:00");
    lv_obj_set_style_text_color(lbl_time_remaining, g_glass ? GL_WHITE : AMB_TEXT3, 0);
    if (g_glass) lv_obj_set_style_text_opa(lbl_time_remaining, LV_OPA_60, 0);
    lv_obj_set_style_text_font(lbl_time_remaining, &font_text_14, 0);

    // ── Transport ───────────────────────────────────────────────────────────
    // Widths 44/52/78/52/44 = 270 across 408, so the four gaps are 34.5 each.
    // Laid out from measured offsets rather than a flex row because every widget
    // here is a global that later code positions and restyles by hand.
    // Glass centres a 100px frosted play disc on the column, prev/next 64 on
    // either side and shuffle/repeat at the edges. Amber keeps its own spacing.
    const int play_d = g_glass ? 80 : AP_CTRL_H;
    const int play_x = g_glass ? (AP_R + AP_RW / 2 - play_d / 2) : AP_R + 165;
    const int play_y = AP_CTRL_Y;
    const int skip_d = g_glass ? 60 : 52;
    const int b0 = AP_R;                                                    // shuffle 44
    const int b1 = g_glass ? play_x - 30 - skip_d : AP_R + 78;              // prev
    const int b3 = g_glass ? play_x + play_d + 30 : AP_R + 278;             // next
    const int b4 = AP_RIGHT - 44;                                           // repeat 44
    const int skip_y = g_glass ? play_y + (play_d - skip_d) / 2 : AP_CTRL_Y + 13;
    const lv_color_t fg = g_glass ? GL_WHITE : AMB_TEXT;

    btn_shuffle = roundBtn(panel_right, AMB_IC_SHUFFLE, &font_icon_32,
                           // Muted by default: updateUI() lights it when shuffle
                           // is actually on. Starting gold claimed shuffle was
                           // enabled before anything had asked the speaker.
                           b0, AP_CTRL_Y + 17, 44, ev_shuffle, false, AMB_TEXT3);
    btn_prev    = roundBtn(panel_right, AMB_IC_PREV, &font_icon_40,
                           b1, skip_y, skip_d, ev_prev, false, fg);
    btn_next    = roundBtn(panel_right, AMB_IC_NEXT, &font_icon_40,
                           b3, skip_y, skip_d, ev_next, false, fg);
    btn_repeat  = roundBtn(panel_right, AMB_IC_REPEAT, &font_icon_32,
                           b4, AP_CTRL_Y + 17, 44, ev_repeat, false, AMB_TEXT3);
    if (g_glass) {
        // Shuffle and repeat are set-and-forget; the Sonos app has them.
        park(btn_shuffle);
        park(btn_repeat);
        lv_obj_set_style_bg_color(btn_prev, GL_WHITE, LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(btn_prev, LV_OPA_20, LV_STATE_PRESSED);
        lv_obj_set_style_bg_color(btn_next, GL_WHITE, LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(btn_next, LV_OPA_20, LV_STATE_PRESSED);
    }

    btn_play = lv_button_create(panel_right);
    lv_obj_set_size(btn_play, SMIN(play_d), SMIN(play_d));
    lv_obj_set_pos(btn_play, SX(play_x), SY(play_y));
    lv_obj_set_style_bg_color(btn_play, AMB_ACCENT, 0);
    lv_obj_set_style_bg_color(btn_play, AMB_ACCENT_HI, LV_STATE_PRESSED);
    lv_obj_set_style_radius(btn_play, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(btn_play, 0, 0);
    lv_obj_set_style_border_width(btn_play, 0, 0);
    if (g_glass) glassFrost(btn_play);
    lv_obj_add_event_cb(btn_play, ev_play, LV_EVENT_CLICKED, NULL);
    lv_obj_t* ico_play = lv_label_create(btn_play);
    lv_label_set_text(ico_play, ui_playing ? AMB_IC_PAUSE : AMB_IC_PLAY);  // match ui_playing: updateUI only redraws on a change
    lv_obj_set_style_text_font(ico_play, &font_icon_40, 0);
    lv_obj_set_style_text_color(ico_play, g_glass ? GL_WHITE : AMB_ON_ACCENT, 0);
    lv_obj_center(ico_play);
    if (g_glass) {
        // No 60px glyph font: scale the 40px one. updateUI() swaps the text
        // and font on a play-state change, and leaves this transform alone.
        lv_obj_set_style_transform_scale(ico_play, 320, 0);
        lv_obj_set_style_transform_pivot_x(ico_play, LV_PCT(50), 0);
        lv_obj_set_style_transform_pivot_y(ico_play, LV_PCT(50), 0);
    }

    // ── Volume ──────────────────────────────────────────────────────────────
    if (g_glass) {
        // - / slider / +. Taps step by 3; the bar is there for big moves. No
        // mute button and no number: the bar says it. btn_mute is still made
        // (the builder contract) and parked.
        btn_mute = roundBtn(panel_right, AMB_IC_VOL, &font_icon_24, 0, 0, 28, ev_mute, false, GL_WHITE);
        park(btn_mute);
        const int vb = 44, vy = AP_VOL_Y - vb / 2;
        lv_obj_t* vdn = lv_button_create(panel_right);
        lv_obj_t* vup = lv_button_create(panel_right);
        lv_obj_t* vb_btns[2] = { vdn, vup };
        const char* vb_txt[2] = { LV_SYMBOL_MINUS, LV_SYMBOL_PLUS };
        for (int i = 0; i < 2; i++) {
            lv_obj_t* b = vb_btns[i];
            lv_obj_set_size(b, SMIN(vb), SMIN(vb));
            lv_obj_set_pos(b, SX(i == 0 ? AP_R : AP_RIGHT - vb), SY(vy));
            lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
            glassFrost(b);
            lv_obj_set_style_bg_opa(b, LV_OPA_TRANSP, 0);   // bare glyph; frost only when pressed
            lv_obj_set_ext_click_area(b, 6);
            lv_obj_t* l = lv_label_create(b);
            lv_label_set_text(l, vb_txt[i]);
            lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
            lv_obj_set_style_text_color(l, GL_WHITE, 0);
            lv_obj_center(l);
        }
        lv_obj_add_event_cb(vdn, [](lv_event_t*) { sonos.volumeDown(3); }, LV_EVENT_CLICKED, NULL);
        lv_obj_add_event_cb(vup, [](lv_event_t*) { sonos.volumeUp(3); },   LV_EVENT_CLICKED, NULL);
        slider_vol = amberSlider(panel_right, AP_R + vb + 14, AP_VOL_Y - 3,
                                 AP_RW - 2 * (vb + 14), GL_WHITE, ev_vol_slider);
        lv_obj_set_height(slider_vol, SY(6));
        lv_obj_set_ext_click_area(slider_vol, SMIN(16));
        lv_obj_set_style_anim_duration(slider_vol, VOL_GLIDE_MS, 0);
    } else {
        btn_mute = roundBtn(panel_right, AMB_IC_VOL, &font_icon_24,
                            AP_R - 4, AP_VOL_Y - 10, 28, ev_mute, false, AMB_TEXT3);

        // Neutral fill, not gold: the canvas keeps one action colour, and volume is
        // not the action on this screen.
        // Narrowed to leave room for the readout the canvas puts at the end of the row.
        slider_vol = amberSlider(panel_right, AP_R + 34, AP_VOL_Y, AP_RW - 34 - 40,
                                  AMB_TEXT_BRIGHT, ev_vol_slider);
        // Only remote changes animate; a drag is gated on !dragging_vol.
        lv_obj_set_style_anim_duration(slider_vol, VOL_GLIDE_MS, 0);

        // Volume readout. Kept in step from the slider itself rather than from
        // updateUI(), which only writes slider_vol and has no label for this.
        lv_obj_t* lbl_vol = ambLabel(panel_right, &font_text_14, AMB_TEXT3, "--");
        lv_obj_set_width(lbl_vol, SX(32));
        lv_obj_set_style_text_align(lbl_vol, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_pos(lbl_vol, SX(AP_RIGHT - 32), SY(AP_VOL_Y - 6));
        lv_obj_set_user_data(slider_vol, lbl_vol);
        lv_obj_add_event_cb(slider_vol, [](lv_event_t* e) {
            lv_obj_t* sl = (lv_obj_t*)lv_event_get_target(e);
            lv_obj_t* l  = (lv_obj_t*)lv_obj_get_user_data(sl);
            if (l) lv_label_set_text_fmt(l, "%d", (int)lv_slider_get_value(sl));
        }, LV_EVENT_VALUE_CHANGED, NULL);
    }

    // ── Bottom row: battery and sleep timer (issues #165, #173) ─────────────
    // The band under the volume row - from the mute button's foot (AP_VOL_Y +
    // 18 = 422) to the bottom edge, 58px on the 4" and 72 on the 7" - was
    // empty. Laid out like the time row: one thing on each edge of the column.
    //
    //   left   the selected speaker's battery, under the speaker icon. Hidden
    //          for a speaker without one.
    //   right  the sleep timer: "Sleep", or the minutes left in gold.
    //
    // Each is aligned to its own edge rather than flexed apart, so the sleep
    // button does not jump left when there is no battery to show.
    {
        // Glass: the bottom belongs to the shelf, so the battery sits at the
        // right end of the kicker line instead.
        const int band_y = g_glass ? AP_HEAD_Y : AP_VOL_Y + 18;
        const int band_h = g_glass ? AP_HEAD_H : 480 - band_y;
        lv_obj_t* row = lv_obj_create(panel_right);
        lv_obj_remove_style_all(row);
        lv_obj_set_pos(row, SX(AP_R), SY(band_y));
        lv_obj_set_size(row, SX(g_glass ? AP_PILL_W : AP_RW), SY(band_h));
        lv_obj_set_scrollable(row, false);
        lv_obj_set_clickable(row, false);

        lv_obj_t* bat = batteryBadgeCreate(row, BATTERY_BADGE_CURRENT);
        lv_obj_align(bat, g_glass ? LV_ALIGN_RIGHT_MID : LV_ALIGN_LEFT_MID, 0, 0);

        // No sleep-timer button: removed as unused. The timer itself still
        // works from the Sonos app, and ui_sleep_button.cpp is left in place.
    }

    // ── Overlays ────────────────────────────────────────────────────────────
    // Created LAST so they sit above both panels with no z-order juggling, and
    // parented to the screen rather than to a panel — setLineInMode() and
    // setTvAudioMode() hide panel children wholesale, which would take an open
    // overlay down with them.
    amberBuildOverlays(scr_main);
}
