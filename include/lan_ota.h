#pragma once

// Firmware updates pushed from a computer on the same network:
//
//     scripts/flash.sh --ota
//
// Call once per mainAppTask iteration. A cheap no-op until an update arrives;
// then it blocks for the whole transfer and ends in a restart, either way.
// Compiled to nothing useful when the build carries no password (CI builds).
void lanOtaTick();
