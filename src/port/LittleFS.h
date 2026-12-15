#pragma once
#include "FS.h"
// MeshCore's RP2040 code paths use a global LittleFS object; on Linux it is a
// directory on disk (see LinuxPlatform.cpp / --data-dir).
extern fs::FS LittleFS;
