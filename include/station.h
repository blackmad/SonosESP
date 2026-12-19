/**
 * Station sidebands: what is on air on stations that don't say so in their
 * stream (Worldwide FM, KEXP, WNYC, WQXR, FIP, FIP Jazz), from the station's own
 * JSON API. NTS is separate (nts.h).
 *
 * Only the station that is playing is polled, one small request at a time.
 *
 * Threading: stationPollStep() runs on the Sonos polling task, the only writer.
 * stationSnapshot() may be called from any task; it copies under a spinlock.
 */
#pragma once

#include <Arduino.h>
#include "station_parse.h"

// Once per polling cycle with the transport's media URI (what was started) and
// track URI (what it resolved to). Returns true if it used the network.
bool stationPollStep(bool isRadio, const String& mediaUri, const String& uri);

// What is on air now. False (and *out zeroed) when the station is not one we
// know, or it names neither a show nor a track at the moment.
bool stationSnapshot(StationNowPlaying* out);

// The network slot shared by the sidebands (nts.cpp and station.cpp); polling
// task only. Enter defers rather than waits when art or another HTTPS session
// is busy: false means try again in a few seconds.
bool sidebandNetEnter(const char* tag);
void sidebandNetLeave(void);
