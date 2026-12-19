/**
 * Host tests for include/station_parse.h
 *
 *     pio test -e native
 */

#include <unity.h>
#include "station_parse.h"
#include "fixtures.h"

using namespace station;

void setUp() {}
void tearDown() {}

static const char* labelFor(const char* media, const char* track = "") {
    const Station* s = find(media, track);
    return s ? s->label : "";
}

// As the firmware does it: through the filter, so a field missing from the
// filter fails here too.
static JsonDocument load(const char* json, Kind k) {
    JsonDocument filter, doc;
    filterFor(k, filter);
    TEST_ASSERT_FALSE(deserializeJson(doc, json, DeserializationOption::Filter(filter),
                                      DeserializationOption::NestingLimit(16)));
    return doc;
}

static void test_find_service() {
    TEST_ASSERT_EQUAL_STRING("Worldwide FM", labelFor("x-sonosapi-stream:r%3A445550?sid=268&flags=8292&sn=11"));
    TEST_ASSERT_EQUAL_STRING("KEXP", labelFor("x-sonosapi-stream:r%3a401040?sid=268&flags=8232&sn=11"));
    TEST_ASSERT_EQUAL_STRING("WNYC", labelFor("x-sonosapi-stream:r%3A409342?sid=268&flags=8292&sn=11"));
    TEST_ASSERT_EQUAL_STRING("WQXR", labelFor("x-sonosapi-stream:r%3A409345?sid=268&flags=8292&sn=11"));
    TEST_ASSERT_EQUAL_STRING("FIP", labelFor("x-sonosapi-stream:station%3AFIP?sid=585&flags=8292&sn=7"));
    TEST_ASSERT_EQUAL_STRING("FIP Jazz", labelFor("x-sonosapi-stream:station%3AFIP_JAZZ?sid=585&flags=8292&sn=7"));
    // As the controller stores them: media URI decoded, track URI with &amp;.
    TEST_ASSERT_EQUAL_STRING("KEXP", labelFor("x-sonosapi-stream:r:401040?sid=268&flags=8232&sn=11"));
    TEST_ASSERT_EQUAL_STRING("KEXP", labelFor("", "x-sonosapi-stream:r%3a401040?sid=268&amp;flags=8232&amp;sn=11"));
    TEST_ASSERT_EQUAL_STRING("FIP", labelFor("x-sonosapi-stream:station:FIP?sid=585&flags=8232&sn=7", "aac://https://example.com/x"));
    // Ids are only unique within a service, and must match whole.
    TEST_ASSERT_EQUAL_STRING("", labelFor("x-sonosapi-stream:r%3A401040?sid=254"));
    TEST_ASSERT_EQUAL_STRING("", labelFor("x-sonosapi-stream:r%3A4010401?sid=268"));
    TEST_ASSERT_EQUAL_STRING("", labelFor("x-sonosapi-stream:station%3AFIP_ROCK?sid=585"));
    TEST_ASSERT_EQUAL_STRING("", labelFor("x-sonosapi-stream:nts1?sid=230"));
}

static void test_find_stream() {
    TEST_ASSERT_EQUAL_STRING("KEXP", labelFor("", "aac://https://kexp.streamguys1.com/kexp160.aac?x=1"));
    TEST_ASSERT_EQUAL_STRING("FIP", labelFor("x-rincon-mp3radio://https://icecast.radiofrance.fr/fip-hifi.aac"));
    TEST_ASSERT_EQUAL_STRING("FIP Jazz", labelFor("x-rincon-mp3radio://icecast.radiofrance.fr/fipjazz-midfi.mp3"));
    TEST_ASSERT_EQUAL_STRING("", labelFor("x-rincon-mp3radio://icecast.radiofrance.fr/fiprock-midfi.mp3"));
    TEST_ASSERT_EQUAL_STRING("WNYC", labelFor("x-rincon-mp3radio://FM939.wnyc.org:8000/wnycfm"));
    TEST_ASSERT_EQUAL_STRING("", labelFor("", ""));
    TEST_ASSERT_EQUAL_STRING("", labelFor(nullptr, nullptr));
    TEST_ASSERT_EQUAL_STRING("", labelFor("x-rincon:RINCON_123"));
}

// One station under two addresses, which is how the player finds its favourite.
static void test_same_station() {
    const Station* bare = find("x-rincon-mp3radio://icecast.radiofrance.fr/fip-midfi.mp3",
                               "x-rincon-mp3radio://http://icecast.radiofrance.fr/fip-midfi.mp3");
    TEST_ASSERT_NOT_NULL(bare);
    TEST_ASSERT_TRUE(bare == find("x-sonosapi-stream:station%3AFIP?sid=585&flags=8292&sn=7"));
    TEST_ASSERT_FALSE(bare == find("x-sonosapi-stream:station%3AFIP_JAZZ?sid=585&flags=8292&sn=7"));
}

static void test_iso() {
    TEST_ASSERT_EQUAL_INT64(1797616800LL, isoEpoch("2026-12-18T18:00:00.000Z"));
    TEST_ASSERT_EQUAL_INT64(1797616800LL, isoEpoch("2026-12-18T10:00:00-08:00"));
    TEST_ASSERT_EQUAL_INT64(1797616800LL, isoEpoch("2026-12-18T23:30:00+0530"));
    TEST_ASSERT_EQUAL_INT64(0, isoEpoch("2026-12-18T18:00:00"));
    TEST_ASSERT_EQUAL_INT64(0, isoEpoch("2026-12-18T18:00:00 nope"));
    TEST_ASSERT_EQUAL_INT64(0, isoEpoch(nullptr));
}

static void test_worldwide() {
    StationNowPlaying s = {};
    TEST_ASSERT_TRUE(parseWorldwideFm(load(WWFM, Kind::WorldwideFm), &s));
    TEST_ASSERT_EQUAL_STRING("Boxout FM: Su Real w/ Irie Dance Crew", s.show);
    TEST_ASSERT_EQUAL_STRING("https://www.worldwidefm.net/episode/boxout-fm-su-real-w-irie-dance-crew", s.showUrl);
    TEST_ASSERT_EQUAL_INT64(isoEpoch("2026-12-03T15:00:00Z"), s.end);
    TEST_ASSERT_EQUAL_STRING("", s.trackTitle);

    s = {};   // description is a document here, and there is no schedule entry
    TEST_ASSERT_TRUE(parseWorldwideFm(load(WWFM_RICH, Kind::WorldwideFm), &s));
    TEST_ASSERT_EQUAL_STRING("WWFM Playlist", s.show);
    TEST_ASSERT_EQUAL_STRING("", s.description);
    TEST_ASSERT_EQUAL_STRING("", s.showUrl);
}

static void test_kexp() {
    StationNowPlaying s = {};
    long id = 0;
    TEST_ASSERT_TRUE(parseKexpPlay(load(KEXP_PLAY, Kind::Kexp), &s, &id));
    TEST_ASSERT_EQUAL(68525, id);
    TEST_ASSERT_EQUAL_STRING("The Season", s.trackTitle);
    TEST_ASSERT_EQUAL_STRING("Ela Orleans", s.trackArtist);

    JsonDocument filter, doc;
    filterKexpShow(filter);
    TEST_ASSERT_FALSE(deserializeJson(doc, KEXP_SHOW, DeserializationOption::Filter(filter)));
    TEST_ASSERT_TRUE(parseKexpShow(doc, &s));
    TEST_ASSERT_EQUAL_STRING("Variety Mix", s.show);
    TEST_ASSERT_EQUAL_STRING("Rock \xC2\xB7 Eclectic", s.tags);   // its own name left out
    TEST_ASSERT_EQUAL_STRING("With Sean", s.description);
    TEST_ASSERT_EQUAL_STRING("The Season", s.trackTitle);          // the play is kept

    s = {};
    TEST_ASSERT_TRUE(parseKexpPlay(load("{\"results\":[{\"show\":1,\"play_type\":\"airbreak\"}]}", Kind::Kexp), &s, &id));
    TEST_ASSERT_EQUAL_STRING("", s.trackTitle);
    TEST_ASSERT_FALSE(parseKexpPlay(load("{\"results\":[]}", Kind::Kexp), &s, &id));
}

static void test_nypr() {
    StationNowPlaying s = {};
    TEST_ASSERT_TRUE(parseNypr(load(WNYC, Kind::Nypr), &s, 1796710000));
    TEST_ASSERT_EQUAL_STRING("BBC World Service", s.show);
    TEST_ASSERT_EQUAL(0, strncmp(s.description, "BBC World Service delivers", 26));   // no <p>
    TEST_ASSERT_EQUAL_STRING("https://www.wnyc.org/shows/bbc-world-service", s.showUrl);
    TEST_ASSERT_EQUAL_INT64(1796706000LL, s.start);
    TEST_ASSERT_EQUAL_INT64(1796724000LL, s.end);
    TEST_ASSERT_EQUAL_STRING("", s.trackTitle);

    s = {};
    TEST_ASSERT_TRUE(parseNypr(load(WQXR, Kind::Nypr), &s, 1796719600));
    TEST_ASSERT_EQUAL_STRING("New York At Night", s.show);
    TEST_ASSERT_EQUAL_STRING("Sonata in D Major, D 384", s.trackTitle);
    TEST_ASSERT_EQUAL_STRING("Franz Schubert, Gil Shaham, G\xC3\xB6ran S\xC3\xB6llscher", s.trackArtist);
    TEST_ASSERT_EQUAL_INT64(1796719515LL + 872, s.trackEnd);

    s = {};   // the piece is over: the show stays
    TEST_ASSERT_TRUE(parseNypr(load(WQXR, Kind::Nypr), &s, 1796720400));
    TEST_ASSERT_EQUAL_STRING("New York At Night", s.show);
    TEST_ASSERT_EQUAL_STRING("", s.trackTitle);
}

static void test_fip() {
    StationNowPlaying s = {};
    TEST_ASSERT_TRUE(parseRadioFrance(load(FIP_SONG, Kind::RadioFrance), &s, 1796307600));
    TEST_ASSERT_EQUAL_STRING("Eric Legnini", s.trackArtist);
    TEST_ASSERT_EQUAL_STRING("Horace vorace", s.trackTitle);
    TEST_ASSERT_EQUAL_INT64(1796307769LL, s.trackEnd);
    s = {};
    TEST_ASSERT_TRUE(parseRadioFrance(load(FIP_SLOGAN, Kind::RadioFrance), &s, 1796307600));
    TEST_ASSERT_EQUAL_STRING("", s.trackTitle);
}

static void test_wrong_shape() {
    StationNowPlaying s = {};
    TEST_ASSERT_FALSE(parseNypr(load("{\"error\":\"x\"}", Kind::Nypr), &s, 0));
    TEST_ASSERT_FALSE(parseRadioFrance(load("[]", Kind::RadioFrance), &s, 0));
    TEST_ASSERT_FALSE(parseWorldwideFm(load("{\"success\":false}", Kind::WorldwideFm), &s));
}

static void test_text() {
    char out[64];
    cleanText("<p>Grandma&#039;s &amp; <b>Streep</b></p>", out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("Grandma's & Streep", out);
    cleanText("1 < 2 & 3", out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("1 < 2 & 3", out);
    char small[12] = "abc";
    TEST_ASSERT_FALSE(appendPart(small, sizeof(small), ", ", "too long here"));
    TEST_ASSERT_EQUAL_STRING("abc", small);
    copyUrl("https://example.com/far-too-long", small, sizeof(small));
    TEST_ASSERT_EQUAL_STRING("", small);
}

static void test_schedule() {
    StationNowPlaying s = {};
    strcpy(s.show, "Show");
    s.end = 10000;
    TEST_ASSERT_EQUAL(300, nextPollS(s, 5000, 60, 300, 60));    // far off: the cap
    TEST_ASSERT_EQUAL(105, nextPollS(s, 9900, 60, 300, 60));    // just after it ends
    TEST_ASSERT_EQUAL(60,  nextPollS(s, 10100, 60, 300, 60));   // overdue: the floor
    TEST_ASSERT_EQUAL(60,  nextPollS(s, 0, 60, 300, 60));       // no clock
    strcpy(s.trackTitle, "Song");
    TEST_ASSERT_EQUAL(60,  nextPollS(s, 5000, 60, 300, 60));    // unknown length
    s.trackEnd = 5200;
    TEST_ASSERT_EQUAL(205, nextPollS(s, 5000, 60, 300, 60));

    dropStale(&s, 5250);
    TEST_ASSERT_EQUAL_STRING("Song", s.trackTitle);
    dropStale(&s, 5300);
    TEST_ASSERT_EQUAL_STRING("", s.trackTitle);
    TEST_ASSERT_EQUAL_STRING("Show", s.show);
    dropStale(&s, 10601);
    TEST_ASSERT_EQUAL_STRING("", s.show);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_find_service);
    RUN_TEST(test_find_stream);
    RUN_TEST(test_same_station);
    RUN_TEST(test_iso);
    RUN_TEST(test_worldwide);
    RUN_TEST(test_kexp);
    RUN_TEST(test_nypr);
    RUN_TEST(test_fip);
    RUN_TEST(test_wrong_shape);
    RUN_TEST(test_text);
    RUN_TEST(test_schedule);
    return UNITY_END();
}
