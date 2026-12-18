// Build-time defaults for MeshCore on LibreSDR (force-included into every MeshCore TU).
// All of these are runtime-configurable via the MeshCore CLI / web UI and persisted in prefs.
#pragma once
#define RP2040_PLATFORM 1      // selects MeshCore's Arduino-FS code paths (implemented in src/port)
#define LIBRESDR_PLATFORM 1
#define ETHERNET_ENABLED 1     // MeshCore CLI hooks -> src/control (TCP + MQTT), not real Ethernet
#ifndef LORA_FREQ
#define LORA_FREQ 910.525      // MeshCore USA/Canada preset
#endif
#ifndef LORA_BW
#define LORA_BW 62.5
#endif
#ifndef LORA_SF
#define LORA_SF 7
#endif
#ifndef LORA_CR
#define LORA_CR 5
#endif
#ifndef LORA_TX_POWER
#define LORA_TX_POWER 7        // dBm; AD9361 tops out around +7 dBm without an external PA
#endif
#ifndef ADVERT_NAME
#define ADVERT_NAME "LibreSDR Repeater"   // each app's default name (CMake sets the room's)
#endif
#define ADVERT_LAT 0.0
#define ADVERT_LON 0.0
#define ADMIN_PASSWORD "password"
#define MAX_NEIGHBOURS 50
#define FIRMWARE_VERSION "v1-sdr"
