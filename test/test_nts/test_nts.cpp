/**
 * Host tests for include/nts_parse.h
 *
 *     pio test -e native
 */

#include <unity.h>
#include "nts_parse.h"

using namespace nts;

void setUp() {}
void tearDown() {}

static void test_uri_channels() {
    TEST_ASSERT_EQUAL(1, channelFromUri("aac://https://stream-relay-geo.ntslive.net/stream?client=Sonos"));
    TEST_ASSERT_EQUAL(2, channelFromUri("aac://https://stream-relay-geo.ntslive.net/stream2?client=Sonos"));
    TEST_ASSERT_EQUAL(2, channelFromUri("x-rincon-mp3radio://stream-relay-geo.ntslive.net/stream2"));
    TEST_ASSERT_EQUAL(1, channelFromUri("x-sonosapi-hls:https%3a%2f%2fstream-relay-geo.ntslive.net%2fstream%3fx"));
    TEST_ASSERT_EQUAL(0, channelFromUri("x-sonosapi-stream:s123456?sid=254&flags=8224&sn=0"));
    TEST_ASSERT_EQUAL(0, channelFromUri("x-rincon-mp3radio://stream-relay-geo.ntslive.net/"));
    TEST_ASSERT_EQUAL(0, channelFromUri(nullptr));
    // NTS's own Sonos service.
    TEST_ASSERT_EQUAL(1, channelFromUri("x-sonosapi-stream:nts1?sid=230&flags=8292&sn=2"));
    TEST_ASSERT_EQUAL(2, channelFromUri("x-sonosapi-stream:nts2?sid=230&flags=8292&sn=2"));
    TEST_ASSERT_EQUAL(0, channelFromUri("x-sonosapi-stream:nts12?sid=230"));
    TEST_ASSERT_EQUAL_STRING("nts2", streamIdFromUri("x-sonosapi-stream:nts2?sid=230&flags=8292&sn=2"));
    // ...and what the speaker resolves those to
    TEST_ASSERT_EQUAL(1, channelFromUri("x-rincon-mp3radio://https://audio-edge-sb7rk.ams.i.radiomast.io/nts1"));
    TEST_ASSERT_EQUAL(2, channelFromUri("x-rincon-mp3radio://https://audio-edge-sb7rk.ams.i.radiomast.io/nts2"));
    TEST_ASSERT_EQUAL(0, channelFromUri("aac://https://audio-edge-sb7rk.ams.i.radiomast.io/69ccea30-e40f"));
    // Mixtapes from the NTS service: named by genre, not by mixtape number
    TEST_ASSERT_EQUAL_STRING("expansions", streamIdFromUri("x-sonosapi-stream:jazz?sid=230&flags=8232&sn=2"));
    TEST_ASSERT_EQUAL_STRING("slow-focus", streamIdFromUri("x-sonosapi-stream:ambient?sid=230&flags=8292&sn=2"));
    TEST_ASSERT_EQUAL_STRING("field-recordings", streamIdFromUri("x-sonosapi-stream:fieldrecordings?sid=230"));
    TEST_ASSERT_EQUAL_STRING("poolside", streamIdFromUri("x-sonosapi-stream:poolside?flags=8292&sid=230"));
    TEST_ASSERT_NULL(streamIdFromUri("x-sonosapi-stream:jazz?sid=268&flags=8232"));   // another service
    TEST_ASSERT_NULL(streamIdFromUri("x-sonosapi-stream:jazz?sid=2301"));
    TEST_ASSERT_NULL(streamIdFromUri("x-sonosapi-stream:jazzy?sid=230"));
    TEST_ASSERT_EQUAL(0, channelFromUri("x-sonosapi-stream:jazz?sid=230"));
}

static void test_name_channels() {
    TEST_ASSERT_EQUAL(1, channelFromName("NTS 1"));
    TEST_ASSERT_EQUAL(2, channelFromName("NTS 2"));
    TEST_ASSERT_EQUAL(1, channelFromName("NTS Radio 1"));
    TEST_ASSERT_EQUAL(2, channelFromName("nts live 2"));
    TEST_ASSERT_EQUAL(2, channelFromName("NTS: Channel 2"));
    TEST_ASSERT_EQUAL(1, channelFromName("NTS1"));
    TEST_ASSERT_EQUAL(0, channelFromName("NTS 12"));
    TEST_ASSERT_EQUAL(0, channelFromName("NTS Radio"));
    TEST_ASSERT_EQUAL(0, channelFromName("Live Events 1"));
    TEST_ASSERT_EQUAL(0, channelFromName("NTSC Radio 1"));
    TEST_ASSERT_EQUAL(0, channelFromName("BBC Radio 1"));
    TEST_ASSERT_EQUAL(0, channelFromName(""));
}

static void test_detect_prefers_uri() {
    TEST_ASSERT_EQUAL(2, detectChannel("https://stream-relay-geo.ntslive.net/stream2", "NTS 1", ""));
    TEST_ASSERT_EQUAL(1, detectChannel("x-sonosapi-stream:s1?sid=254", "NTS 1", ""));
    TEST_ASSERT_EQUAL(2, detectChannel("x-sonosapi-stream:s1?sid=254", "", "NTS 2"));
    TEST_ASSERT_EQUAL(0, detectChannel("x-sonosapi-stream:s1?sid=254", "Radio X", "Song"));
}

static void test_iso() {
    int64_t t = 0;
    TEST_ASSERT_TRUE(parseIsoUtc("1970-01-01T00:00:00Z", &t));
    TEST_ASSERT_EQUAL_INT64(0, t);
    TEST_ASSERT_TRUE(parseIsoUtc("2026-11-29T22:00:00Z", &t));
    TEST_ASSERT_EQUAL_INT64(1795989600LL, t);
    TEST_ASSERT_TRUE(parseIsoUtc("2024-02-29T12:34:56Z", &t));
    TEST_ASSERT_EQUAL_INT64(1709210096LL, t);
    TEST_ASSERT_FALSE(parseIsoUtc("2026-11-29T22:00:00+01:00", &t));
    TEST_ASSERT_FALSE(parseIsoUtc("2026-11-29", &t));
    TEST_ASSERT_FALSE(parseIsoUtc(nullptr, &t));
}

static void test_fold() {
    char out[128];
    foldForPanel("An hour of the biwa (\xE7\x90\xB5\xE7\x90\xB6), a lute", out, sizeof(out));
    TEST_ASSERT_EQUAL(0, strcmp(out, "An hour of the biwa, a lute"));
    foldForPanel("DON\xE2\x80\x99T ASSUME \xE2\x80\x94 Bj\xC3\xB6rk\xE2\x80\xA6", out, sizeof(out));
    TEST_ASSERT_EQUAL(0, strcmp(out, "DON'T ASSUME - Bj\xC3\xB6rk..."));
    foldForPanel("line one\n\nline   two ", out, sizeof(out));
    TEST_ASSERT_EQUAL(0, strcmp(out, "line one line two"));
    foldForPanel("abcdefghij", out, 5);
    TEST_ASSERT_EQUAL(0, strcmp(out, "abcd"));
    foldForPanel(nullptr, out, sizeof(out));
    TEST_ASSERT_EQUAL(0, strcmp(out, ""));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_uri_channels);
    RUN_TEST(test_name_channels);
    RUN_TEST(test_detect_prefers_uri);
    RUN_TEST(test_iso);
    RUN_TEST(test_fold);
    return UNITY_END();
}
