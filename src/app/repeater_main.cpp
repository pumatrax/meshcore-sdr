// meshcore-sdr-repeater: MeshCore simple_repeater on a LibreSDR.
// MeshCore's own examples/simple_repeater/main.cpp provides setup()/loop(); this file
// supplies the Linux process around it (options, data dir, signals, main loop).
#include <Arduino.h>
#include <LittleFS.h>
#include "target.h"
#include "control/ControlChannel.h"

#include <csignal>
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
          "  -d, --data-dir DIR     persistent state (identity, prefs, ACL) (default ./meshcore-data)\n"
          "  -g, --rx-gain DB       manual RX gain 0..73, or 'agc' (default agc;\n"
          "                         the dashboard setting in <data-dir>/sdr.conf wins)\n"
          "  -c, --rssi-cal DB      RSSI calibration offset (default -10)\n"
          "  -s, --sample-rate HZ   baseband rate (default: automatic, a multiple of 4 x LoRa BW >= 1 MSPS)\n"
          "  -o, --if-offset HZ     channel offset from LO (default: automatic, sample rate / 4)\n"
          "  -p, --cli-port PORT    CLI on 127.0.0.1:PORT, 0 disables (default 5010)\n"
          "  -m, --mqtt HOST[:PORT] MQTT broker for the dashboard, 'none' disables (default 127.0.0.1:1883)\n"
          "  -t, --topic NAME       MQTT topic root (default meshcore)\n"
          "  -b, --batt-mv MV       battery level reported to the mesh (default 4200 = full, mains powered)\n",
          argv0);
}

int main(int argc, char** argv) {
  std::string data_dir = "./meshcore-data";
  static option opts[] = {{"uri", required_argument, nullptr, 'u'},       {"data-dir", required_argument, nullptr, 'd'},
                          {"rx-gain", required_argument, nullptr, 'g'},   {"rssi-cal", required_argument, nullptr, 'c'},
                          {"sample-rate", required_argument, nullptr, 's'}, {"if-offset", required_argument, nullptr, 'o'},
                          {"cli-port", required_argument, nullptr, 'p'},  {"mqtt", required_argument, nullptr, 'm'},
                          {"topic", required_argument, nullptr, 't'},
                          {"batt-mv", required_argument, nullptr, 'b'},
                          {"help", no_argument, nullptr, 'h'},            {nullptr, 0, nullptr, 0}};
  int c;
  while ((c = getopt_long(argc, argv, "u:d:g:c:s:o:p:m:t:b:h", opts, nullptr)) != -1) {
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
      case 'b': board.batt_milli_volts = (uint16_t)atoi(optarg); break;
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
  while (!g_stop) {
    loop();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  fprintf(stderr, "\nshutting down\n");
  radio_driver.shutdown();
  return 0;
}
