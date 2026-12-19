// See ControlChannel.h. Threads here only queue incoming commands; every MeshCore call
// happens on the main loop thread, through the ethernet_* hooks below.
#include "control/ControlChannel.h"
#include "control/Observer.h"
#include "control/NodeDb.h"
#include "radio/Utf8.h"

#include <Arduino.h>
#include <helpers/nrf52/EthernetCLI.h>
#include "MyMesh.h"
#include "target.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#ifdef MESHCORE_SDR_MQTT
#include <mosquitto.h>
#endif

extern MyMesh the_mesh;  // defined in MeshCore's examples/simple_repeater/main.cpp


namespace control {

Config g_config;

namespace {

enum class Source { Tcp, Mqtt };

struct Command {
  Source source;
  int client_id;  // TCP client, or 0
  std::string text;
};

std::mutex g_mu;  // guards g_queue and g_clients
std::deque<Command> g_queue;
std::map<int, int> g_clients;  // TCP client id -> fd
Command g_current;             // command being executed (main thread only)
bool g_has_current = false;

void enqueue(Source src, int client_id, std::string text) {
  while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' ')) text.pop_back();
  if (text.empty()) return;
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_queue.size() < 64) g_queue.push_back({src, client_id, std::move(text)});
}

std::string jsonEscape(const std::string& s) {
  std::string o;
  o.reserve(s.size() + 8);
  for (unsigned char c : utf8Clean(s)) {
    switch (c) {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\t': o += "\\t"; break;
      default:
        if (c < 0x20) {
          char b[8];
          snprintf(b, sizeof b, "\\u%04x", c);
          o += b;
        } else {
          o += (char)c;
        }
    }
  }
  return o;
}

// Run a read-only MeshCore CLI command and return its reply.
std::string cli(const char* cmd) {
  char buf[160];
  char reply[256];
  reply[0] = 0;
  snprintf(buf, sizeof buf, "%s", cmd);
  the_mesh.handleCommand(0, buf, reply);
  return reply;
}

// A MeshCore reply that is already a JSON object, or null.
std::string jsonOrNull(const std::string& s) {
  return (!s.empty() && s.front() == '{' && s.back() == '}') ? s : "null";
}

// ---------------------------------------------------------------- TCP line server
std::atomic<bool> g_tcp_run{false};

void tcpServer(int listen_fd) {
  std::map<int, std::string> partial;  // client id -> unterminated input
  int next_id = 1;
  while (g_tcp_run) {
    std::vector<pollfd> fds{{listen_fd, POLLIN, 0}};
    std::vector<int> ids;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      for (auto& kv : g_clients) {
        fds.push_back({kv.second, POLLIN, 0});
        ids.push_back(kv.first);
      }
    }
    if (poll(fds.data(), fds.size(), 500) <= 0) continue;
    if (fds[0].revents & POLLIN) {
      int fd = accept(listen_fd, nullptr, nullptr);
      if (fd >= 0) {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_clients.size() < 8) g_clients[next_id++] = fd; else close(fd);
      }
    }
    for (size_t i = 1; i < fds.size(); i++) {
      if (!fds[i].revents) continue;
      int id = ids[i - 1];
      char buf[512];
      ssize_t n = recv(fds[i].fd, buf, sizeof buf, 0);
      if (n <= 0) {
        std::lock_guard<std::mutex> lk(g_mu);
        close(fds[i].fd);
        g_clients.erase(id);
        partial.erase(id);
        continue;
      }
      std::string& acc = partial[id];
      acc.append(buf, n);
      size_t pos;
      while ((pos = acc.find_first_of("\r\n")) != std::string::npos) {
        enqueue(Source::Tcp, id, acc.substr(0, pos));
        acc.erase(0, pos + 1);
      }
      if (acc.size() > 1024) acc.clear();
    }
  }
}

void tcpReply(int client_id, const std::string& text) {
  std::lock_guard<std::mutex> lk(g_mu);
  auto it = g_clients.find(client_id);
  if (it == g_clients.end()) return;
  std::string line = text + "\n";
  send(it->second, line.data(), line.size(), MSG_NOSIGNAL);
}

bool startTcp() {
  if (g_config.tcp_port <= 0) return false;
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(g_config.tcp_port);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(fd, (sockaddr*)&a, sizeof a) != 0 || listen(fd, 4) != 0) {
    fprintf(stderr, "control: cannot listen on 127.0.0.1:%d: %s\n", g_config.tcp_port, strerror(errno));
    close(fd);
    return false;
  }
  g_tcp_run = true;
  std::thread(tcpServer, fd).detach();
  fprintf(stderr, "control: CLI on 127.0.0.1:%d\n", g_config.tcp_port);
  return true;
}

// ---------------------------------------------------------------- MQTT
#ifdef MESHCORE_SDR_MQTT
mosquitto* g_mosq = nullptr;
std::atomic<bool> g_mqtt_up{false};

// Tezuka convention: the device publishes state/<path>, the dashboard publishes cmd/<path>.
std::string topic(const char* leaf) { return "state/" + g_config.topic + "/" + leaf; }
std::string cmdTopic() { return "cmd/" + g_config.topic + "/cli"; }

void mqttPublish(const std::string& t, const std::string& payload, bool retain) {
  if (g_mosq && g_mqtt_up) mosquitto_publish(g_mosq, nullptr, t.c_str(), (int)payload.size(), payload.data(), 0, retain);
}

void onConnect(mosquitto* m, void*, int rc) {
  if (rc != 0) return;
  g_mqtt_up = true;
  mosquitto_subscribe(m, nullptr, cmdTopic().c_str(), 0);
  std::string on = "1";
  mosquitto_publish(m, nullptr, topic("online").c_str(), 1, on.data(), 0, true);
  fprintf(stderr, "control: MQTT connected, commands on %s\n", cmdTopic().c_str());
}

void onDisconnect(mosquitto*, void*, int) { g_mqtt_up = false; }

void onMessage(mosquitto*, void*, const mosquitto_message* msg) {
  if (!msg->payload || msg->payloadlen <= 0) return;
  enqueue(Source::Mqtt, 0, std::string((const char*)msg->payload, msg->payloadlen));
}

void startMqtt() {
  if (g_config.mqtt_host.empty()) return;
  mosquitto_lib_init();
  // one client id per app (the broker drops an older connection with the same id)
  std::string id = "meshcore-sdr-" + g_config.topic;
  for (auto& ch : id) if (ch == '/') ch = '-';
  g_mosq = mosquitto_new(id.c_str(), true, nullptr);
  if (!g_mosq) return;
  std::string off = "0";
  mosquitto_will_set(g_mosq, topic("online").c_str(), 1, off.data(), 0, true);
  mosquitto_connect_callback_set(g_mosq, onConnect);
  mosquitto_disconnect_callback_set(g_mosq, onDisconnect);
  mosquitto_message_callback_set(g_mosq, onMessage);
  mosquitto_reconnect_delay_set(g_mosq, 1, 30, true);
  // connect_async + loop_start: the library thread keeps retrying if the broker is not up yet.
  mosquitto_connect_async(g_mosq, g_config.mqtt_host.c_str(), g_config.mqtt_port, 30);
  mosquitto_loop_start(g_mosq);
}
#endif

void deliver(const Command& c, const std::string& reply) {
  if (c.source == Source::Tcp) {
    tcpReply(c.client_id, reply);
  }
#ifdef MESHCORE_SDR_MQTT
  else {
    mqttPublish(topic("reply"), "{\"cmd\":\"" + jsonEscape(c.text) + "\",\"reply\":\"" + jsonEscape(reply) + "\"}",
                false);
  }
#endif
}

// RX gain chosen on the dashboard ("agc" or dB), kept in <data_dir>/sdr.conf across restarts.
std::string sdrConfPath() { return g_config.data_dir + "/sdr.conf"; }

#ifdef MESHCORE_SDR_KISS
// The radio is shared: gain and RSSI calibration are set on the modem service (dashboard MeshCore page).
bool applyGain(const std::string&) { return false; }
#else
bool applyGain(const std::string& v) {
  double db = v == "agc" ? -100 : atof(v.c_str());
  return radio_driver.setRxGain(db);
}
#endif

void loadSdrConf() {
  std::ifstream f(sdrConfPath());
  std::string line;
  while (std::getline(f, line))
    if (line.rfind("rx_gain=", 0) == 0) {
      std::string v = line.substr(8);
      fprintf(stderr, "control: RX gain %s (from sdr.conf): %s\n", v.c_str(), applyGain(v) ? "ok" : "failed");
    }
}

void saveSdrConf(const std::string& gain) {
  std::string tmp = sdrConfPath() + ".tmp";
  {
    std::ofstream f(tmp, std::ios::trunc);
    f << "rx_gain=" << gain << "\n";
  }
  rename(tmp.c_str(), sdrConfPath().c_str());
}

// MQTT analyzer reporting (control/Observer.cpp): part of the repeater when it owns the radio;
// on the shared modem only in the Observer app (the repeater program run with --observer).
bool observerOn() {
#ifdef MESHCORE_SDR_KISS
  return g_config.observer;
#else
  return true;
#endif
}

// Commands that belong to the SDR port rather than MeshCore. Returns true if handled.
bool localCommand(const std::string& cmd, std::string& reply) {
  if (cmd == "status") {
    reply = statusJson();
    return true;
  }
  if (observerOn() && observer::command(cmd, reply)) return true;
#ifdef MESHCORE_SDR_KISS
  if (cmd.rfind("sdr gain ", 0) == 0 || cmd.rfind("sdr cal ", 0) == 0) {
    reply = "Err - the radio is shared: set RX gain and calibration on the dashboard's MeshCore page";
    return true;
  }
#endif
  if (cmd.rfind("sdr gain ", 0) == 0) {   // sdr gain agc | <0..73>  (saved)
    std::string v = cmd.substr(9);
    if (v != "agc") {
      char b[16];
      snprintf(b, sizeof b, "%.0f", std::max(0.0, std::min(73.0, atof(v.c_str()))));
      v = b;
    }
    if (applyGain(v)) {
      saveSdrConf(v);
      reply = "OK - RX gain " + (v == "agc" ? std::string("automatic (AGC)") : v + " dB");
    } else {
      reply = "Err - gain not applied";
    }
    return true;
  }
  if (cmd == "nodes clear") {
    nodedb::clear();
    reply = "OK - heard-nodes list cleared";
    return true;
  }
  if (cmd.rfind("sdr batt ", 0) == 0) {
    board.batt_milli_volts = (uint16_t)atoi(cmd.c_str() + 9);
    reply = "OK";
    return true;
  }
#ifndef MESHCORE_SDR_KISS
  if (cmd.rfind("sdr cal ", 0) == 0) {
    radio_driver.setRssiCalibration((float)atof(cmd.c_str() + 8));
    reply = "OK";
    return true;
  }
#endif
  return false;
}

unsigned long g_last_status = 0;

#ifdef MESHCORE_SDR_ROOM
// The room server's posts, for the dashboard. MeshCore keeps them private to its MyMesh (a
// cyclic queue of the last MAX_UNSYNCED_POSTS, in RAM); they are read here without changing
// MeshCore: an explicit template instantiation may name private members ([temp.explicit]).
template <typename Tag, typename Tag::type M>
struct Expose { friend typename Tag::type get(Tag) { return M; } };
struct RoomPostsTag { typedef PostInfo (MyMesh::*type)[MAX_UNSYNCED_POSTS]; friend type get(RoomPostsTag); };
struct RoomNextTag { typedef int MyMesh::*type; friend type get(RoomNextTag); };
template struct Expose<RoomPostsTag, &MyMesh::posts>;
template struct Expose<RoomNextTag, &MyMesh::next_post_idx>;

// Oldest first: {"t":<room clock>,"from":<author key, 8 bytes hex>,"self":<posted by the room>,"text":...}
std::string roomPostsJson() {
  const PostInfo* posts = the_mesh.*get(RoomPostsTag());
  int next = the_mesh.*get(RoomNextTag());
  std::string out = "[";
  for (int k = 0; k < MAX_UNSYNCED_POSTS; k++) {
    const PostInfo& p = posts[(next + k) % MAX_UNSYNCED_POSTS];
    if (p.post_timestamp == 0) continue;  // never used
    char from[17];
    mesh::Utils::toHex(from, p.author.pub_key, 8);
    char head[96];
    snprintf(head, sizeof head, "%s{\"t\":%lu,\"from\":\"%s\",\"self\":%s,\"text\":\"", out.size() > 1 ? "," : "",
             (unsigned long)p.post_timestamp, from, p.author.matches(the_mesh.self_id) ? "true" : "false");
    out += head;
    out += jsonEscape(std::string(p.text, strnlen(p.text, sizeof p.text))) + "\"}";
  }
  return out + "]";
}

// MeshCore's room server keeps its posts in RAM only, so a restart (or a firmware update) would
// empty the room. They are kept in <data_dir>/room_posts as well, saved whenever a post arrives
// and put back into MeshCore's queue at start. Members tell the room at login which posts they
// already have ("sync since"), so restored posts are only sent to those who missed them.
// File: "MCRP1", then oldest first: author key (32 bytes), timestamp (u32), text length (u8), text.
std::string roomPostsPath() { return g_config.data_dir + "/room_posts"; }
uint32_t g_room_saved = 0;  // timestamp of the newest post on file

uint32_t roomNewest() {
  const PostInfo* posts = the_mesh.*get(RoomPostsTag());
  int next = the_mesh.*get(RoomNextTag());
  return posts[(next + MAX_UNSYNCED_POSTS - 1) % MAX_UNSYNCED_POSTS].post_timestamp;
}

void roomPostsLoad() {
  FILE* f = fopen(roomPostsPath().c_str(), "rb");
  if (!f) return;
  PostInfo* posts = the_mesh.*get(RoomPostsTag());
  int& next = the_mesh.*get(RoomNextTag());
  char magic[5];
  int n = 0;
  if (fread(magic, 1, 5, f) == 5 && memcmp(magic, "MCRP1", 5) == 0) {
    uint8_t key[PUB_KEY_SIZE], len;
    uint32_t t;
    while (fread(key, 1, sizeof key, f) == sizeof key && fread(&t, 1, 4, f) == 4 && fread(&len, 1, 1, f) == 1) {
      PostInfo& p = posts[next];
      memset(&p, 0, sizeof p);
      if (len > MAX_POST_TEXT_LEN || fread(p.text, 1, len, f) != len) break;
      p.author = mesh::Identity(key);
      p.post_timestamp = t;
      next = (next + 1) % MAX_UNSYNCED_POSTS;
      n++;
    }
  }
  fclose(f);
  g_room_saved = roomNewest();
  fprintf(stderr, "control: %d room posts restored from %s\n", n, roomPostsPath().c_str());
}

void roomPostsSave() {
  const PostInfo* posts = the_mesh.*get(RoomPostsTag());
  int next = the_mesh.*get(RoomNextTag());
  std::string tmp = roomPostsPath() + ".tmp";
  FILE* f = fopen(tmp.c_str(), "wb");
  if (!f) return;
  fwrite("MCRP1", 1, 5, f);
  for (int k = 0; k < MAX_UNSYNCED_POSTS; k++) {
    const PostInfo& p = posts[(next + k) % MAX_UNSYNCED_POSTS];
    if (p.post_timestamp == 0) continue;
    uint8_t len = (uint8_t)strnlen(p.text, MAX_POST_TEXT_LEN);
    fwrite(p.author.pub_key, 1, PUB_KEY_SIZE, f);
    fwrite(&p.post_timestamp, 1, 4, f);
    fwrite(&len, 1, 1, f);
    fwrite(p.text, 1, len, f);
  }
  bool ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
  fclose(f);
  if (ok) rename(tmp.c_str(), roomPostsPath().c_str());
}
#endif

}  // namespace

std::string statusJson() {
  NodePrefs* p = the_mesh.getNodePrefs();
  RadioStatus rs = radio_driver.status();
  char key[2 * PUB_KEY_SIZE + 1];
  mesh::Utils::toHex(key, the_mesh.self_id.pub_key, PUB_KEY_SIZE);

  std::string neigh = "[";
  std::string nl = cli("neighbors");
  if (nl != "-none-") {
    size_t start = 0;
    bool first = true;
    while (start < nl.size()) {
      size_t end = nl.find('\n', start);
      std::string row = nl.substr(start, end == std::string::npos ? std::string::npos : end - start);
      char id[16];
      int secs = 0, snr4 = 0;
      if (sscanf(row.c_str(), "%15[0-9A-Fa-f]:%d:%d", id, &secs, &snr4) == 3) {
        char item[160];
        snprintf(item, sizeof item, "%s{\"id\":\"%s\",\"heard_secs_ago\":%d,\"snr\":%.2f,\"name\":\"", first ? "" : ",", id,
                 secs, snr4 / 4.0);
        neigh += item;
        neigh += jsonEscape(nodedb::nameFor(id)) + "\"";
        double la, lo;
        if (nodedb::locationFor(id, la, lo)) {
          snprintf(item, sizeof item, ",\"lat\":%.6f,\"lon\":%.6f", la, lo);
          neigh += item;
        }
        neigh += "}";
        first = false;
      }
      if (end == std::string::npos) break;
      start = end + 1;
    }
  }
  neigh += "]";

  char buf[1024];
  snprintf(buf, sizeof buf,
           "{\"name\":\"%s\",\"pubkey\":\"%s\",\"role\":\"%s\",\"firmware\":\"%s\",\"build\":\"%s\","
           "\"uptime_secs\":%lu,\"clock\":%lu,"
           "\"radio\":{\"freq\":%.4f,\"bw\":%.2f,\"sf\":%d,\"cr\":%d,\"tx_dbm\":%d},"
           "\"repeat\":%s,\"advert_interval_mins\":%d,\"flood_advert_interval_hours\":%d,"
           "\"lat\":%.6f,\"lon\":%.6f,\"airtime_factor\":%.2f,",
           jsonEscape(p->node_name).c_str(), key, g_config.role.c_str(), FIRMWARE_VERSION, FIRMWARE_BUILD_DATE, millis() / 1000UL,
           (unsigned long)rtc_clock.getCurrentTime(), p->freq, p->bw, p->sf, p->cr, p->tx_power_dbm,
           p->disable_fwd ? "false" : "true", p->advert_interval * 2, p->flood_advert_interval, p->node_lat,
           p->node_lon, p->airtime_factor);
  std::string out = buf;
  snprintf(buf, sizeof buf,
           "\"sdr\":{\"hw\":\"%s\",\"uri\":\"%s\",\"rx_gain_db\":%.1f,\"rx_agc\":%s,\"overloads\":%u,\"rx_gaps\":%u,\"rx_gap_ms\":%u,"
           "\"noise_floor_dbm\":%.1f,\"last_rssi\":%.1f,"
           "\"last_snr\":%.2f,\"temp_c\":%.1f,\"transmitting\":%s,\"tx_airtime_ms\":%u},",
           jsonEscape(rs.hw_model).c_str(), jsonEscape(rs.uri).c_str(), rs.rx_gain_db, rs.rx_agc ? "true" : "false",
           rs.n_overloads, rs.n_rx_gaps, rs.rx_gap_ms, rs.noise_floor_dbm, rs.last_rssi, rs.last_snr,
           rs.temp_c > -100 && rs.temp_c < 200 ? rs.temp_c : 0.0f, rs.transmitting ? "true" : "false", rs.n_tx_airtime_ms);
  out += buf;
  // Every MeshCore repeater setting the app can change (CLI names in comments), read directly
  // from NodePrefs so the dashboard always shows the live values.
  static const char* kAdvertLoc[] = {"none", "share", "prefs"};
  static const char* kLoop[] = {"off", "minimal", "moderate", "strict"};
  std::string owner = p->owner_info;
  for (auto& ch : owner) if (ch == '\n') ch = '|';  // as "set owner.info" takes it
  snprintf(buf, sizeof buf,
           "\"settings\":{\"af\":%.2f,\"rxdelay\":%.2f,\"txdelay\":%.2f,\"direct_txdelay\":%.2f,"
           "\"int_thresh\":%u,\"cad\":%s,\"agc_reset_interval\":%u,\"path_hash_mode\":%u,\"multi_acks\":%u,"
           "\"flood_max\":%u,\"flood_max_unscoped\":%u,\"flood_max_advert\":%u,\"allow_read_only\":%s,"
           "\"advert_loc\":\"%s\",\"loop_detect\":\"%s\",\"guest_password_set\":%s,",
           p->airtime_factor, p->rx_delay_base, p->tx_delay_factor, p->direct_tx_delay_factor,
           (unsigned)p->interference_threshold, p->cad_enabled ? "true" : "false", (unsigned)p->agc_reset_interval * 4,
           (unsigned)p->path_hash_mode, (unsigned)p->multi_acks, (unsigned)p->flood_max, (unsigned)p->flood_max_unscoped,
           (unsigned)p->flood_max_advert, p->allow_read_only ? "true" : "false",
           kAdvertLoc[p->advert_loc_policy < 3 ? p->advert_loc_policy : 0], kLoop[p->loop_detect < 4 ? p->loop_detect : 0],
           p->guest_password[0] ? "true" : "false");
  out += buf;
  out += "\"owner_info\":\"" + jsonEscape(owner) + "\"},";
  if (observerOn()) out += "\"observer\":" + observer::describe() + ",";
  out += "\"core\":" + jsonOrNull(cli("stats-core")) + ",";
  out += "\"radio_stats\":" + jsonOrNull(cli("stats-radio")) + ",";
  out += "\"packets\":" + jsonOrNull(cli("stats-packets")) + ",";
  out += "\"neighbors\":" + neigh + ",";
  out += "\"nodes\":" + nodedb::json(100) + ",";
#ifdef MESHCORE_SDR_ROOM
  out += "\"posts\":" + roomPostsJson() + ",";
#endif
  std::string rx = "[";
  for (const RxEvent& e : radio_driver.recentRx()) {
    char who[96];
    packetWhoJson(e.who, who, sizeof who);
    snprintf(buf, sizeof buf,
             "%s{\"t\":%ld,\"ok\":%s,\"len\":%d,\"type\":%d,\"route\":%d,\"snr\":%.1f,\"rssi\":%.0f,\"dbfs\":%.1f,"
             "\"gain\":%.0f,\"overload\":%s%s}",
             rx.size() > 1 ? "," : "", e.time, e.ok ? "true" : "false", e.len, e.ok ? (e.header >> 2) & 0x0F : -1,
             e.ok ? e.header & 0x03 : -1, e.snr, e.rssi_dbm, e.rssi_dbfs, e.gain_db, e.overload ? "true" : "false", who);
    rx += buf;
  }
  out += "\"rx_log\":" + rx + "]}";
  return out;
}

std::string runCli(const std::string& cmd) { return cli(cmd.c_str()); }

}  // namespace control

using namespace control;

void ethernet_start_task() {
  startTcp();
  radio_driver.packet_tap = [](bool tx, const uint8_t* raw, int len, float snr, float rssi, float score, uint32_t air) {
    if (observerOn()) observer::onPacket(tx, raw, len, snr, rssi, score, air);
    if (!tx) nodedb::onReceived(raw, len, snr, rssi);
  };
  if (observerOn()) {
    observer::Host h;
    h.id = &the_mesh.self_id;
    h.name = [] { return std::string(the_mesh.getNodePrefs()->node_name); };
    h.radio = [] {
      NodePrefs* p = the_mesh.getNodePrefs();
      char b[64];
      snprintf(b, sizeof b, "%.3f,%.1f,%d,%d", p->freq, p->bw, p->sf, p->cr);
      return std::string(b);
    };
    h.status = [] { return radio_driver.status(); };
    h.batt_mv = [] { return (unsigned)board.getBattMilliVolts(); };
    observer::setHost(h);
    observer::begin(g_config.data_dir);
  }
  nodedb::begin(g_config.data_dir);
#ifdef MESHCORE_SDR_ROOM
  roomPostsLoad();  // MeshCore's begin() has run: its post queue is empty
#endif
#ifndef MESHCORE_SDR_KISS
  loadSdrConf();
#endif
#ifdef MESHCORE_SDR_MQTT
  startMqtt();
#endif
}

void ethernet_loop_maintain() {
  if (observerOn()) observer::loop();
  // An observer node listens and reports; it never forwards (MeshCore's "set repeat off"),
  // whoever changes it (CLI, remote admin).
  if (g_config.observer && !the_mesh.getNodePrefs()->disable_fwd)
    fprintf(stderr, "observer: %s\n", cli("set repeat off").c_str());
  nodedb::maintain();
#ifdef MESHCORE_SDR_ROOM
  if (roomNewest() != g_room_saved) {  // a new post
    g_room_saved = roomNewest();
    roomPostsSave();
  }
#endif
  // MeshCore keeps neighbours in RAM only: ask the repeaters around us once after start-up
  // (the same "discover.neighbors" the dashboard button sends) so the list refills in seconds.
  // (A room server has no such command.)
#ifndef MESHCORE_SDR_ROOM
  static bool discovered = false;
  if (!discovered && millis() > 45000UL) {
    discovered = true;
    fprintf(stderr, "control: start-up neighbour discovery: %s\n", cli("discover.neighbors").c_str());
  }
#endif
#ifdef MESHCORE_SDR_MQTT
  if (g_mqtt_up && millis() - g_last_status >= (unsigned long)g_config.status_period_ms) {
    g_last_status = millis();
    mqttPublish(topic("status"), statusJson(), true);
  }
#endif
}

bool ethernet_read_line(char* ethernet_command, size_t buf_size) {
  for (;;) {
    Command c;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      if (g_queue.empty()) return false;
      c = std::move(g_queue.front());
      g_queue.pop_front();
    }
    std::string reply;
    if (localCommand(c.text, reply)) {  // answered here, without MeshCore's 160-byte reply limit
      deliver(c, reply);
      continue;
    }
    snprintf(ethernet_command, buf_size, "%s", c.text.c_str());
    g_current = std::move(c);
    g_has_current = true;
    return true;
  }
}

bool ethernet_handle_command(const char*, char*) { return false; }  // everything else is MeshCore's

void ethernet_send_reply(const char* reply) {
  if (!g_has_current) return;
  g_has_current = false;
  deliver(g_current, reply ? reply : "");
#ifdef MESHCORE_SDR_MQTT
  g_last_status = 0;  // settings may have changed: refresh the dashboard promptly
#endif
}
