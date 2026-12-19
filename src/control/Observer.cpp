// See Observer.h.
#include "control/Observer.h"
#include "radio/Utf8.h"

#include <Arduino.h>
#include <MeshCore.h>
#include <Identity.h>
#include <Packet.h>
#include <Utils.h>

#include <sys/stat.h>
#include <sys/time.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <vector>

#ifdef MESHCORE_SDR_MQTT
#include <mosquitto.h>
#endif

namespace observer {

namespace {

Host g_host;

constexpr int kSlots = 3;
const char* kClientVersion = "meshcore-sdr/" FIRMWARE_VERSION;

struct Broker {
  bool enabled = false;
  std::string name, server;
  int port = 443;
  bool websockets = true, tls = true, verify = true;
  std::string auth = "token";  // token | password | none
  std::string username, password, audience;
  bool retain = true;
};

struct Settings {
  bool enabled = false;
  std::string name;            // node name reported; empty = the host's
  std::string iata;            // 3-letter airport code, upper case
  std::string owner, email;    // optional token claims (sent only over verified TLS)
  int status_secs = 300;
  bool packets = true;
  Broker b[kSlots];
};

struct Preset { const char* id; const char* name; const char* server; int port; bool ws, tls; const char* auth; };
// Public brokers whose settings are documented by their operators (see Observer.h sources).
const Preset kPresets[] = {
    {"letsmesh-us", "LetsMesh US", "mqtt-us-v1.letsmesh.net", 443, true, true, "token"},
    {"meshcore-ca", "MeshCore Canada", "mqtt1.meshcore.ca", 443, true, true, "token"},
    {"meshcore-ca2", "MeshCore Canada (backup)", "mqtt2.meshcore.ca", 443, true, true, "token"},
    {"local", "This device (Tezuka broker)", "127.0.0.1", 1883, false, false, "none"},
};

Settings g_set;
std::string g_path;
std::mutex g_mu;  // guards g_set while (re)configuring

std::string pubkeyHex() {
  char key[2 * PUB_KEY_SIZE + 1];
  if (!g_host.id) return "";
  mesh::Utils::toHex(key, g_host.id->pub_key, PUB_KEY_SIZE);
  std::string s = key;
  for (auto& c : s) c = (char)toupper((unsigned char)c);
  return s;
}

std::string jsonEscape(const std::string& s) {
  std::string o;
  for (unsigned char c : utf8Clean(s)) {
    if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
    else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
    else o += (char)c;
  }
  return o;
}

std::string hexUpper(const uint8_t* p, int n) {
  static const char* d = "0123456789ABCDEF";
  std::string s;
  s.reserve(n * 2);
  for (int i = 0; i < n; i++) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
  return s;
}

std::string b64url(const std::string& in) {
  static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string o;
  size_t i = 0;
  for (; i + 2 < in.size(); i += 3) {
    uint32_t v = ((uint8_t)in[i] << 16) | ((uint8_t)in[i + 1] << 8) | (uint8_t)in[i + 2];
    o += t[v >> 18]; o += t[(v >> 12) & 63]; o += t[(v >> 6) & 63]; o += t[v & 63];
  }
  if (i + 1 == in.size()) {
    uint32_t v = (uint8_t)in[i] << 16;
    o += t[v >> 18]; o += t[(v >> 12) & 63];
  } else if (i + 2 == in.size()) {
    uint32_t v = ((uint8_t)in[i] << 16) | ((uint8_t)in[i + 1] << 8);
    o += t[v >> 18]; o += t[(v >> 12) & 63]; o += t[(v >> 6) & 63];
  }
  return o;
}

// UTC ISO-8601 with microseconds, as the Python observers send: 2026-12-15T10:00:00.123456+00:00
std::string isoNow(struct tm* out_tm = nullptr) {
  timeval tv;
  gettimeofday(&tv, nullptr);
  struct tm tm;
  gmtime_r(&tv.tv_sec, &tm);
  if (out_tm) *out_tm = tm;
  char b[64];
  snprintf(b, sizeof b, "%04d-%02d-%02dT%02d:%02d:%02d.%06ld+00:00", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
           tm.tm_hour, tm.tm_min, tm.tm_sec, (long)tv.tv_usec);
  return b;
}

// Token: base64url(header).base64url(claims).HEX(Ed25519 signature), signed by this node's identity.
std::string makeToken(const Broker& b, const std::string& host) {
  std::string key = pubkeyHex();
  long iat = (long)time(nullptr);
  std::string hdr = "{\"alg\":\"Ed25519\",\"typ\":\"JWT\"}";
  std::string claims = "{\"publicKey\":\"" + key + "\",\"iat\":" + std::to_string(iat) +
                       ",\"exp\":" + std::to_string(iat + 3600);
  std::string aud = b.audience.empty() ? host : b.audience;
  claims += ",\"aud\":\"" + jsonEscape(aud) + "\"";
  if (b.tls && b.verify) {  // identity claims only over an authenticated channel
    if (!g_set.owner.empty()) claims += ",\"owner\":\"" + jsonEscape(g_set.owner) + "\"";
    if (!g_set.email.empty()) {
      std::string e = g_set.email;
      for (auto& c : e) c = (char)tolower((unsigned char)c);
      claims += ",\"email\":\"" + jsonEscape(e) + "\"";
    }
  }
  claims += ",\"client\":\"" + std::string(kClientVersion) + "\"}";
  std::string signing = b64url(hdr) + "." + b64url(claims);
  uint8_t sig[SIGNATURE_SIZE];
  g_host.id->sign(sig, (const uint8_t*)signing.data(), (int)signing.size());
  return signing + "." + hexUpper(sig, SIGNATURE_SIZE);
}

std::string topicFor(const char* leaf) {
  return "meshcore/" + g_set.iata + "/" + pubkeyHex() + "/" + leaf;
}

std::string radioString() { return g_host.radio ? g_host.radio() : ""; }

std::string nodeName() {
  if (!g_set.name.empty()) return g_set.name;
  return g_host.name ? g_host.name() : "";
}

std::string statusMessage(bool online, bool with_stats) {
  std::string s = "{\"status\":\"" + std::string(online ? "online" : "offline") + "\",\"timestamp\":\"" + isoNow() +
                  "\",\"origin\":\"" + jsonEscape(nodeName()) + "\",\"origin_id\":\"" + pubkeyHex() +
                  "\",\"radio\":\"" + radioString() + "\",\"model\":\"LibreSDR (software LoRa)\"," +
                  "\"firmware_version\":\"" FIRMWARE_VERSION "\",\"client_version\":\"" + kClientVersion + "\"";
  if (with_stats) {
    RadioStatus rs = g_host.status ? g_host.status() : RadioStatus();
    char b[320];
    snprintf(b, sizeof b,
             ",\"stats\":{\"battery_mv\":%u,\"uptime_secs\":%lu,\"noise_floor\":%d,\"last_rssi\":%d,\"last_snr\":%.2f,"
             "\"recv\":%u,\"sent\":%u,\"recv_errors\":%u,\"tx_air_secs\":%u}",
             g_host.batt_mv ? g_host.batt_mv() : 0u, millis() / 1000UL, (int)rs.noise_floor_dbm, (int)rs.last_rssi,
             rs.last_snr, rs.n_recv, rs.n_sent, rs.n_recv_errors, rs.n_tx_airtime_ms / 1000);
    s += b;
  }
  return s + "}";
}

// ------------------------------------------------------------------ brokers
#ifdef MESHCORE_SDR_MQTT
struct Conn {
  int slot = 0;
  Broker cfg;
  mosquitto* m = nullptr;
  std::atomic<bool> up{false};
  std::string last_error;
};
std::unique_ptr<Conn> g_conn[kSlots];
bool g_lib_init = false;
bool g_wait_clock = false;  // a broker is waiting for the system clock (NTP) before connecting

// Tokens carry iat/exp and TLS checks certificate dates: both need real time, not 1970.
bool clockValid() { return time(nullptr) > 1700000000; }

void setCredentials(Conn* c) {
  if (c->cfg.auth == "token") {
    std::string user = "v1_" + pubkeyHex();
    mosquitto_username_pw_set(c->m, user.c_str(), makeToken(c->cfg, c->cfg.server).c_str());
  } else if (c->cfg.auth == "password") {
    mosquitto_username_pw_set(c->m, c->cfg.username.c_str(), c->cfg.password.c_str());
  }
}

void onConnect(mosquitto* m, void* ud, int rc) {
  Conn* c = (Conn*)ud;
  if (rc != 0) {
    c->last_error = mosquitto_connack_string(rc);
    return;
  }
  c->up = true;
  c->last_error.clear();
  std::string s = statusMessage(true, true);
  mosquitto_publish(m, nullptr, topicFor("status").c_str(), (int)s.size(), s.data(), 0, c->cfg.retain);
  fprintf(stderr, "observer: connected to %s\n", c->cfg.server.c_str());
}

void onDisconnect(mosquitto*, void* ud, int rc) {
  Conn* c = (Conn*)ud;
  c->up = false;
  if (rc != 0 && c->last_error.empty()) c->last_error = mosquitto_strerror(rc);
  setCredentials(c);  // tokens expire: sign a fresh one before the library reconnects
}

void stopConn(int i) {
  if (!g_conn[i]) return;
  Conn* c = g_conn[i].get();
  if (c->up) {
    std::string s = statusMessage(false, false);
    mosquitto_publish(c->m, nullptr, topicFor("status").c_str(), (int)s.size(), s.data(), 0, c->cfg.retain);
  }
  mosquitto_disconnect(c->m);
  mosquitto_loop_stop(c->m, true);
  mosquitto_destroy(c->m);
  g_conn[i].reset();
}

void startConn(int i) {
  const Broker& b = g_set.b[i];
  if (!g_set.enabled || !b.enabled || b.server.empty() || g_set.iata.empty()) return;
  if (!g_lib_init) { mosquitto_lib_init(); g_lib_init = true; }
  if (!clockValid()) { g_wait_clock = true; return; }
  auto c = std::make_unique<Conn>();
  c->slot = i;
  c->cfg = b;
  std::string id = "meshcore_" + pubkeyHex();
  id = id.substr(0, 23);
  if (i > 0) id += "_" + std::to_string(i);
  c->m = mosquitto_new(id.c_str(), true, c.get());
  if (!c->m) return;
  if (b.websockets) {
#if defined(LIBMOSQUITTO_VERSION_NUMBER) && LIBMOSQUITTO_VERSION_NUMBER >= 2001000
    if (mosquitto_int_option(c->m, MOSQ_OPT_TRANSPORT, MOSQ_T_WEBSOCKETS) != MOSQ_ERR_SUCCESS)
      c->last_error = "this libmosquitto has no client WebSocket support";
    mosquitto_string_option(c->m, MOSQ_OPT_HTTP_PATH, "/");
#else
    c->last_error = "WebSockets need libmosquitto 2.1 or newer";
#endif
  }
  if (b.tls) {
    struct stat st;
    mosquitto_int_option(c->m, MOSQ_OPT_TLS_USE_OS_CERTS, 1);
    if (stat("/etc/ssl/certs", &st) == 0) mosquitto_tls_set(c->m, nullptr, "/etc/ssl/certs", nullptr, nullptr, nullptr);
    mosquitto_tls_opts_set(c->m, b.verify ? 1 : 0, nullptr, nullptr);
    mosquitto_tls_insecure_set(c->m, !b.verify);
  }
  setCredentials(c.get());
  std::string off = statusMessage(false, false);
  mosquitto_will_set(c->m, topicFor("status").c_str(), (int)off.size(), off.data(), 0, b.retain);
  mosquitto_connect_callback_set(c->m, onConnect);
  mosquitto_disconnect_callback_set(c->m, onDisconnect);
  mosquitto_reconnect_delay_set(c->m, 5, 300, true);
  int rc = mosquitto_connect_async(c->m, b.server.c_str(), b.port, 60);
  if (rc != MOSQ_ERR_SUCCESS) c->last_error = mosquitto_strerror(rc);
  mosquitto_loop_start(c->m);
  g_conn[i] = std::move(c);
}

void publishAll(const char* leaf, const std::string& payload) {
  std::string t = topicFor(leaf);
  for (auto& c : g_conn)
    if (c && c->up) mosquitto_publish(c->m, nullptr, t.c_str(), (int)payload.size(), payload.data(), 0, false);
}
#endif

void restartAll() {
#ifdef MESHCORE_SDR_MQTT
  g_wait_clock = false;
  for (int i = 0; i < kSlots; i++) { stopConn(i); startConn(i); }
#endif
}

// ------------------------------------------------------------------ settings file
std::string onoff(bool b) { return b ? "on" : "off"; }
bool parseBool(const std::string& v) { return v == "on" || v == "1" || v == "true" || v == "yes"; }

bool setKey(Settings& s, const std::string& k, const std::string& v) {
  if (k == "enabled") s.enabled = parseBool(v);
  else if (k == "name") s.name = v.substr(0, 31);
  else if (k == "iata") {
    s.iata.clear();
    for (char c : v) if (isalnum((unsigned char)c)) s.iata += (char)toupper((unsigned char)c);
  }
  else if (k == "owner") s.owner = v;
  else if (k == "email") s.email = v;
  else if (k == "packets") s.packets = parseBool(v);
  else if (k == "status_secs") s.status_secs = std::max(60, atoi(v.c_str()));
  else if (k.size() > 3 && k[0] == 'b' && k[1] >= '1' && k[1] < '1' + kSlots && k[2] == '.') {
    Broker& b = s.b[k[1] - '1'];
    std::string f = k.substr(3);
    if (f == "enabled") b.enabled = parseBool(v);
    else if (f == "name") b.name = v;
    else if (f == "server") b.server = v;
    else if (f == "port") b.port = atoi(v.c_str());
    else if (f == "transport") b.websockets = v == "websockets" || v == "ws";
    else if (f == "tls") b.tls = parseBool(v);
    else if (f == "verify") b.verify = parseBool(v);
    else if (f == "auth") { if (v != "token" && v != "password" && v != "none") return false; b.auth = v; }
    else if (f == "username") b.username = v;
    else if (f == "password") b.password = v;
    else if (f == "audience") b.audience = v;
    else if (f == "retain") b.retain = parseBool(v);
    else if (f == "preset") {
      for (auto& p : kPresets)
        if (v == p.id) {
          b.name = p.name; b.server = p.server; b.port = p.port; b.websockets = p.ws; b.tls = p.tls;
          b.verify = p.tls; b.auth = p.auth; b.audience.clear();
          return true;
        }
      return false;
    }
    else return false;
  } else return false;
  return true;
}

void save() {
  std::ofstream f(g_path + ".tmp", std::ios::trunc);
  f << "enabled=" << onoff(g_set.enabled) << "\nname=" << g_set.name << "\niata=" << g_set.iata << "\nowner=" << g_set.owner
    << "\nemail=" << g_set.email << "\npackets=" << onoff(g_set.packets) << "\nstatus_secs=" << g_set.status_secs << "\n";
  for (int i = 0; i < kSlots; i++) {
    const Broker& b = g_set.b[i];
    std::string p = "b" + std::to_string(i + 1) + ".";
    f << p << "enabled=" << onoff(b.enabled) << "\n" << p << "name=" << b.name << "\n" << p << "server=" << b.server
      << "\n" << p << "port=" << b.port << "\n" << p << "transport=" << (b.websockets ? "websockets" : "tcp") << "\n"
      << p << "tls=" << onoff(b.tls) << "\n" << p << "verify=" << onoff(b.verify) << "\n" << p << "auth=" << b.auth
      << "\n" << p << "username=" << b.username << "\n" << p << "password=" << b.password << "\n" << p
      << "audience=" << b.audience << "\n" << p << "retain=" << onoff(b.retain) << "\n";
  }
  f.close();
  chmod((g_path + ".tmp").c_str(), 0600);  // may hold broker passwords
  rename((g_path + ".tmp").c_str(), g_path.c_str());
}

void load() {
  std::ifstream f(g_path);
  std::string line;
  while (std::getline(f, line)) {
    size_t eq = line.find('=');
    if (eq != std::string::npos) setKey(g_set, line.substr(0, eq), line.substr(eq + 1));
  }
}

}  // namespace

std::string describe() {
  std::string s = "{\"enabled\":" + std::string(g_set.enabled ? "true" : "false") + ",\"name\":\"" +
                  jsonEscape(g_set.name) + "\",\"origin\":\"" + jsonEscape(nodeName()) + "\",\"origin_id\":\"" +
                  pubkeyHex() + "\",\"iata\":\"" + jsonEscape(g_set.iata) +
                  "\",\"owner\":\"" + jsonEscape(g_set.owner) + "\",\"email\":\"" + jsonEscape(g_set.email) +
                  "\",\"packets\":" + (g_set.packets ? "true" : "false") + ",\"status_secs\":" +
                  std::to_string(g_set.status_secs) + ",\"brokers\":[";
  for (int i = 0; i < kSlots; i++) {
    const Broker& b = g_set.b[i];
    bool up = false;
    std::string err;
#ifdef MESHCORE_SDR_MQTT
    if (g_conn[i]) { up = g_conn[i]->up; err = g_conn[i]->last_error; }
    else if (g_wait_clock && g_set.enabled && b.enabled) err = "waiting for clock (NTP)";
#endif
    if (!up && err.empty() && g_set.enabled && b.enabled)
      err = g_set.iata.empty() ? "needs a region code" : b.server.empty() ? "no server set" : "";
    s += std::string(i ? "," : "") + "{\"enabled\":" + (b.enabled ? "true" : "false") + ",\"name\":\"" + jsonEscape(b.name) +
         "\",\"server\":\"" + jsonEscape(b.server) + "\",\"port\":" + std::to_string(b.port) + ",\"transport\":\"" +
         (b.websockets ? "websockets" : "tcp") + "\",\"tls\":" + (b.tls ? "true" : "false") + ",\"verify\":" +
         (b.verify ? "true" : "false") + ",\"auth\":\"" + b.auth + "\",\"username\":\"" + jsonEscape(b.username) +
         "\",\"password_set\":" + (b.password.empty() ? "false" : "true") + ",\"audience\":\"" + jsonEscape(b.audience) +
         "\",\"retain\":" + (b.retain ? "true" : "false") + ",\"connected\":" + (up ? "true" : "false") +
         ",\"error\":\"" + jsonEscape(err) + "\"}";
  }
  s += "],\"presets\":[";
  for (size_t i = 0; i < sizeof kPresets / sizeof kPresets[0]; i++)
    s += std::string(i ? "," : "") + "{\"id\":\"" + kPresets[i].id + "\",\"name\":\"" + kPresets[i].name + "\"}";
  // Plain-language reason when reporting is switched on but nothing can be sent.
  std::string problem;
  if (g_set.enabled) {
    bool any = false;
    for (int i = 0; i < kSlots; i++) any |= g_set.b[i].enabled && !g_set.b[i].server.empty();
    if (g_set.iata.empty()) problem = "Not reporting: set a region code (IATA) and press Save";
    else if (!any) problem = "Not reporting: turn on a server below";
  }
  s += "],\"problem\":\"" + jsonEscape(problem) + "\",\"topic_base\":\"" + jsonEscape("meshcore/" + g_set.iata + "/" + pubkeyHex()) + "\"}";
  return s;
}

namespace {
unsigned long g_last_status = 0;
}  // namespace

void setHost(const Host& h) { g_host = h; }

void begin(const std::string& data_dir) {
  g_path = data_dir + "/observer.conf";
  load();
  restartAll();
}

void loop() {
#ifdef MESHCORE_SDR_MQTT
  if (!g_set.enabled) return;
  static unsigned long last_clock_check = 0;
  if (g_wait_clock && millis() - last_clock_check > 10000) {
    last_clock_check = millis();
    if (clockValid()) restartAll();
  }
  if (millis() - g_last_status >= (unsigned long)g_set.status_secs * 1000UL) {
    g_last_status = millis();
    publishAll("status", statusMessage(true, true));
  }
#endif
}

void onPacket(bool tx, const uint8_t* raw, int len, float snr, float rssi, float score, uint32_t airtime_ms) {
#ifdef MESHCORE_SDR_MQTT
  if (!g_set.enabled || !g_set.packets) return;
  bool any = false;
  for (auto& c : g_conn) any |= c && c->up;
  if (!any) return;
  mesh::Packet pkt;
  if (!pkt.readFrom(raw, (uint8_t)len)) return;
  struct tm tm;
  std::string ts = isoNow(&tm);
  char hm[24], dmy[40];
  snprintf(hm, sizeof hm, "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
  snprintf(dmy, sizeof dmy, "%d/%d/%d", tm.tm_mday, tm.tm_mon + 1, tm.tm_year + 1900);
  std::string s = "{\"origin\":\"" + jsonEscape(nodeName()) + "\",\"origin_id\":\"" + pubkeyHex() +
                  "\",\"timestamp\":\"" + ts + "\",\"type\":\"PACKET\",\"direction\":\"" + (tx ? "tx" : "rx") +
                  "\",\"time\":\"" + hm + "\",\"date\":\"" + dmy + "\",\"len\":\"" + std::to_string(len) +
                  "\",\"packet_type\":\"" + std::to_string(pkt.getPayloadType()) + "\",\"route\":\"" +
                  (pkt.isRouteDirect() ? "D" : "F") + "\",\"payload_len\":\"" + std::to_string(pkt.payload_len) +
                  "\",\"raw\":\"" + hexUpper(raw, len) + "\"";
  if (!tx) {
    uint8_t h[MAX_HASH_SIZE];
    pkt.calculatePacketHash(h);
    s += ",\"SNR\":\"" + std::to_string((int)snr) + "\",\"RSSI\":\"" + std::to_string((int)rssi) + "\",\"score\":\"" +
         std::to_string((int)(score * 1000)) + "\",\"duration\":\"" + std::to_string(airtime_ms) + "\",\"hash\":\"" +
         hexUpper(h, MAX_HASH_SIZE) + "\"";
    uint8_t t = pkt.getPayloadType();
    if (pkt.isRouteDirect() && pkt.payload_len >= 2 &&
        (t == PAYLOAD_TYPE_PATH || t == PAYLOAD_TYPE_REQ || t == PAYLOAD_TYPE_RESPONSE || t == PAYLOAD_TYPE_TXT_MSG)) {
      char path[16];
      snprintf(path, sizeof path, "%02X -> %02X", pkt.payload[1], pkt.payload[0]);  // as MeshCore's logRx
      s += ",\"path\":\"" + std::string(path) + "\"";
    }
  }
  s += "}";
  publishAll("packets", s);
#else
  (void)tx; (void)raw; (void)len; (void)snr; (void)rssi; (void)score; (void)airtime_ms;
#endif
}

// observer                      -> settings + connection state (JSON, passwords hidden)
// observer set <key> <value>    -> enabled, iata, owner, email, packets, status_secs,
//                                  b<1-3>.{enabled,name,server,port,transport,tls,verify,auth,
//                                          username,password,audience,retain,preset}
// observer reconnect
bool command(const std::string& cmd, std::string& reply) {
  if (cmd == "observer") { reply = describe(); return true; }
  if (cmd == "observer reconnect") { restartAll(); reply = "OK"; return true; }
  if (cmd.rfind("observer set ", 0) == 0) {
    std::string rest = cmd.substr(13);
    size_t sp = rest.find(' ');
    std::string k = rest.substr(0, sp), v = sp == std::string::npos ? "" : rest.substr(sp + 1);
    if (!setKey(g_set, k, v)) { reply = "Err - unknown setting or value: " + k; return true; }
    save();
    restartAll();
    reply = "OK";
    return true;
  }
  return false;
}

}  // namespace observer
