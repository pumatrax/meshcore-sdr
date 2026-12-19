#include "control/NodeDb.h"
#include "radio/Utf8.h"

#include <Arduino.h>
#include <Identity.h>
#include <MeshCore.h>
#include <Packet.h>
#include <Utils.h>
#include <helpers/AdvertDataHelpers.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <vector>

namespace nodedb {
namespace {

struct Node {
  std::string key;      // full public key, upper-case hex
  std::string name;
  int type = 0;         // ADV_TYPE_*
  bool has_loc = false;
  double lat = 0, lon = 0;
  long last_heard = 0;  // unix time
  uint32_t last_advert_ts = 0;  // advert timestamp, as BaseChatMesh's last_advert_timestamp (not saved)
  int hops = -1;        // path length when last heard (0 = direct neighbour)
  float snr = 0, rssi = 0;
  unsigned count = 0;
};

const size_t kMaxNodes = 300;
std::mutex g_mu;
std::map<std::string, Node> g_nodes;
std::string g_file;
bool g_dirty = false;
unsigned long g_last_save = 0;

std::string esc(const std::string& s) {
  std::string o;
  for (unsigned char c : utf8Clean(s)) {
    if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
    else if (c < 0x20) o += ' ';
    else o += (char)c;
  }
  return o;
}

// Names go in a tab-separated file: keep them free of tabs and newlines.
std::string clean(const char* s) {
  std::string o;
  for (const char* p = s; *p; p++) o += (*p == '\t' || *p == '\n' || *p == '\r') ? ' ' : *p;
  return o;
}

void load() {
  std::ifstream f(g_file);
  std::string line;
  while (std::getline(f, line)) {
    std::vector<std::string> c;
    std::stringstream ss(line);
    std::string cell;
    while (std::getline(ss, cell, '\t')) c.push_back(cell);
    if (c.size() < 11 || c[0].size() != 2 * PUB_KEY_SIZE) continue;
    Node n;
    n.key = c[0];
    n.name = c[1];
    n.type = atoi(c[2].c_str());
    n.has_loc = c[3] == "1";
    n.lat = atof(c[4].c_str());
    n.lon = atof(c[5].c_str());
    n.last_heard = atol(c[6].c_str());
    n.hops = atoi(c[7].c_str());
    n.snr = (float)atof(c[8].c_str());
    n.rssi = (float)atof(c[9].c_str());
    n.count = (unsigned)atol(c[10].c_str());
    g_nodes[n.key] = n;
  }
}

void save() {
  std::string tmp = g_file + ".tmp";
  {
    std::ofstream f(tmp, std::ios::trunc);
    if (!f) return;
    for (auto& kv : g_nodes) {
      const Node& n = kv.second;
      char b[160];
      snprintf(b, sizeof b, "\t%d\t%d\t%.6f\t%.6f\t%ld\t%d\t%.2f\t%.1f\t%u\n", n.type, n.has_loc ? 1 : 0, n.lat, n.lon,
               n.last_heard, n.hops, n.snr, n.rssi, n.count);
      f << n.key << '\t' << n.name << b;
    }
  }
  rename(tmp.c_str(), g_file.c_str());
}

void evictOldest() {
  while (g_nodes.size() > kMaxNodes) {
    auto oldest = g_nodes.begin();
    for (auto it = g_nodes.begin(); it != g_nodes.end(); ++it)
      if (it->second.last_heard < oldest->second.last_heard) oldest = it;
    g_nodes.erase(oldest);
  }
}

const char* typeName(int t) {
  switch (t) {
    case ADV_TYPE_CHAT: return "companion";
    case ADV_TYPE_REPEATER: return "repeater";
    case ADV_TYPE_ROOM: return "room";
    case ADV_TYPE_SENSOR: return "sensor";
    default: return "unknown";
  }
}

}  // namespace

void begin(const std::string& data_dir) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_file = data_dir + "/nodes.tsv";
  load();
}

void onReceived(const uint8_t* raw, int len, float snr, float rssi) {
  if (len <= 0 || len > 255) return;
  mesh::Packet pkt;
  if (!pkt.readFrom(raw, (uint8_t)len) || pkt.getPayloadType() != PAYLOAD_TYPE_ADVERT) return;
  // Advert payload, as parsed by mesh::Mesh: public key, timestamp, signature, app data.
  const int hdr = PUB_KEY_SIZE + 4 + SIGNATURE_SIZE;
  if (pkt.payload_len < hdr) return;
  mesh::Identity id(&pkt.payload[0]);
  uint32_t ts;
  memcpy(&ts, &pkt.payload[PUB_KEY_SIZE], 4);
  const uint8_t* sig = &pkt.payload[PUB_KEY_SIZE + 4];
  const uint8_t* app = &pkt.payload[hdr];
  int app_len = pkt.payload_len - hdr;
  if (app_len > MAX_ADVERT_DATA_SIZE) app_len = MAX_ADVERT_DATA_SIZE;
  // Check the signature the same way Mesh::onRecvPacket does, so nobody can plant names.
  uint8_t msg[PUB_KEY_SIZE + 4 + MAX_ADVERT_DATA_SIZE];
  memcpy(msg, id.pub_key, PUB_KEY_SIZE);
  memcpy(msg + PUB_KEY_SIZE, &ts, 4);
  memcpy(msg + PUB_KEY_SIZE + 4, app, app_len);
  if (!id.verify(sig, msg, PUB_KEY_SIZE + 4 + app_len)) return;
  AdvertDataParser ad(app, (uint8_t)app_len);
  if (!ad.isValid()) return;

  char hex[2 * PUB_KEY_SIZE + 1];
  mesh::Utils::toHex(hex, id.pub_key, PUB_KEY_SIZE);
  std::lock_guard<std::mutex> lk(g_mu);
  auto found = g_nodes.find(hex);
  // As BaseChatMesh::onAdvertRecv: an advert not newer than the last one from this node is a
  // repeat (relayed copies carry the same timestamp), so only the first copy heard counts.
  if (found != g_nodes.end() && ts <= found->second.last_advert_ts) return;
  Node& n = g_nodes[hex];
  n.last_advert_ts = ts;
  bool changed = n.key.empty() || (ad.hasName() && n.name != clean(ad.getName())) || n.type != ad.getType();
  n.key = hex;
  if (ad.hasName()) n.name = clean(ad.getName());
  n.type = ad.getType();
  if (ad.hasLatLon() && (ad.getIntLat() != 0 || ad.getIntLon() != 0)) {
    changed |= !n.has_loc || n.lat != ad.getLat() || n.lon != ad.getLon();
    n.has_loc = true;
    n.lat = ad.getLat();
    n.lon = ad.getLon();
  }
  n.last_heard = (long)time(nullptr);
  // Flood: hops = path length. Direct with an empty path = zero-hop advert (Mesh::sendZeroHop), i.e. heard directly.
  n.hops = (pkt.isRouteFlood() || pkt.getPathHashCount() == 0) ? pkt.getPathHashCount() : -1;
  n.snr = snr;
  n.rssi = rssi;
  n.count++;
  evictOldest();
  g_dirty = true;
  if (changed) g_last_save = 0;   // new node, name or location: save soon
}

void maintain() {
  // flash-friendly: save at most every 10 minutes unless something important changed
  unsigned long now = millis();
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_dirty || g_file.empty()) return;
  if (g_last_save != 0 && now - g_last_save < 600000UL) return;
  if (g_last_save == 0 && now < 5000) return;
  save();
  g_dirty = false;
  g_last_save = now ? now : 1;
}

std::string nameFor(const std::string& prefix) {
  std::lock_guard<std::mutex> lk(g_mu);
  for (auto& kv : g_nodes)
    if (strncasecmp(kv.first.c_str(), prefix.c_str(), prefix.size()) == 0) return kv.second.name;
  return "";
}

bool locationFor(const std::string& prefix, double& lat, double& lon) {
  std::lock_guard<std::mutex> lk(g_mu);
  for (auto& kv : g_nodes)
    if (strncasecmp(kv.first.c_str(), prefix.c_str(), prefix.size()) == 0 && kv.second.has_loc) {
      lat = kv.second.lat;
      lon = kv.second.lon;
      return true;
    }
  return false;
}

std::string json(size_t limit) {
  std::lock_guard<std::mutex> lk(g_mu);
  std::vector<const Node*> v;
  for (auto& kv : g_nodes) v.push_back(&kv.second);
  std::sort(v.begin(), v.end(), [](const Node* a, const Node* b) { return a->last_heard > b->last_heard; });
  if (v.size() > limit) v.resize(limit);
  long now = (long)time(nullptr);
  std::string o = "[";
  for (size_t i = 0; i < v.size(); i++) {
    const Node& n = *v[i];
    char b[256];
    snprintf(b, sizeof b, "\",\"type\":\"%s\",\"heard_secs_ago\":%ld,\"hops\":%d,\"snr\":%.1f,\"rssi\":%.0f,\"count\":%u",
             typeName(n.type), now - n.last_heard, n.hops, n.snr, n.rssi, n.count);
    o += i ? "," : "";
    o += "{\"key\":\"" + n.key + "\",\"name\":\"" + esc(n.name) + b;
    if (n.has_loc) {
      snprintf(b, sizeof b, ",\"lat\":%.6f,\"lon\":%.6f", n.lat, n.lon);
      o += b;
    }
    o += "}";
  }
  return o + "]";
}

void clear() {
  std::lock_guard<std::mutex> lk(g_mu);
  g_nodes.clear();
  g_dirty = true;
  g_last_save = 0;
}

}  // namespace nodedb
