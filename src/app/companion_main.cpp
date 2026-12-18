// meshcore-sdr-companion: MeshCore's companion_radio on the shared modem.
//
// MeshCore's own examples/companion_radio/main.cpp provides setup()/loop(), unmodified. It
// serves the companion protocol (what the MeshCore phone and desktop apps speak) over
// "Ethernet": here a TCP socket (src/port/helpers/ethernet). The node has its own identity,
// contacts and channels in its data dir.
#include <Arduino.h>
#include <LittleFS.h>
#include "target.h"
#include <helpers/ethernet/EthernetInterface.h>
#include "MyMesh.h"
#ifdef MESHCORE_SDR_MQTT
#include <mosquitto.h>
#endif

#include <sys/stat.h>

#include <csignal>
#include <cstring>
#include <getopt.h>
#include <string>
#include <thread>

void setup();
void loop();
extern MyMesh the_mesh;   // companion_radio/main.cpp

static std::string jsonEscape(const std::string& in) {
  std::string o;
  for (unsigned char ch : in) {
    if (ch == '"' || ch == '\\') { o += '\\'; o += (char)ch; }
    else if (ch < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", ch); o += b; }
    else o += (char)ch;
  }
  return o;
}

// Status for the dashboard's Companion page: state/meshcore/companion/status (retained, every 5 s).
static std::string statusJson(unsigned long started) {
  char key[2 * PUB_KEY_SIZE + 1];
  mesh::Utils::toHex(key, the_mesh.self_id.pub_key, PUB_KEY_SIZE);
  RadioStatus rs = radio_driver.status();
  char buf[768];
  snprintf(buf, sizeof buf,
           "{\"name\":\"%s\",\"pubkey\":\"%s\",\"role\":\"companion\",\"firmware\":\"%s\",\"uptime_secs\":%lu,"
           "\"listen\":\"%s\",\"port\":%d,\"contacts\":%d,\"max_contacts\":%d,"
           "\"radio\":{\"freq\":%.4f,\"bw\":%.2f,\"sf\":%d,\"cr\":%d,\"tx_dbm\":%d},"
           "\"packets\":{\"recv\":%u,\"sent\":%u},\"app\":",
           jsonEscape(the_mesh.getNodePrefs()->node_name).c_str(), key, FIRMWARE_VERSION, (millis() - started) / 1000UL,
           jsonEscape(g_companion_listen).c_str(), g_companion_tcp_port, the_mesh.getNumContacts(), MAX_CONTACTS,
           rs.freq_mhz, rs.bw_khz, rs.sf, rs.cr, rs.tx_power_dbm, rs.n_recv, rs.n_sent);
  std::string out = buf;
  if (g_companion_peer.empty()) out += "null}";
  else out += "{\"peer\":\"" + jsonEscape(g_companion_peer) + "\",\"since\":" + std::to_string(g_companion_peer_since) + "}}";
  return out;
}

static volatile sig_atomic_t g_stop = 0;
static void onSignal(int) { g_stop = 1; }

static void usage(const char* argv0) {
  fprintf(stderr,
          "usage: %s [options]\n"
          "  -d, --data-dir DIR      identity, contacts, channels (default /mnt/jffs2/meshcore-companion)\n"
          "  -k, --modem HOST:PORT   shared modem service (default 127.0.0.1:5020)\n"
          "  -l, --listen ADDR       address the app connects to (default 0.0.0.0)\n"
          "  -p, --port PORT         companion protocol port (default 5000)\n"
          "  -m, --mqtt HOST[:PORT]  broker for the dashboard, 'none' disables (default 127.0.0.1:1883)\n",
          argv0);
}

int main(int argc, char** argv) {
  std::string data_dir = "/mnt/jffs2/meshcore-companion", mqtt_host = "127.0.0.1";
  int mqtt_port = 1883;
  static option opts[] = {{"data-dir", required_argument, nullptr, 'd'}, {"modem", required_argument, nullptr, 'k'},
                          {"listen", required_argument, nullptr, 'l'},   {"port", required_argument, nullptr, 'p'},
                          {"mqtt", required_argument, nullptr, 'm'},     {"help", no_argument, nullptr, 'h'},           {nullptr, 0, nullptr, 0}};
  int c;
  while ((c = getopt_long(argc, argv, "d:k:l:p:m:h", opts, nullptr)) != -1) {
    switch (c) {
      case 'd': data_dir = optarg; break;
      case 'k': {
        std::string v = optarg;
        size_t colon = v.rfind(':');
        g_kiss_host = v.substr(0, colon);
        if (colon != std::string::npos) g_kiss_port = atoi(v.c_str() + colon + 1);
        break;
      }
      case 'l': g_companion_listen = optarg; break;
      case 'p': g_companion_tcp_port = atoi(optarg); break;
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
      default: usage(argv[0]); return c == 'h' ? 0 : 2;
    }
  }
  mkdir(data_dir.c_str(), 0755);
  LittleFS.setRoot(data_dir);
  LittleFS.begin();
  rtc_clock.setStateFile(data_dir + "/.clock");
  setvbuf(stdout, nullptr, _IOLBF, 0);
  signal(SIGINT, onSignal);
  signal(SIGTERM, onSignal);
  signal(SIGPIPE, SIG_IGN);

  unsigned long started = millis();
  setup();

#ifdef MESHCORE_SDR_MQTT
  mosquitto* mq = nullptr;
  const std::string base = "state/meshcore/companion/";
  if (!mqtt_host.empty()) {
    mosquitto_lib_init();
    mq = mosquitto_new("meshcore-sdr-companion", true, nullptr);
    std::string will = base + "online";
    mosquitto_will_set(mq, will.c_str(), 1, "0", 0, true);
    mosquitto_connect_callback_set(mq, [](mosquitto* m, void*, int rc) {
      if (rc == 0) mosquitto_publish(m, nullptr, "state/meshcore/companion/online", 1, "1", 0, true);
    });
    mosquitto_reconnect_delay_set(mq, 1, 30, true);
    mosquitto_connect_async(mq, mqtt_host.c_str(), mqtt_port, 30);
    mosquitto_loop_start(mq);
  }
  unsigned long last_status = 0;
  std::string last_peer;
#endif

  while (!g_stop) {
    loop();
#ifdef MESHCORE_SDR_MQTT
    if (mq && (millis() - last_status >= 5000 || last_peer != g_companion_peer)) {
      last_status = millis();
      last_peer = g_companion_peer;
      std::string s = statusJson(started), t = base + "status";
      mosquitto_publish(mq, nullptr, t.c_str(), (int)s.size(), s.data(), 0, true);
    }
#endif
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  fprintf(stderr, "\nshutting down\n");
#ifdef MESHCORE_SDR_MQTT
  if (mq) {
    mosquitto_publish(mq, nullptr, "state/meshcore/companion/online", 1, "0", 0, true);
    mosquitto_loop_stop(mq, true);
  }
#endif
  radio_driver.shutdown();
  return 0;
}
