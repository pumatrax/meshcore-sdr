// meshcore-sdr-observer: a MeshCore MQTT observer as an app of its own on the shared modem.
//
// It listens through the modem service (KISS, like any MeshCore app) and reports every packet
// it hears to the community analyzer brokers in their usual format (control/Observer.cpp). It
// has its own MeshCore identity, made and stored the way MeshCore's examples do it
// (IdentityStore "_main"), and its own name: on the analyzer maps it is a node of its own, not
// the repeater. It never transmits.
//
// Packets another app on the same modem sends reach it the way they would reach a second radio
// next to the first: as received packets (the modem's loopback).
#include <Arduino.h>
#include <LittleFS.h>
#include <helpers/IdentityStore.h>
#include <Packet.h>
#include "target.h"
#include "control/Observer.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <getopt.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef MESHCORE_SDR_MQTT
#include <mosquitto.h>
#endif

mesh::LocalIdentity radio_new_identity();   // port/target.cpp

namespace {

volatile sig_atomic_t g_stop = 0;
void onSignal(int) { g_stop = 1; }

mesh::LocalIdentity g_id;
std::string g_data_dir = "/mnt/jffs2/meshcore-observer";
unsigned long g_start = 0;

// Packets heard, for the dashboard page.
struct Heard {
  long time;
  int len;
  uint8_t type, route;
  float snr, rssi;
  std::string hash;
};
std::mutex g_heard_mu;
std::deque<Heard> g_heard;
uint32_t g_n_heard = 0;

std::string jsonEscape(const std::string& s) {
  std::string o;
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
    else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
    else o += (char)c;
  }
  return o;
}

std::string radioString() {
  RadioStatus rs = radio_driver.status();
  char b[64];
  snprintf(b, sizeof b, "%.3f,%.1f,%d,%d", rs.freq_mhz, rs.bw_khz, rs.sf, rs.cr);
  return b;
}

void onHeard(const uint8_t* raw, int len, float snr, float rssi) {
  mesh::Packet pkt;
  if (!pkt.readFrom(raw, (uint8_t)len)) return;
  uint8_t h[MAX_HASH_SIZE];
  pkt.calculatePacketHash(h);
  char hx[2 * MAX_HASH_SIZE + 1];
  mesh::Utils::toHex(hx, h, MAX_HASH_SIZE);
  std::lock_guard<std::mutex> lk(g_heard_mu);
  g_n_heard++;
  g_heard.push_back({(long)time(nullptr), len, pkt.getPayloadType(), (uint8_t)(pkt.isRouteDirect() ? 1 : 0), snr, rssi, hx});
  if (g_heard.size() > 50) g_heard.pop_front();
}

std::string statusJson() {
  RadioStatus rs = radio_driver.status();
  char pk[2 * PUB_KEY_SIZE + 1];
  mesh::Utils::toHex(pk, g_id.pub_key, PUB_KEY_SIZE);
  char b[512];
  snprintf(b, sizeof b,
           "{\"app\":\"observer\",\"version\":\"%s\",\"pubkey\":\"%s\",\"uptime\":%lu,\"modem\":{\"connected\":%s,"
           "\"uri\":\"%s\",\"radio\":\"%s\",\"noise_floor_dbm\":%.1f,\"last_rssi\":%.1f,\"last_snr\":%.2f},",
           FIRMWARE_VERSION, pk, (millis() - g_start) / 1000UL, radio_driver.connected() ? "true" : "false",
           jsonEscape(radio_driver.uri()).c_str(), radioString().c_str(), rs.noise_floor_dbm, rs.last_rssi, rs.last_snr);
  std::string s = b;
  s += "\"observer\":" + observer::describe() + ",";
  std::lock_guard<std::mutex> lk(g_heard_mu);
  s += "\"heard\":" + std::to_string(g_n_heard) + ",\"recent\":[";
  for (size_t i = g_heard.size(); i-- > 0;) {
    const Heard& e = g_heard[i];
    snprintf(b, sizeof b, "%s{\"t\":%ld,\"len\":%d,\"type\":%u,\"route\":\"%s\",\"snr\":%.1f,\"rssi\":%.0f,\"hash\":\"%s\"}",
             i + 1 == g_heard.size() ? "" : ",", e.time, e.len, e.type, e.route ? "D" : "F", e.snr, e.rssi,
             e.hash.c_str());
    s += b;
  }
  return s + "]}";
}

// status | observer ... (see control/Observer.cpp)
std::string command(const std::string& line) {
  if (line == "status") return statusJson();
  std::string r;
  if (observer::command(line, r)) return r;
  return "Err - unknown command (status, observer, observer set KEY VALUE, observer reconnect)";
}

#ifdef MESHCORE_SDR_MQTT
mosquitto* g_mosq = nullptr;
std::string g_topic = "meshcore";
std::mutex g_cmd_mu;
std::deque<std::string> g_cmds;   // filled by the mosquitto thread, run on the main loop

void mqttPub(const std::string& leaf, const std::string& payload, bool retain) {
  if (!g_mosq) return;
  std::string t = "state/" + g_topic + "/observer/" + leaf;
  mosquitto_publish(g_mosq, nullptr, t.c_str(), (int)payload.size(), payload.data(), 0, retain);
}
#endif

int listenOn(int port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(fd, (sockaddr*)&a, sizeof a) != 0 || listen(fd, 4) != 0) {
    fprintf(stderr, "observer: cannot listen on 127.0.0.1:%d: %s\n", port, strerror(errno));
    close(fd);
    return -1;
  }
  fcntl(fd, F_SETFL, O_NONBLOCK);
  return fd;
}

void usage(const char* a0) {
  fprintf(stderr,
          "usage: %s [options]\n"
          "  -d, --data-dir DIR      identity and observer.conf (default /mnt/jffs2/meshcore-observer)\n"
          "  -k, --modem HOST:PORT   shared modem service (default 127.0.0.1:5020)\n"
          "  -p, --cli-port PORT     commands on 127.0.0.1:PORT, 0 disables (default 5030)\n"
          "  -m, --mqtt HOST[:PORT]  broker for the dashboard, 'none' disables (default 127.0.0.1:1883)\n"
          "  -i, --import FILE       observer settings to start from when observer.conf does not exist yet\n",
          a0);
}

}  // namespace

int main(int argc, char** argv) {
  std::string mqtt_host = "127.0.0.1", import_file;
  int cli_port = 5030, mqtt_port = 1883;
  static option opts[] = {{"data-dir", required_argument, nullptr, 'd'}, {"modem", required_argument, nullptr, 'k'},
                          {"cli-port", required_argument, nullptr, 'p'}, {"mqtt", required_argument, nullptr, 'm'},
                          {"import", required_argument, nullptr, 'i'},   {"help", no_argument, nullptr, 'h'},
                          {nullptr, 0, nullptr, 0}};
  int o;
  while ((o = getopt_long(argc, argv, "d:k:p:m:i:h", opts, nullptr)) != -1) {
    switch (o) {
      case 'd': g_data_dir = optarg; break;
      case 'k': {
        std::string v = optarg;
        size_t colon = v.rfind(':');
        g_kiss_host = v.substr(0, colon);
        if (colon != std::string::npos) g_kiss_port = atoi(v.c_str() + colon + 1);
        break;
      }
      case 'p': cli_port = atoi(optarg); break;
      case 'm': {
        std::string v = optarg;
        if (v == "none") mqtt_host.clear();
        else {
          size_t colon = v.rfind(':');
          mqtt_host = v.substr(0, colon);
          if (colon != std::string::npos) mqtt_port = atoi(v.c_str() + colon + 1);
        }
        break;
      }
      case 'i': import_file = optarg; break;
      default: usage(argv[0]); return o == 'h' ? 0 : 2;
    }
  }
  g_start = millis();
  setvbuf(stdout, nullptr, _IOLBF, 0);
  signal(SIGINT, onSignal);
  signal(SIGTERM, onSignal);
  signal(SIGPIPE, SIG_IGN);

  mkdir(g_data_dir.c_str(), 0755);
  std::string conf = g_data_dir + "/observer.conf";
  if (access(conf.c_str(), F_OK) != 0 && !import_file.empty() && access(import_file.c_str(), R_OK) == 0) {
    // First start: carry over the broker settings the repeater's built-in observer used.
    // The name is not carried over: this is a node of its own.
    std::ifstream in(import_file);
    std::ofstream out(conf);
    std::string l;
    while (std::getline(in, l))
      if (l.rfind("name=", 0) != 0) out << l << "\n";
    out.close();
    chmod(conf.c_str(), 0600);
    fprintf(stderr, "observer: settings imported from %s\n", import_file.c_str());
  }

  // Identity: as MeshCore's examples (simple_repeater/main.cpp) make and keep it.
  LittleFS.setRoot(g_data_dir);
  LittleFS.begin();
  IdentityStore store(LittleFS, "/identity");
  if (!store.load("_main", g_id)) {
    g_id = radio_new_identity();
    int count = 0;
    while (count < 10 && (g_id.pub_key[0] == 0x00 || g_id.pub_key[0] == 0xFF)) {   // reserved id hashes
      g_id = radio_new_identity();
      count++;
    }
    store.save("_main", g_id);
    fprintf(stderr, "observer: new identity created\n");
  }
  char pk[2 * PUB_KEY_SIZE + 1];
  mesh::Utils::toHex(pk, g_id.pub_key, PUB_KEY_SIZE);
  fprintf(stderr, "observer: ID %s\n", pk);

  radio_init();
  radio_driver.packet_tap = [](bool tx, const uint8_t* raw, int len, float snr, float rssi, float score, uint32_t air) {
    if (tx) return;   // never sends
    onHeard(raw, len, snr, rssi);
    observer::onPacket(false, raw, len, snr, rssi, score, air);
  };

  observer::Host h;
  h.id = &g_id;
  h.name = [] { return std::string("LibreSDR Observer"); };   // until a name is set
  h.radio = radioString;
  h.status = [] { return radio_driver.status(); };
  h.batt_mv = [] { return (unsigned)board.getBattMilliVolts(); };
  observer::setHost(h);
  observer::begin(g_data_dir);

  int cfd = cli_port > 0 ? listenOn(cli_port) : -1;
  if (cfd >= 0) fprintf(stderr, "observer: commands on 127.0.0.1:%d\n", cli_port);

#ifdef MESHCORE_SDR_MQTT
  if (!mqtt_host.empty()) {
    mosquitto_lib_init();
    g_mosq = mosquitto_new("meshcore-sdr-observer", true, nullptr);
    std::string off = "0", will = "state/" + g_topic + "/observer/online";
    mosquitto_will_set(g_mosq, will.c_str(), 1, off.data(), 0, true);
    mosquitto_connect_callback_set(g_mosq, [](mosquitto* m, void*, int rc) {
      if (rc != 0) return;
      std::string t = "cmd/" + g_topic + "/observer";
      mosquitto_subscribe(m, nullptr, t.c_str(), 0);
      mqttPub("online", "1", true);
    });
    mosquitto_message_callback_set(g_mosq, [](mosquitto*, void*, const mosquitto_message* msg) {
      if (!msg->payload || msg->payloadlen <= 0) return;
      std::lock_guard<std::mutex> lk(g_cmd_mu);
      if (g_cmds.size() < 32) g_cmds.emplace_back((const char*)msg->payload, msg->payloadlen);
    });
    mosquitto_reconnect_delay_set(g_mosq, 1, 30, true);
    mosquitto_connect_async(g_mosq, mqtt_host.c_str(), mqtt_port, 30);
    mosquitto_loop_start(g_mosq);
  }
#endif

  std::map<int, std::string> cli_in;
  unsigned long last_status = 0;
  uint8_t pkt[256];
  while (!g_stop) {
    std::vector<pollfd> fds;
    if (cfd >= 0) fds.push_back({cfd, POLLIN, 0});
    for (auto& kv : cli_in) fds.push_back({kv.first, POLLIN, 0});
    poll(fds.data(), fds.size(), 5);
    size_t i = 0;
    int new_cli = -1;
    if (cfd >= 0 && (fds[i++].revents & POLLIN)) new_cli = accept(cfd, nullptr, nullptr);
    std::vector<int> closed;
    for (auto& kv : cli_in) {
      if (!(fds[i++].revents & (POLLIN | POLLHUP | POLLERR))) continue;
      char buf[256];
      ssize_t n = recv(kv.first, buf, sizeof buf, 0);
      if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
      if (n <= 0) { closed.push_back(kv.first); continue; }
      kv.second.append(buf, n);
      size_t pos;
      while ((pos = kv.second.find_first_of("\r\n")) != std::string::npos) {
        std::string line = kv.second.substr(0, pos);
        kv.second.erase(0, pos + 1);
        if (line.empty()) continue;
        std::string r = command(line) + "\n";
        send(kv.first, r.data(), r.size(), MSG_NOSIGNAL);
      }
    }
    for (int fd : closed) { close(fd); cli_in.erase(fd); }
    if (new_cli >= 0) cli_in[new_cli];

    while (radio_driver.recvRaw(pkt, sizeof pkt) > 0) {}   // the packet tap reports each one
    observer::loop();

#ifdef MESHCORE_SDR_MQTT
    {
      std::deque<std::string> cmds;
      {
        std::lock_guard<std::mutex> lk(g_cmd_mu);
        cmds.swap(g_cmds);
      }
      for (auto& c : cmds) {
        std::string r = command(c);
        mqttPub("reply", "{\"cmd\":\"" + jsonEscape(c) + "\",\"reply\":\"" + jsonEscape(r) + "\"}", false);
        last_status = 0;
      }
    }
    if (g_mosq && (last_status == 0 || millis() - last_status >= 5000)) {
      last_status = millis();
      mqttPub("status", statusJson(), true);
    }
#else
    (void)last_status;
#endif
  }
  fprintf(stderr, "observer: shutting down\n");
#ifdef MESHCORE_SDR_MQTT
  if (g_mosq) { mqttPub("online", "0", true); mosquitto_loop_stop(g_mosq, true); }
#endif
  radio_driver.shutdown();
  return 0;
}
