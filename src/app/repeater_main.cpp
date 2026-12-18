// The Linux process around one of MeshCore's own examples (options, data dir, signals, main
// loop): its main.cpp provides setup()/loop(), unmodified.
//   meshcore-sdr-repeater   examples/simple_repeater      CLI 5010, MQTT meshcore
//   meshcore-sdr-room       examples/simple_room_server   CLI 5040, MQTT meshcore/room
// The Observer app is the repeater program run with --observer (CLI 5030, MQTT meshcore/observer):
// a MeshCore repeater node of its own with repeat off, reporting what it hears to MQTT analyzers,
// as MeshCore observers are (a repeater with an uploader).
#ifndef MESHCORE_SDR_APP_PORT
#define MESHCORE_SDR_APP_PORT 5010
#define MESHCORE_SDR_APP_TOPIC "meshcore"
#define MESHCORE_SDR_APP_DATA "./meshcore-data"
#endif
#define MESHCORE_SDR_STR2(x) #x
#define MESHCORE_SDR_STR(x) MESHCORE_SDR_STR2(x)
#include <Arduino.h>
#include <LittleFS.h>
#include "target.h"
#include "control/ControlChannel.h"

#include <csignal>
#include <fstream>
#include <unistd.h>
#include <cstring>
#include <getopt.h>
#include <string>
#include <thread>

void setup();
void loop();

static volatile sig_atomic_t g_stop = 0;
static void onSignal(int) { g_stop = 1; }

static void usage(const char* argv0) {
  fprintf(stderr,
          "usage: %s [options]\n"
          "  -u, --uri URI          IIO context (default local:, e.g. ip:192.168.99.1)\n"
          "  -d, --data-dir DIR     persistent state (identity, prefs, ACL) (default " MESHCORE_SDR_APP_DATA ")\n"
          "  -g, --rx-gain DB       manual RX gain 0..73, or 'agc' (default agc;\n"
          "                         the dashboard setting in <data-dir>/sdr.conf wins)\n"
          "  -c, --rssi-cal DB      RSSI calibration offset (default -10)\n"
          "  -s, --sample-rate HZ   baseband rate (default: automatic, a multiple of 4 x LoRa BW >= 1 MSPS)\n"
          "  -o, --if-offset HZ     channel offset from LO (default: automatic, sample rate / 4)\n"
          "  -p, --cli-port PORT    CLI on 127.0.0.1:PORT, 0 disables (default " MESHCORE_SDR_STR(MESHCORE_SDR_APP_PORT) ")\n"
          "  -m, --mqtt HOST[:PORT] MQTT broker for the dashboard, 'none' disables (default 127.0.0.1:1883)\n"
          "  -t, --topic NAME       MQTT topic root (default " MESHCORE_SDR_APP_TOPIC ")\n"
          "  -b, --batt-mv MV       battery level reported to the mesh (default 4200 = full, mains powered)\n"
          "  -S, --setup FILE       CLI commands to run once at start (e.g. password ...), then delete FILE;\n"
          "                         they run before the first advert (MeshCore sends it 16 s after start)\n"
#ifdef MESHCORE_SDR_KISS
          "  -O, --observer         observer node: repeat off, report packets to MQTT analyzers (observer.conf)\n"
          "  -k, --modem HOST:PORT  shared modem service (default 127.0.0.1:5020); -u/-g/-c/-s/-o do not apply\n"
#endif
          ,
          argv0);
}

int main(int argc, char** argv) {
  std::string data_dir = MESHCORE_SDR_APP_DATA, setup_file;
  control::g_config.tcp_port = MESHCORE_SDR_APP_PORT;
  control::g_config.topic = MESHCORE_SDR_APP_TOPIC;
  static option opts[] = {{"uri", required_argument, nullptr, 'u'},       {"data-dir", required_argument, nullptr, 'd'},
                          {"rx-gain", required_argument, nullptr, 'g'},   {"rssi-cal", required_argument, nullptr, 'c'},
                          {"sample-rate", required_argument, nullptr, 's'}, {"if-offset", required_argument, nullptr, 'o'},
                          {"cli-port", required_argument, nullptr, 'p'},  {"mqtt", required_argument, nullptr, 'm'},
                          {"topic", required_argument, nullptr, 't'},
                          {"batt-mv", required_argument, nullptr, 'b'},
                          {"modem", required_argument, nullptr, 'k'},
                          {"setup", required_argument, nullptr, 'S'},
                          {"observer", no_argument, nullptr, 'O'},
                          {"help", no_argument, nullptr, 'h'},            {nullptr, 0, nullptr, 0}};
  int c;
  while ((c = getopt_long(argc, argv, "u:d:g:c:s:o:p:m:t:b:k:S:Oh", opts, nullptr)) != -1) {
    switch (c) {
      case 'u': g_sdr_config.uri = optarg; break;
      case 'd': data_dir = optarg; break;
      case 'g': g_sdr_config.rx_gain_db = strcmp(optarg, "agc") == 0 ? -100 : atof(optarg); break;
      case 'c': g_rssi_calibration = (float)atof(optarg); break;
      case 's': g_sdr_config.sample_rate = atof(optarg); break;
      case 'o': g_sdr_config.if_offset = atof(optarg); break;
      case 'p': control::g_config.tcp_port = atoi(optarg); break;
      case 'm': {
        std::string v = optarg;
        if (v == "none") {
          control::g_config.mqtt_host.clear();
        } else {
          size_t colon = v.rfind(':');
          control::g_config.mqtt_host = v.substr(0, colon);
          if (colon != std::string::npos) control::g_config.mqtt_port = atoi(v.c_str() + colon + 1);
        }
        break;
      }
      case 't': control::g_config.topic = optarg; break;
      case 'S': setup_file = optarg; break;
      case 'O': control::g_config.observer = true; control::g_config.role = "observer"; break;
      case 'b': board.batt_milli_volts = (uint16_t)atoi(optarg); break;
#ifdef MESHCORE_SDR_KISS
      case 'k': {
        std::string v = optarg;
        size_t colon = v.rfind(':');
        g_kiss_host = v.substr(0, colon);
        if (colon != std::string::npos) g_kiss_port = atoi(v.c_str() + colon + 1);
        break;
      }
#endif
      default: usage(argv[0]); return c == 'h' ? 0 : 2;
    }
  }
  LittleFS.setRoot(data_dir);
  control::g_config.data_dir = data_dir;
  LittleFS.begin();
  rtc_clock.setStateFile(data_dir + "/.clock");
  setvbuf(stdout, nullptr, _IOLBF, 0);
  signal(SIGINT, onSignal);
  signal(SIGTERM, onSignal);

  setup();
  if (!setup_file.empty()) {
    // First-start settings from the dashboard (the init script writes the file). Replies are
    // not printed: the file may hold passwords.
    std::ifstream f(setup_file);
    std::string line;
    int n = 0;
    while (std::getline(f, line)) {
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
      if (line.empty() || line[0] == '#') continue;
      control::runCli(line);
      n++;
    }
    f.close();
    unlink(setup_file.c_str());
    if (n) fprintf(stderr, "setup: %d command(s) applied from %s\n", n, setup_file.c_str());
  }
  while (!g_stop) {
    loop();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  fprintf(stderr, "\nshutting down\n");
  radio_driver.shutdown();
  return 0;
}
