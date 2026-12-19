#pragma once
#include <Arduino.h>

// From the player appearing to the first speaker answering: say on screen what
// the panel is waiting for, and keep a favourite tapped meanwhile. UI task only.

// Call once per mainAppTask iteration.
void startupTick();

// True if no speaker is ready yet and this tap was kept, to be played once one
// is. The latest tap wins. Always false once a speaker has answered.
bool startupKeepTap(const String& id, const String& itemXML);
