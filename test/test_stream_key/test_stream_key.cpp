/**
 * Host tests for include/stream_key.h
 *
 *     pio test -e native
 *
 * The pairs are what a speaker really reported against the favourite that
 * started it (December 2026).
 */

#include <unity.h>
#include "stream_key.h"

static char a[160], b[160];

static const char* key(const char* uri, char* out) {
    streamkey::make(uri, out, 160);
    return out;
}

void setUp() {}
void tearDown() {}

static void test_plain_streams() {
    TEST_ASSERT_EQUAL_STRING("host/path", key("x-rincon-mp3radio://http://host/path?x=1", a));
    TEST_ASSERT_EQUAL_STRING("host/path", key("x-rincon-mp3radio://host/path/", a));
    TEST_ASSERT_EQUAL_STRING("stream.live.vc.bbcmedia.co.uk/bbc_world_service",
        key("  x-rincon-mp3radio://stream.live.vc.bbcmedia.co.uk/bbc_world_service ", a));
    TEST_ASSERT_EQUAL_STRING("host/live", key("https://Host/live", a));
    TEST_ASSERT_EQUAL_STRING("", key("", a));
    TEST_ASSERT_EQUAL_STRING("", key(nullptr, a));
}

static void test_service_stations_match_their_favourite() {
    // myTuner: favourite has %3A and flags=8292, the speaker %3a and 8232
    TEST_ASSERT_EQUAL_STRING("sid268:r%3a407147",
        key("x-sonosapi-stream:r%3A407147?sid=268&flags=8292&sn=11", a));
    TEST_ASSERT_EQUAL_STRING(a, key("x-sonosapi-stream:r%3a407147?sid=268&flags=8232&sn=11", b));
    // Radio France
    TEST_ASSERT_EQUAL_STRING(key("x-sonosapi-stream:station%3AFIP_JAZZ?sid=585&flags=8292&sn=7", a),
                             key("x-sonosapi-stream:station%3afip_jazz?sid=585&flags=8232&sn=7", b));
    // NTS
    TEST_ASSERT_EQUAL_STRING("sid230:jazz", key("x-sonosapi-stream:jazz?sid=230&flags=8292&sn=2", a));
}

static void test_service_is_part_of_the_key() {
    TEST_ASSERT_TRUE(strcmp(key("x-sonosapi-stream:jazz?sid=230", a),
                            key("x-sonosapi-stream:jazz?sid=999", b)) != 0);
    TEST_ASSERT_EQUAL_STRING("sid230:nts1", key("x-sonosapi-radio:nts1?sid=230", a));
    TEST_ASSERT_EQUAL_STRING("s1", key("x-sonosapi-stream:s1", a));   // no query
}

static void test_small_buffer_is_terminated() {
    char tiny[6];
    streamkey::make("x-rincon-mp3radio://host/path", tiny, sizeof(tiny));
    TEST_ASSERT_EQUAL_STRING("host/", tiny);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_plain_streams);
    RUN_TEST(test_service_stations_match_their_favourite);
    RUN_TEST(test_service_is_part_of_the_key);
    RUN_TEST(test_small_buffer_is_terminated);
    return UNITY_END();
}
