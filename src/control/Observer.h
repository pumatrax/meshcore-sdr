// MQTT "observer" uplink: reports every packet this node hears or sends, plus periodic status,
// to community analyzer brokers (LetsMesh, MeshCore Canada, ...) or any MQTT broker.
//
// Wire format follows the community observer tools (Cisien/meshcoretomqtt,
// agessaman/meshcore-packet-capture), so existing analyzers accept it unchanged:
//   topics   meshcore/{IATA}/{PUBKEY}/packets and .../status
//   auth     username "v1_<PUBKEY>", password = Ed25519-signed token made with this node's own
//            MeshCore identity (LocalIdentity::sign), no external key needed.
// It taps the radio driver, so MeshCore itself is unmodified and keeps repeating as usual.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include "radio/RadioTypes.h"

namespace mesh { class LocalIdentity; }

namespace observer {

// What the observer reports as: the program it runs in supplies these. The repeater's built-in
// observer uses the repeater's identity and name; the stand-alone Observer app its own.
struct Host {
  const mesh::LocalIdentity* id = nullptr;   // signs broker tokens; its public key names the observer
  std::function<std::string()> name;         // node name (the "name" setting overrides it if set)
  std::function<std::string()> radio;        // "freq,bw,sf,cr" as in the community format
  std::function<RadioStatus()> status;
  std::function<unsigned()> batt_mv;
};
void setHost(const Host& h);   // before begin()

// Load settings from <data_dir>/observer.conf and connect any enabled brokers.
void begin(const std::string& data_dir);
// Main-loop housekeeping (periodic status).
void loop();
// Called by the radio driver for every good packet received (tx=false) or sent (tx=true).
void onPacket(bool tx, const uint8_t* raw, int len, float snr, float rssi, float score, uint32_t airtime_ms);

// Settings and connection state as JSON (passwords omitted).
std::string describe();

// "observer ..." commands from the dashboard / TCP console. Returns true if handled.
bool command(const std::string& cmd, std::string& reply);

}  // namespace observer
