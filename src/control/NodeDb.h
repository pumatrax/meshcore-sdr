// Nodes heard on air, learnt from their adverts (name, type, location, hops, signal).
// Used for neighbour names and the dashboard map. Persisted to <data_dir>/nodes.tsv.
// MeshCore's own repeater code is not involved: this only reads packets the radio received.
#pragma once
#include <cstdint>
#include <string>

namespace nodedb {

void begin(const std::string& data_dir);
// Every good packet the radio received (raw MeshCore packet bytes).
void onReceived(const uint8_t* raw, int len, float snr, float rssi);
// Save if anything changed since the last save (called from the main loop; rate limited).
void maintain();
// Name for a public key hex prefix, or "" if unknown.
std::string nameFor(const std::string& hex_prefix);
// Location for a public key hex prefix; false if unknown or not shared.
bool locationFor(const std::string& hex_prefix, double& lat, double& lon);
// JSON array of known nodes, most recently heard first (at most `limit`).
std::string json(size_t limit);
void clear();

}  // namespace nodedb
