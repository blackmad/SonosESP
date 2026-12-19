/**
 * UI Radio Mode Handler
 * Adapts the UI when playing radio stations vs music tracks
 *
 * Radio detection uses the isRadioStation field from SonosDevice which is set
 * based on the track URI (x-sonosapi-stream:, x-rincon-mp3radio:, etc.)
 *
 * Station name comes from GetMediaInfo's CurrentURIMetaData (radioStationName field)
 * Current song info comes from r:streamContent parsed in updateTrackInfo()
 */

#include "ui_common.h"
#include "ui_theme.h"   // the labels' geometry belongs to the active theme (#177)
#include "nts.h"        // NTS 1/2 show info, fetched by the polling task
#include "station.h"    // the same for KEXP, WNYC, FIP...

// Track if we're currently in radio mode
static bool is_radio_mode = false;

// Forget the latched state without touching widgets.
//
// themeSet() rebuilds every player widget from scratch, but this flag survives
// the rebuild — so a theme change while radio was playing left the setter
// early-returning and the NEW widgets never got hidden. Resetting to false is
// correct both ways: a fresh builder leaves everything visible, so if the source
// is still radio the next tick re-applies the hiding, and if it is not, the
// setter simply no-ops.
void radioModeForget(void) { is_radio_mode = false; }
bool radioModeActive(void) { return is_radio_mode; }

// Both no-ops when nothing changes: this runs every UI tick, and re-setting a
// scrolling label's text restarts its scroll from the beginning.
static void setTextIfChanged(lv_obj_t* lbl, const char* txt) {
    if (!lbl || !txt) return;
    const char* cur = lv_label_get_text(lbl);
    if (cur && strcmp(cur, txt) == 0) return;
    lv_label_set_text(lbl, txt);
}
static void setHiddenIfChanged(lv_obj_t* obj, bool hidden) {
    if (!obj || lv_obj_is_hidden(obj) == hidden) return;
    lv_obj_set_hidden(obj, hidden);
}

// ── NTS description: one truncated line, tap for the whole blurb ────────────
// The themes give lbl_next_artist a circular scroll, which for a 400-char
// episode description races past unreadably. While NTS is on air it becomes a
// single "..."-truncated line, and tapping it opens the full text in a modal.
static lv_obj_t* nts_modal = nullptr;

static lv_obj_t*   nts_btn_follow = nullptr;    // children of nts_modal
static lv_obj_t*   nts_btn_bookmark = nullptr;
static lv_timer_t* nts_save_timer = nullptr;

static void ntsSaveButtonsRefresh(lv_timer_t*) {
    if (!nts_modal || !nts_btn_follow) return;
    NtsSaved st;
    const bool known = ntsSavedSnapshot(&st);
    auto paint = [&](lv_obj_t* b, bool on, const char* off_txt, const char* on_txt) {
        lv_obj_t* l = lv_obj_get_child(b, 0);
        const char* t = !known ? "..." : (on ? on_txt : off_txt);
        if (strcmp(lv_label_get_text(l), t) != 0) lv_label_set_text(l, t);
        lv_obj_set_style_bg_opa(b, on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        lv_obj_set_style_text_color(l, on ? lv_color_black() : COL_TEXT, 0);
        lv_obj_set_style_opa(b, (st.busy || !known) ? LV_OPA_50 : LV_OPA_COVER, 0);
    };
    paint(nts_btn_follow,   st.followed,   "Follow show",      "Following");
    paint(nts_btn_bookmark, st.bookmarked, "Bookmark episode", "Bookmarked");
}

static void ntsModalClose(lv_event_t* e) {
    (void)e;
    if (!nts_modal) return;
    if (nts_save_timer) { lv_timer_delete(nts_save_timer); nts_save_timer = nullptr; }
    nts_btn_follow = nts_btn_bookmark = nullptr;
    lv_obj_t* m = nts_modal;
    nts_modal = nullptr;
    lv_obj_delete_async(m);   // we may be inside one of its own event callbacks
}

// "21:00-22:00" local, or "" without both ends.
static void formatSlot(int64_t start, int64_t end, char* out, size_t cap) {
    out[0] = '\0';
    if (start <= 0 || end <= 0) return;
    const time_t a = (time_t)start, b = (time_t)end;
    struct tm ta, tb;
    localtime_r(&a, &ta);
    localtime_r(&b, &tb);
    snprintf(out, cap, "%02d:%02d-%02d:%02d", ta.tm_hour, ta.tm_min, tb.tm_hour, tb.tm_min);
}

// Another station's show in the shape the popup draws. No aliases, so no
// follow / bookmark buttons.
static bool stationAsShow(NtsNowPlaying* out) {
    static StationNowPlaying st;
    if (!stationSnapshot(&st) || !st.show[0]) return false;
    *out = NtsNowPlaying{};
    strlcpy(out->title, st.show, sizeof(out->title));
    strlcpy(out->tags, st.tags, sizeof(out->tags));
    strlcpy(out->description, st.description, sizeof(out->description));
    strlcpy(out->episodeUrl, st.showUrl, sizeof(out->episodeUrl));
    formatSlot(st.start, st.end, out->slot, sizeof(out->slot));
    return true;
}

static void ntsModalOpen(void) {
    static NtsNowPlaying nts;   // ~1KB, off the UI stack
    if (nts_modal) return;
    const bool is_nts = ntsSnapshot(&nts);
    if ((!is_nts && !stationAsShow(&nts)) || !nts.description[0]) return;

    // Full-screen dimmed backdrop on the top layer; tapping anywhere closes it.
    nts_modal = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(nts_modal);
    lv_obj_set_size(nts_modal, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(nts_modal, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(nts_modal, LV_OPA_70, 0);
    lv_obj_set_clickable(nts_modal, true);
    lv_obj_add_event_cb(nts_modal, ntsModalClose, LV_EVENT_CLICKED, NULL);

    // Text column on the left (scrolls), QR code for the episode on the right.
    lv_obj_t* card = lv_obj_create(nts_modal);
    lv_obj_set_size(card, LV_PCT(88), LV_PCT(80));
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, COL_CARD, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_radius(card, SMIN(16), 0);
    lv_obj_set_style_pad_all(card, SMIN(24), 0);
    lv_obj_set_style_pad_column(card, SX(24), 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(card, false);
    // Tapping the card closes too, so there is no small target to hunt for.
    lv_obj_add_event_cb(card, ntsModalClose, LV_EVENT_CLICKED, NULL);

    lv_obj_t* text = lv_obj_create(card);
    lv_obj_remove_style_all(text);
    lv_obj_set_height(text, LV_PCT(100));
    lv_obj_set_flex_grow(text, 1);
    lv_obj_set_style_pad_row(text, SY(12), 0);
    lv_obj_set_flex_flow(text, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(text, LV_DIR_VER);
    lv_obj_set_event_bubble(text, true);   // a tap still closes

    lv_obj_t* title = lv_label_create(text);
    lv_obj_set_width(title, LV_PCT(100));
    lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);
    lv_label_set_text(title, nts.title);
    lv_obj_set_style_text_font(title, &font_text_20, 0);
    lv_obj_set_style_text_color(title, COL_TEXT, 0);

    if (nts.tags[0] || nts.slot[0]) {
        char meta[160];
        snprintf(meta, sizeof(meta), "%s%s%s", nts.slot, (nts.slot[0] && nts.tags[0]) ? "  ·  " : "", nts.tags);
        lv_obj_t* l = lv_label_create(text);
        lv_obj_set_width(l, LV_PCT(100));
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_label_set_text(l, meta);
        lv_obj_set_style_text_font(l, &font_text_14, 0);
        lv_obj_set_style_text_color(l, COL_TEXT2, 0);
    }

    // Follow the show / bookmark this episode on the NTS account.
    if (nts.showAlias[0]) {
        lv_obj_t* row = lv_obj_create(text);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(row, SX(12), 0);
        auto mk = [&](lv_event_cb_t cb) {
            lv_obj_t* b = lv_button_create(row);
            lv_obj_set_height(b, SMIN(44));
            lv_obj_set_style_pad_hor(b, SX(18), 0);
            lv_obj_set_style_radius(b, SMIN(22), 0);
            lv_obj_set_style_bg_color(b, lv_color_white(), 0);
            lv_obj_set_style_border_color(b, lv_color_white(), 0);
            lv_obj_set_style_border_width(b, 1, 0);
            lv_obj_set_style_border_opa(b, LV_OPA_60, 0);
            lv_obj_set_style_shadow_width(b, 0, 0);
            lv_obj_t* l = lv_label_create(b);
            lv_label_set_text(l, "...");
            lv_obj_set_style_text_font(l, &font_text_14, 0);
            lv_obj_center(l);
            lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);   // does not bubble: no close
            return b;
        };
        nts_btn_follow = mk([](lv_event_t*) { ntsRequestFollowToggle(); });
        nts_btn_bookmark = mk([](lv_event_t*) { ntsRequestBookmarkToggle(); });
        if (!nts.episodeAlias[0]) lv_obj_set_hidden(nts_btn_bookmark, true);
        nts_save_timer = lv_timer_create(ntsSaveButtonsRefresh, 250, NULL);
        ntsSaveButtonsRefresh(nullptr);
    }

    lv_obj_t* body = lv_label_create(text);
    lv_obj_set_width(body, LV_PCT(100));
    lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
    lv_label_set_text(body, nts.description);
    lv_obj_set_style_text_font(body, &font_text_16, 0);
    lv_obj_set_style_text_color(body, COL_TEXT, 0);
    lv_obj_set_style_text_line_space(body, SY(4), 0);

    if (nts.episodeUrl[0]) {
        lv_obj_t* col = lv_obj_create(card);
        lv_obj_remove_style_all(col);
        lv_obj_set_size(col, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(col, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_row(col, SY(8), 0);
        lv_obj_set_event_bubble(col, true);

        const int qr = SMIN(220);
        lv_obj_t* box = lv_obj_create(col);
        lv_obj_remove_style_all(box);
        lv_obj_set_size(box, qr, qr);
        lv_obj_set_style_bg_color(box, lv_color_hex(0xEDE9E1), 0);
        lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(box, SMIN(10), 0);
        lv_obj_set_event_bubble(box, true);
        lv_obj_t* code = lv_qrcode_create(box);
        lv_qrcode_set_size(code, qr - 2 * SMIN(10));
        lv_qrcode_set_dark_color(code, lv_color_hex(0x000000));
        lv_qrcode_set_light_color(code, lv_color_hex(0xEDE9E1));
        lv_qrcode_update(code, nts.episodeUrl, strlen(nts.episodeUrl));
        lv_obj_center(code);

        lv_obj_t* cap = lv_label_create(col);
        lv_label_set_text(cap, is_nts ? "This episode on nts.live" : "More on the web");
        lv_obj_set_style_text_font(cap, &font_text_14, 0);
        lv_obj_set_style_text_color(cap, COL_TEXT2, 0);
    }
}

static void ntsDescClicked(lv_event_t* e) {
    (void)e;
    ntsModalOpen();   // no-op unless a show with a description is on air
}

// The widget we last switched to truncate mode, and what it had before, so it
// can be put back when NTS stops. Cleared if the widget is deleted (theme
// rebuild) so a recycled address is never mistaken for it.
static lv_obj_t* nts_desc_lbl = nullptr;
static lv_obj_t* nts_hooked_lbl = nullptr;   // widget carrying ntsDescClicked
static lv_label_long_mode_t nts_desc_prev_mode = LV_LABEL_LONG_SCROLL_CIRCULAR;
static int32_t nts_desc_prev_h = LV_SIZE_CONTENT;
static bool nts_desc_prev_clickable = false;

static void ntsDescDeleted(lv_event_t* e) {
    lv_obj_t* obj = (lv_obj_t*)lv_event_get_target(e);
    if (obj == nts_desc_lbl) nts_desc_lbl = nullptr;
    if (obj == nts_hooked_lbl) nts_hooked_lbl = nullptr;
}

static void ntsDescApply(bool nts) {
    lv_obj_t* lbl = lbl_next_artist;
    if (nts && lbl && nts_desc_lbl != lbl) {
        if (nts_hooked_lbl != lbl) {
            lv_obj_add_event_cb(lbl, ntsDescClicked, LV_EVENT_CLICKED, NULL);
            lv_obj_add_event_cb(lbl, ntsDescDeleted, LV_EVENT_DELETE, NULL);
            nts_hooked_lbl = lbl;
        }
        nts_desc_lbl = lbl;
        nts_desc_prev_mode = lv_label_get_long_mode(lbl);
        nts_desc_prev_h = lv_obj_get_style_height(lbl, LV_PART_MAIN);
        nts_desc_prev_clickable = lv_obj_is_clickable(lbl);
        // DOT needs a bounded height, otherwise the label wraps instead of
        // truncating.
        lv_obj_set_height(lbl, lv_font_get_line_height(lv_obj_get_style_text_font(lbl, LV_PART_MAIN)));
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_clickable(lbl, true);
        lv_obj_set_ext_click_area(lbl, SMIN(12));
    } else if (!nts && nts_desc_lbl && nts_desc_lbl == lbl) {
        lv_label_set_long_mode(lbl, nts_desc_prev_mode);
        lv_obj_set_height(lbl, nts_desc_prev_h);
        if (!nts_desc_prev_clickable) lv_obj_set_clickable(lbl, false);
        nts_desc_lbl = nullptr;
    }
    if (!nts && nts_modal) ntsModalClose(nullptr);
}

bool ntsDescriptionActive(void) { return nts_desc_lbl != nullptr && nts_desc_lbl == lbl_next_artist; }

// Adapt UI for radio mode - hide/show appropriate controls
void setRadioMode(bool enable) {
    if (is_radio_mode == enable) return; // Already in correct mode

    is_radio_mode = enable;

    if (enable) {
        Serial.println("[RADIO UI] Switching to radio mode");

        // Hide controls not applicable to radio
        // Glass keeps them: on radio they step through the favourite stations.
        const bool skip = themeRadioSkipsFavorites();
        if (btn_next) lv_obj_set_hidden(btn_next, !skip);
        if (btn_prev) lv_obj_set_hidden(btn_prev, !skip);
        if (btn_queue) lv_obj_set_hidden(btn_queue, true);
        if (btn_shuffle) lv_obj_set_hidden(btn_shuffle, true);
        if (btn_repeat) lv_obj_set_hidden(btn_repeat, true);

        // Hide time/progress controls (radio has no duration)
        if (slider_progress) lv_obj_set_hidden(slider_progress, true);
        if (lbl_time) lv_obj_set_hidden(lbl_time, true);
        if (lbl_time_remaining) lv_obj_set_hidden(lbl_time_remaining, true);

        // Hide next track info (no queue in radio)
        if (img_next_album) lv_obj_set_hidden(img_next_album, true);
        if (lbl_next_title) lv_obj_set_hidden(lbl_next_title, true);
        if (lbl_next_artist) lv_obj_set_hidden(lbl_next_artist, true);
        if (lbl_next_header) lv_obj_set_hidden(lbl_next_header, true);

        // A two-line programme name ("Artist - Song Title on Station") is worth
        // the room where the layout has it, which is Classic. The theme decides:
        // on Amber the same 44px box reached down over the title (issue #177).
        themeApplyRadioArtist(true);
        // Hide album label — irrelevant for radio and would overlap with 2-line artist
        if (lbl_album) lv_obj_set_hidden(lbl_album, true);

    } else {
        Serial.println("[RADIO UI] Switching to music mode");

        if (lbl_album) lv_obj_set_hidden(lbl_album, false);

        // Hand the labels back to the theme that built them. This used to write
        // Classic's own numbers - SY(88) for the title, a content-height DOT box
        // for the artist - onto whichever theme was running, so one radio session
        // left Amber's title sitting on its artist until the panel was rebooted
        // (issue #177). Last, so it wins over anything above.
        themeRestoreTrackLabels();

        // Show all music controls
        if (btn_next) lv_obj_set_hidden(btn_next, false);
        if (btn_prev) lv_obj_set_hidden(btn_prev, false);
        if (btn_queue) lv_obj_set_hidden(btn_queue, false);
        if (btn_shuffle) lv_obj_set_hidden(btn_shuffle, false);
        if (btn_repeat) lv_obj_set_hidden(btn_repeat, false);

        // Show time/progress controls
        if (slider_progress) lv_obj_set_hidden(slider_progress, false);
        if (lbl_time) lv_obj_set_hidden(lbl_time, false);
        if (lbl_time_remaining) lv_obj_set_hidden(lbl_time_remaining, false);

        // Show next track info
        if (img_next_album) lv_obj_set_hidden(img_next_album, false);
        if (lbl_next_title) lv_obj_set_hidden(lbl_next_title, false);
        if (lbl_next_artist) lv_obj_set_hidden(lbl_next_artist, false);
        if (lbl_next_header) lv_obj_set_hidden(lbl_next_header, false);
    }
}

// Update UI based on current track type
// Call this at the END of updateUI() to ensure radio mode takes effect
void updateRadioModeUI() {
    SonosDevice* dev = sonos.getCurrentDevice();
    if (!dev) return;

    bool isRadio = dev->isRadioStation;
    setRadioMode(isRadio);

    if (!isRadio) { ntsDescApply(false); amberShelfQr(nullptr); return; }

    // For radio: Use radioStationName for title if available
    // The currentTrack field may contain current song from streamContent
    // or it may contain URL junk - we need to be smart about this

    // Snapshot the Strings under deviceMutex, then work only from the copies.
    //
    // This runs at the END of every updateUI() — immediately after the block
    // that takes this same lock to snapshot title/artist/album for exactly this
    // reason. Reading radioStationName/currentTrack/currentArtist straight out
    // of the shared slot left that fix half-done: the polling task reassigns all
    // three in updateTrackInfo()/updateMediaInfo(), and a String assignment
    // frees the buffer we would still be reading.
    String stationName, curTrack, curArtist, curUri, curMedia;
    if (xSemaphoreTake(sonos.getDeviceMutex(), pdMS_TO_TICKS(30))) {
        stationName = dev->radioStationName;
        curUri      = dev->currentURI;
        curMedia    = dev->mediaURI;
        curTrack    = dev->currentTrack;
        curArtist   = dev->currentArtist;
        xSemaphoreGive(sonos.getDeviceMutex());
    } else {
        return;   // polling is mid-write; skip this tick (retries in ~200ms)
    }

    String displayTitle = "";
    String displayArtist = "";

    // A direct stream often has no station name, and its "track" is just the
    // mount point ("live", "bbc_world_service"). The favourite it was started
    // from knows the real name.
    if (stationName.length() == 0) stationName = favoriteTitleForUri(curMedia, curUri);

    // Priority 1: Use radioStationName from GetMediaInfo (the actual station name)
    if (stationName.length() > 0) {
        displayTitle = stationName;
    }

    // Priority 2: If currentTrack looks valid (not URL junk), use it
    // This could be the current song from streamContent parsing
    if (curTrack.length() > 0) {
        String track = curTrack;
        bool isJunk = (track.indexOf("?") > 0 ||
                      track.indexOf(".mp3") > 0 ||
                      track.indexOf(".m3u8") > 0 ||
                      track.indexOf("accessKey=") > 0 ||
                      track.indexOf("index-cmaf") >= 0 ||
                      track.indexOf("index-ts") >= 0);
        // An identifier rather than words: one token with an underscore, or
        // all lower case ("bbc_world_service", "live", "fip-midfi").
        if (!isJunk && track.indexOf(' ') < 0) {
            bool upper = false;
            for (size_t i = 0; i < track.length(); i++) if (isupper((unsigned char)track[i])) { upper = true; break; }
            if (track.indexOf('_') >= 0 || !upper) isJunk = true;
        }

        if (!isJunk) {
            // If we have a station name, use currentTrack as the "now playing" info
            if (displayTitle.length() > 0) {
                // Station name is set, currentTrack might be the song
                // We could show both but for now, prioritize station name
                // The currentArtist will show the song info
            } else {
                // No station name from GetMediaInfo, use currentTrack
                displayTitle = track;
            }
        }
    }

    // Fallback: Generic label if nothing else works
    if (displayTitle.length() == 0) {
        displayTitle = "Radio Station";
    }

    // Artist: Use currentArtist if available, otherwise "Live Radio"
    if (curArtist.length() > 0) {
        displayArtist = curArtist;
    } else {
        displayArtist = "Live Radio";
    }

    // NTS 1/2: the stream only names the station, so show what is on air.
    // Title = the episode, second line = "NTS 1 · London", and the NEXT shelf
    // (unused on radio) becomes an ON AIR card: time slot, tags, description.
    static NtsNowPlaying nts_now;   // static: ~1KB, keep it off the UI stack
    const bool nts = ntsSnapshot(&nts_now);
    if (nts) {
        displayTitle = nts_now.title;
        char sub[80];
        if (nts_now.location[0])
            snprintf(sub, sizeof(sub), "NTS %u · %s", (unsigned)nts_now.channel, nts_now.location);
        else
            snprintf(sub, sizeof(sub), "NTS %u", (unsigned)nts_now.channel);
        displayArtist = sub;

        char head[48];
        if (nts_now.slot[0]) snprintf(head, sizeof(head), "ON AIR  %s", nts_now.slot);
        else                 strlcpy(head, "ON AIR", sizeof(head));
        setTextIfChanged(lbl_next_header, head);
        setTextIfChanged(lbl_next_title,  nts_now.tags[0] ? nts_now.tags : nts_now.location);
        setTextIfChanged(lbl_next_artist, nts_now.description);
    }
    // The track itself, from NTS's live tracklist (channels and mixtapes),
    // when one is identified. The show stays on the ON AIR card.
    static NtsTrack trk;
    if (ntsTrackSnapshot(&trk)) {
        displayTitle = trk.title;
        String where = nts ? String("NTS ") + String((unsigned)nts_now.channel) : stationName;
        displayArtist = trk.artists[0] ? String(trk.artists) : String("");
        if (where.length()) displayArtist += displayArtist.length() ? String(" \xC2\xB7 ") + where : where;
    }

    // The other stations: the track when one is named, else the show. The ON AIR
    // card has the show (or its tags, when the show is already the title).
    static StationNowPlaying stn;   // static: ~900 bytes, off the UI stack
    const bool sta = !nts && stationSnapshot(&stn);
    const bool sta_card = sta && stn.show[0] &&
                          (stn.trackTitle[0] || stn.tags[0] || stn.description[0] || stn.end);
    bool card_title = nts;
    if (sta) {
        const bool track = stn.trackTitle[0];
        displayTitle  = track ? stn.trackTitle : stn.show;
        displayArtist = track && stn.trackArtist[0]
                        ? String(stn.trackArtist) + " \xC2\xB7 " + stn.station : String(stn.station);
        if (sta_card) {
            char slot[24], head[48];
            formatSlot(stn.start, stn.end, slot, sizeof(slot));
            snprintf(head, sizeof(head), slot[0] ? "ON AIR  %s" : "ON AIR", slot);
            const char* line = track ? stn.show : stn.tags;
            card_title = line[0] != 0;
            setTextIfChanged(lbl_next_header, head);
            setTextIfChanged(lbl_next_title,  line);
            setTextIfChanged(lbl_next_artist, stn.description);
        }
    }
    const bool card = nts || sta_card;
    const bool desc = nts ? nts_now.description[0] != 0 : (sta_card && stn.description[0]);

    // Every tick, not latched: a theme rebuild hands us fresh widgets.
    setHiddenIfChanged(lbl_next_header, !card);
    setHiddenIfChanged(lbl_next_title,  !card_title);
    setHiddenIfChanged(lbl_next_artist, !desc);
    ntsDescApply(desc);
    // Amber only (a no-op elsewhere): a QR code for the show on the shelf.
    amberShelfQr(nts ? nts_now.showUrl : sta_card ? stn.showUrl : nullptr);

    // Update UI labels
    static String last_displayed_title = "";
    static String last_displayed_artist = "";

    // Only log when actually changing
    if (displayTitle != last_displayed_title || displayArtist != last_displayed_artist) {
        Serial.printf("[RADIO UI] Updating display - Title: '%s', Artist: '%s'\n",
                     displayTitle.c_str(), displayArtist.c_str());
        Serial.printf("[RADIO UI] Source data - StationName: '%s', CurrentTrack: '%s', CurrentArtist: '%s'\n",
                     stationName.c_str(), curTrack.c_str(), curArtist.c_str());
        last_displayed_title = displayTitle;
        last_displayed_artist = displayArtist;
    }

    if (lbl_title) {
        lv_label_set_text(lbl_title, displayTitle.c_str());
    }
    if (lbl_artist) {
        lv_label_set_text(lbl_artist, displayArtist.c_str());
    }
}
