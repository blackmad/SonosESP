#pragma once
#include <Arduino.h>

// The room chosen on the panel going away (unplugged, switched off, off the
// network) used to leave the panel talking to nothing: "Device Not Connected",
// and every button dead while the rest of the house played on. Now another room
// stands in, and the chosen one is taken back when it reappears. The stand-in is
// never saved, so a restart still begins with the chosen room.

// Mark `idx` as standing in for the saved room `home` (named `homeName`).
void roomFallbackBegin(const String& home, const String& homeName, int idx);
// mainAppTask, every loop. Cheap: it looks once every two seconds.
void roomFallbackTick();
