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
#include <string>

namespace observer {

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
