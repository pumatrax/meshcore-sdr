// "Variant" definition for MeshCore on LibreSDR: the objects examples expect.
#pragma once
#include <Arduino.h>
#include <Mesh.h>
#include <helpers/SensorManager.h>
#include "LinuxBoard.h"
#include "sdr/SdrDevice.h"

// MESHCORE_SDR_KISS: the app shares the radio through the modem service (meshcore-sdr-modem).
// Otherwise it drives the AD9361 itself.
#ifdef MESHCORE_SDR_KISS
#include "radio/KissRadio.h"
using RadioDriver = KissRadio;
extern std::string g_kiss_host;
extern int g_kiss_port;
#else
#include "radio/SDRRadio.h"
using RadioDriver = SDRRadio;
#endif

extern LinuxBoard board;
extern RadioDriver radio_driver;
extern LinuxRTCClock rtc_clock;
extern SensorManager sensors;

// Set by main() before MeshCore's setup() runs.
extern sdr::SdrConfig g_sdr_config;
extern float g_rssi_calibration;

bool radio_init();
mesh::LocalIdentity radio_new_identity();
