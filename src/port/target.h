// "Variant" definition for MeshCore on LibreSDR: the objects examples expect.
#pragma once
#include <Arduino.h>
#include <Mesh.h>
#include <helpers/SensorManager.h>
#include "LinuxBoard.h"
#include "radio/SDRRadio.h"
#include "sdr/SdrDevice.h"

extern LinuxBoard board;
extern SDRRadio radio_driver;
extern LinuxRTCClock rtc_clock;
extern SensorManager sensors;

// Set by main() before MeshCore's setup() runs.
extern sdr::SdrConfig g_sdr_config;
extern float g_rssi_calibration;

bool radio_init();
mesh::LocalIdentity radio_new_identity();
