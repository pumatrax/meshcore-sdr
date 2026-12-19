// meshcore-sdr-modem: the LibreSDR's AD9361 + software LoRa modem as a MeshCore KISS modem
// (MeshCore docs/kiss_modem_protocol.md) for several programs at once.
//
// Each MeshCore app (repeater, companion, room server, observer) is its own process with its
// own identity; they connect here over TCP and share the one radio:
//  - every packet received is passed to every app (Data + RxMeta frames);
//  - apps' packets are transmitted one at a time;
//  - when one app's packet has gone out, the other apps get it as if they had heard it over the
//    air, as two radios on the same shelf would. (A half-duplex radio cannot hear itself, so
//    without this a repeater would never relay its own companion's messages.)
//
// The radio settings (frequency, bandwidth, SF, CR, TX power, RX gain) belong to the modem
// and are set here (dashboard Modem page / modem.conf), not by the apps.
#include "modem/Kiss.h"
#include "radio/SDRRadio.h"
#include "sdr/SdrDevice.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <getopt.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <vector>

#ifdef MESHCORE_SDR_MQTT
#include <mosquitto.h>
#endif

namespace {

volatile sig_atomic_t g_stop = 0;
void onSignal(int) { g_stop = 1; }

uint64_t nowMs();
uint64_t g_start_ms = 0;

uint64_t nowMs() {
  return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ------------------------------------------------------------------ settings (modem.conf)
struct Settings {
  double freq_mhz = 910.525, bw_khz = 62.5;
  int sf = 7, cr = 5, tx_dbm = 7;
  std::string rx_gain = "agc";   // "agc" or dB
  float rssi_cal = -10.0f;
  // Loopback level: how the other apps "hear" a packet one app sent (two radios side by side).
  float loop_snr = 12.0f, loop_rssi = -30.0f;
};

std::string g_data_dir = "/mnt/jffs2/meshcore-modem";
Settings g_set;

std::string confPath() { return g_data_dir + "/modem.conf"; }

void loadSettings() {
  std::ifstream f(confPath());
  std::string line;
  while (std::getline(f, line)) {
    size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string k = line.substr(0, eq), v = line.substr(eq + 1);
    if (k == "freq") g_set.freq_mhz = atof(v.c_str());
    else if (k == "bw") g_set.bw_khz = atof(v.c_str());
    else if (k == "sf") g_set.sf = atoi(v.c_str());
    else if (k == "cr") g_set.cr = atoi(v.c_str());
    else if (k == "tx_power") g_set.tx_dbm = atoi(v.c_str());
    else if (k == "rx_gain") g_set.rx_gain = v;
    else if (k == "rssi_cal") g_set.rssi_cal = (float)atof(v.c_str());
  }
}

void saveSettings() {
  std::string tmp = confPath() + ".tmp";
  if (FILE* f = fopen(tmp.c_str(), "w")) {
    fprintf(f, "freq=%.4f\nbw=%.3f\nsf=%d\ncr=%d\ntx_power=%d\nrx_gain=%s\nrssi_cal=%.1f\n", g_set.freq_mhz,
            g_set.bw_khz, g_set.sf, g_set.cr, g_set.tx_dbm, g_set.rx_gain.c_str(), g_set.rssi_cal);
    fclose(f);
    rename(tmp.c_str(), confPath().c_str());
  }
}

SDRRadio g_radio;

bool applyGain() {
  double db = g_set.rx_gain == "agc" ? -100 : atof(g_set.rx_gain.c_str());
  return g_radio.setRxGain(db);
}

void applyRadio() {
  g_radio.setParams((float)g_set.freq_mhz, (float)g_set.bw_khz, (uint8_t)g_set.sf, (uint8_t)g_set.cr);
  g_radio.setTxPower((int8_t)g_set.tx_dbm);
}

// ------------------------------------------------------------------ clients
struct Client {
  int fd = -1;
  int id = 0;
  std::string peer;
  long since = 0;           // unix time connected
  kiss::Decoder dec;
  std::string out;          // encoded frames waiting to be written
  bool signal_report = true;
  // KISS CSMA parameters (defaults from the KISS spec / MeshCore's kiss_modem)
  uint8_t txdelay = 50, persistence = 63, slottime = 10, fullduplex = 0;
  uint16_t agc_reset_s = 32;
  // the one packet this client may have pending
  bool has_tx = false;
  uint64_t tx_queued_ms = 0;
  std::vector<uint8_t> tx;
  uint64_t tx_ready_ms = 0;
  uint32_t n_rx = 0, n_tx = 0;
};

std::map<int, std::unique_ptr<Client>> g_clients;   // id -> client
int g_next_id = 1;
int g_tx_owner = 0;             // client id whose packet is on air, 0 = none
std::vector<uint8_t> g_tx_pkt;
uint64_t g_tx_deadline = 0;
int g_rr = 0;                   // round-robin position for fairness between clients
std::mt19937 g_rng{std::random_device{}()};
uint32_t g_n_loop = 0;
uint64_t g_tx_start = 0;
bool g_debug = getenv("MODEM_DEBUG") != nullptr;

void hwFrame(Client& c, uint8_t sub, const uint8_t* d = nullptr, size_t n = 0) { kiss::encodeHw(sub, d, n, c.out); }
void hwError(Client& c, uint8_t code) { hwFrame(c, kiss::HW_RESP_ERROR, &code, 1); }
void hwOk(Client& c) { hwFrame(c, kiss::HW_RESP_OK); }

// A packet for a client: Data frame, then RxMeta (SNR x4, RSSI dBm) if it wants signal reports.
void deliver(Client& c, const uint8_t* pkt, int len, float snr, float rssi) {
  if (c.out.size() > 64 * 1024) return;   // client not reading: drop rather than grow without bound
  kiss::encode(kiss::CMD_DATA, pkt, len, c.out);
  if (c.signal_report) {
    int s = (int)std::lround(snr * 4), r = (int)std::lround(rssi);
    uint8_t meta[2] = {(uint8_t)(int8_t)std::max(-128, std::min(127, s)), (uint8_t)(int8_t)std::max(-128, std::min(127, r))};
    hwFrame(c, kiss::HW_RESP_RX_META, meta, 2);
  }
  c.n_rx++;
}

bool channelBusy() { return g_tx_owner != 0 || g_radio.isReceiving(); }

// What an app is told: also busy while another app's packet waits its turn, as that app's
// radio would already be keying up.
bool channelBusyFor(const Client& c) {
  if (channelBusy()) return true;
  for (auto& kv : g_clients)
    if (kv.first != c.id && kv.second->has_tx) return true;
  return false;
}

void radioFrame(uint8_t* b) {
  kiss::putLe32(b, (uint32_t)std::lround(g_set.freq_mhz * 1e6));
  kiss::putLe32(b + 4, (uint32_t)std::lround(g_set.bw_khz * 1e3));
  b[8] = (uint8_t)g_set.sf;
  b[9] = (uint8_t)g_set.cr;
}

void handleHardware(Client& c, const uint8_t* d, size_t n) {
  if (n < 1) return;
  uint8_t sub = d[0];
  const uint8_t* a = d + 1;
  size_t an = n - 1;
  uint8_t b[16];
  switch (sub) {
    case kiss::HW_GET_RANDOM: {
      if (an < 1 || a[0] < 1 || a[0] > 64) { hwError(c, kiss::ERR_INVALID_PARAM); break; }
      std::vector<uint8_t> r(a[0]);
      for (auto& x : r) x = (uint8_t)g_rng();
      hwFrame(c, kiss::hwResp(sub), r.data(), r.size());
      break;
    }
    case kiss::HW_SET_RADIO:
    case kiss::HW_SET_TX_POWER:
      // The radio is shared: its settings are the modem's (Modem page), not any one app's.
      hwError(c, kiss::ERR_UNSUPPORTED);
      break;
    case kiss::HW_GET_RADIO: radioFrame(b); hwFrame(c, kiss::hwResp(sub), b, 10); break;
    case kiss::HW_GET_TX_POWER: b[0] = (uint8_t)g_set.tx_dbm; hwFrame(c, kiss::hwResp(sub), b, 1); break;
    case kiss::HW_GET_CURRENT_RSSI: {
      int8_t r = (int8_t)std::max(-128.0f, std::min(127.0f, g_radio.getCurrentRSSI()));
      hwFrame(c, kiss::hwResp(sub), (uint8_t*)&r, 1);
      break;
    }
    case kiss::HW_IS_CHANNEL_BUSY: b[0] = channelBusyFor(c) ? 1 : 0; hwFrame(c, kiss::hwResp(sub), b, 1); break;
    case kiss::HW_GET_AIRTIME:
      if (an < 1) { hwError(c, kiss::ERR_INVALID_LENGTH); break; }
      kiss::putLe32(b, g_radio.getEstAirtimeFor(a[0]));
      hwFrame(c, kiss::hwResp(sub), b, 4);
      break;
    case kiss::HW_GET_NOISE_FLOOR: {
      int16_t nf = (int16_t)g_radio.getNoiseFloor();
      hwFrame(c, kiss::hwResp(sub), (uint8_t*)&nf, 2);
      break;
    }
    case kiss::HW_GET_VERSION: b[0] = kiss::PROTOCOL_VERSION; b[1] = 0; hwFrame(c, kiss::hwResp(sub), b, 2); break;
    case kiss::HW_GET_STATS:
      kiss::putLe32(b, g_radio.getPacketsRecv());
      kiss::putLe32(b + 4, g_radio.getPacketsSent());
      kiss::putLe32(b + 8, g_radio.getPacketsRecvErrors());
      hwFrame(c, kiss::hwResp(sub), b, 12);
      break;
    case kiss::HW_GET_BATTERY: { uint16_t mv = 4200; hwFrame(c, kiss::hwResp(sub), (uint8_t*)&mv, 2); break; }
    case kiss::HW_GET_MCU_TEMP: {
      float t = g_radio.device().temperatureC();
      if (std::isnan(t)) { hwError(c, kiss::ERR_NO_CALLBACK); break; }
      int16_t tt = (int16_t)(t * 10.0f);
      hwFrame(c, kiss::hwResp(sub), (uint8_t*)&tt, 2);
      break;
    }
    case kiss::HW_GET_DEVICE_NAME: {
      std::string nm = g_radio.device().hwModel();
      if (nm.empty()) nm = "LibreSDR";
      hwFrame(c, kiss::hwResp(sub), (const uint8_t*)nm.data(), nm.size());
      break;
    }
    case kiss::HW_PING: hwFrame(c, kiss::hwResp(sub)); break;
    case kiss::HW_SET_SIGNAL_REPORT:
      if (an < 1) { hwError(c, kiss::ERR_INVALID_LENGTH); break; }
      c.signal_report = a[0] != 0;
      // fallthrough: Set replies with the Get response
    case kiss::HW_GET_SIGNAL_REPORT:
      b[0] = c.signal_report ? 1 : 0;
      hwFrame(c, kiss::hwResp(kiss::HW_GET_SIGNAL_REPORT), b, 1);
      break;
    case kiss::HW_GET_CAPABILITIES: kiss::putLe32(b, kiss::CAP_AGC_RESET); hwFrame(c, kiss::hwResp(sub), b, 4); break;
    case kiss::HW_SET_AGC_RESET_INTERVAL: {
      // The AD9361 runs its own AGC continuously; the interval is kept per client and reported back.
      if (an < 2) { hwError(c, kiss::ERR_INVALID_LENGTH); break; }
      unsigned s = a[0] | a[1] << 8;
      if (s > 1020) { hwError(c, kiss::ERR_INVALID_PARAM); break; }
      c.agc_reset_s = (uint16_t)(s / 4 * 4);
    }
      // fallthrough
    case kiss::HW_GET_AGC_RESET_INTERVAL:
      hwFrame(c, kiss::hwResp(kiss::HW_GET_AGC_RESET_INTERVAL), (uint8_t*)&c.agc_reset_s, 2);
      break;
    case kiss::HW_GET_FEM_STATE: b[0] = 0; b[1] = 0; hwFrame(c, kiss::hwResp(sub), b, 2); break;
    case kiss::HW_SET_FEM_STATE:
    case kiss::HW_SET_RX_BOOSTED_GAIN:
    case kiss::HW_GET_RX_BOOSTED_GAIN:
    case kiss::HW_REBOOT:
    case kiss::HW_GET_SENSORS:
    // The modem holds no identity: each app keeps its own keys and does its own crypto.
    case kiss::HW_GET_IDENTITY:
    case kiss::HW_VERIFY_SIGNATURE:
    case kiss::HW_SIGN_DATA:
    case kiss::HW_ENCRYPT_DATA:
    case kiss::HW_DECRYPT_DATA:
    case kiss::HW_KEY_EXCHANGE:
    case kiss::HW_HASH:
      hwError(c, kiss::ERR_UNSUPPORTED);
      break;
    default:
      hwError(c, kiss::ERR_UNKNOWN_CMD);
  }
}

void handleFrame(Client& c, uint8_t type, const uint8_t* d, size_t n) {
  if (type == kiss::CMD_RETURN) return;
  uint8_t port = type >> 4, cmd = type & 0x0F;
  if (port != 0) return;   // single-port modem
  switch (cmd) {
    case kiss::CMD_DATA:
      if (n < 1 || n > kiss::MAX_PACKET) return;   // the spec drops oversized frames silently
      if (c.has_tx || g_tx_owner == c.id) { hwError(c, kiss::ERR_TX_BUSY); return; }
      c.tx.assign(d, d + n);
      c.has_tx = true;
      c.tx_queued_ms = nowMs();
      c.tx_ready_ms = nowMs() + c.txdelay * 10ULL;
      break;
    case kiss::CMD_TXDELAY: if (n >= 1) c.txdelay = d[0]; break;
    case kiss::CMD_PERSISTENCE: if (n >= 1) c.persistence = d[0]; break;
    case kiss::CMD_SLOTTIME: if (n >= 1) c.slottime = d[0]; break;
    case kiss::CMD_TXTAIL: break;
    case kiss::CMD_FULLDUPLEX: if (n >= 1) c.fullduplex = d[0]; break;
    case kiss::CMD_SETHARDWARE: handleHardware(c, d, n); break;
  }
}

// Pick the next packet to send: clients in turn, each following its KISS CSMA settings.
void scheduleTx() {
  if (g_tx_owner != 0 || g_clients.empty()) return;
  uint64_t now = nowMs();
  std::vector<int> ids;
  for (auto& kv : g_clients) ids.push_back(kv.first);
  size_t start = 0;
  for (size_t i = 0; i < ids.size(); i++)
    if (ids[i] > g_rr) { start = i; break; }
  for (size_t k = 0; k < ids.size(); k++) {
    Client& c = *g_clients[ids[(start + k) % ids.size()]];
    if (!c.has_tx || now < c.tx_ready_ms) continue;
    if (!c.fullduplex) {
      if (channelBusy()) { c.tx_ready_ms = now + c.slottime * 10ULL; continue; }
      if ((uint8_t)g_rng() > c.persistence) { c.tx_ready_ms = now + c.slottime * 10ULL; continue; }
    }
    uint64_t t0 = nowMs();
    if (!g_radio.startSendRaw(c.tx.data(), (int)c.tx.size())) continue;
    if (g_debug)
      fprintf(stderr, "modem: app %d: %zu bytes, waited %llu ms, waveform %llu ms, airtime %u ms\n", c.id, c.tx.size(),
              (unsigned long long)(t0 - c.tx_queued_ms), (unsigned long long)(nowMs() - t0),
              g_radio.getEstAirtimeFor((int)c.tx.size()));
    g_tx_start = t0;
    g_tx_owner = c.id;
    g_tx_pkt = c.tx;
    g_tx_deadline = now + g_radio.getEstAirtimeFor((int)c.tx.size()) * 2 + 3000;
    c.has_tx = false;
    c.n_tx++;
    g_rr = c.id;
    return;
  }
}

void finishTx(bool ok) {
  if (g_debug) fprintf(stderr, "modem: TX done %s after %llu ms\n", ok ? "ok" : "FAILED", (unsigned long long)(nowMs() - g_tx_start));
  auto it = g_clients.find(g_tx_owner);
  if (it != g_clients.end()) {
    uint8_t r = ok ? 1 : 0;
    hwFrame(*it->second, kiss::HW_RESP_TX_DONE, &r, 1);
  }
  if (ok) {
    // The other apps hear it, as radios next to each other would.
    for (auto& kv : g_clients)
      if (kv.first != g_tx_owner) {
        deliver(*kv.second, g_tx_pkt.data(), (int)g_tx_pkt.size(), g_set.loop_snr, g_set.loop_rssi);
        g_n_loop++;
      }
  }
  g_tx_owner = 0;
}

// ------------------------------------------------------------------ control (dashboard)
std::string jsonEscape(const std::string& s) {
  std::string o;
  for (unsigned char ch : utf8Clean(s)) {
    if (ch == '"' || ch == '\\') { o += '\\'; o += (char)ch; }
    else if (ch < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", ch); o += b; }
    else o += (char)ch;
  }
  return o;
}

std::string statusJson() {
  RadioStatus rs = g_radio.status();
  char buf[1024];
  snprintf(buf, sizeof buf,
           "{\"uptime_secs\":%lu,\"radio\":{\"freq\":%.4f,\"bw\":%.2f,\"sf\":%d,\"cr\":%d,\"tx_dbm\":%d},"
           "\"sdr\":{\"hw\":\"%s\",\"uri\":\"%s\",\"rx_gain\":\"%s\",\"rx_gain_db\":%.1f,\"rx_agc\":%s,\"overloads\":%u,"
           "\"rx_gaps\":%u,\"rx_gap_ms\":%u,\"noise_floor_dbm\":%.1f,\"last_rssi\":%.1f,\"last_snr\":%.2f,\"temp_c\":%.1f,"
           "\"transmitting\":%s,\"tx_airtime_ms\":%u,\"rssi_cal\":%.1f},"
           "\"packets\":{\"recv\":%u,\"sent\":%u,\"recv_errors\":%u,\"looped\":%u},",
           (unsigned long)((nowMs() - g_start_ms) / 1000), g_set.freq_mhz, g_set.bw_khz, g_set.sf, g_set.cr, g_set.tx_dbm,
           jsonEscape(rs.hw_model).c_str(), jsonEscape(rs.uri).c_str(), jsonEscape(g_set.rx_gain).c_str(),
           rs.rx_gain_db, rs.rx_agc ? "true" : "false", rs.n_overloads, rs.n_rx_gaps, rs.rx_gap_ms,
           rs.noise_floor_dbm, rs.last_rssi, rs.last_snr, rs.temp_c > -100 && rs.temp_c < 200 ? rs.temp_c : 0.0f,
           rs.transmitting ? "true" : "false", rs.n_tx_airtime_ms, g_set.rssi_cal, rs.n_recv, rs.n_sent,
           rs.n_recv_errors, g_n_loop);
  std::string out = buf;
  out += "\"clients\":[";
  bool first = true;
  for (auto& kv : g_clients) {
    Client& c = *kv.second;
    snprintf(buf, sizeof buf, "%s{\"id\":%d,\"peer\":\"%s\",\"since\":%ld,\"rx\":%u,\"tx\":%u}", first ? "" : ",", c.id,
             jsonEscape(c.peer).c_str(), c.since, c.n_rx, c.n_tx);
    out += buf;
    first = false;
  }
  out += "],\"rx_log\":[";
  first = true;
  for (const RxEvent& e : g_radio.recentRx()) {
    char who[96];
    packetWhoJson(e.who, who, sizeof who);
    snprintf(buf, sizeof buf,
             "%s{\"t\":%ld,\"ok\":%s,\"len\":%d,\"type\":%d,\"route\":%d,\"snr\":%.1f,\"rssi\":%.0f,\"dbfs\":%.1f,"
             "\"gain\":%.0f,\"overload\":%s%s}",
             first ? "" : ",", e.time, e.ok ? "true" : "false", e.len, e.ok ? (e.header >> 2) & 0x0F : -1,
             e.ok ? e.header & 0x03 : -1, e.snr, e.rssi_dbm, e.rssi_dbfs, e.gain_db, e.overload ? "true" : "false", who);
    out += buf;
    first = false;
  }
  out += "]}";
  return out;
}

// Modem commands (dashboard over MQTT cmd/<topic>/modem, or the local line port):
//   status | radio <freq MHz> <bw kHz> <sf> <cr> | tx <dBm> | gain agc|<dB> | cal <dB>
std::string command(const std::string& line) {
  char w[16] = {0};
  sscanf(line.c_str(), "%15s", w);
  std::string cmd = w;
  if (cmd == "status") return statusJson();
  if (cmd == "radio") {
    double f, bw;
    int sf, cr;
    if (sscanf(line.c_str(), "radio %lf %lf %d %d", &f, &bw, &sf, &cr) != 4 || f < 137 || f > 1020 || bw < 7 || bw > 501 ||
        sf < 5 || sf > 12 || cr < 5 || cr > 8)
      return "Err - radio <freq MHz> <bw kHz> <sf 5-12> <cr 5-8>";
    g_set.freq_mhz = f; g_set.bw_khz = bw; g_set.sf = sf; g_set.cr = cr;
    applyRadio();
    saveSettings();
    return "OK - radio set";
  }
  if (cmd == "tx") {
    int dbm = atoi(line.c_str() + 2);
    if (dbm < -30 || dbm > 7) return "Err - TX power -30..7 dBm (AD9361 without an amplifier)";
    g_set.tx_dbm = dbm;
    g_radio.setTxPower((int8_t)dbm);
    saveSettings();
    return "OK - TX power " + std::to_string(dbm) + " dBm";
  }
  if (cmd == "gain") {
    std::string v = line.size() > 5 ? line.substr(5) : "";
    if (v != "agc") {
      char b[16];
      snprintf(b, sizeof b, "%.0f", std::max(0.0, std::min(73.0, atof(v.c_str()))));
      v = b;
    }
    g_set.rx_gain = v;
    if (!applyGain()) return "Err - gain not applied";
    saveSettings();
    return "OK - RX gain " + (v == "agc" ? std::string("automatic (AGC)") : v + " dB");
  }
  if (cmd == "cal") {
    g_set.rssi_cal = (float)atof(line.c_str() + 3);
    g_radio.setRssiCalibration(g_set.rssi_cal);
    saveSettings();
    return "OK";
  }
  return "Err - unknown command";
}

#ifdef MESHCORE_SDR_MQTT
mosquitto* g_mosq = nullptr;
std::string g_topic = "meshcore";
std::mutex g_cmd_mu;
std::deque<std::string> g_cmds;   // filled by the mosquitto thread, run on the main loop

void mqttPub(const std::string& leaf, const std::string& payload, bool retain) {
  if (!g_mosq) return;
  std::string t = "state/" + g_topic + "/modem/" + leaf;
  mosquitto_publish(g_mosq, nullptr, t.c_str(), (int)payload.size(), payload.data(), 0, retain);
}
#endif

int listenOn(const std::string& addr, int port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  inet_pton(AF_INET, addr.c_str(), &a.sin_addr);
  if (bind(fd, (sockaddr*)&a, sizeof a) != 0 || listen(fd, 8) != 0) {
    fprintf(stderr, "modem: cannot listen on %s:%d: %s\n", addr.c_str(), port, strerror(errno));
    close(fd);
    return -1;
  }
  fcntl(fd, F_SETFL, O_NONBLOCK);
  return fd;
}

void usage(const char* a0) {
  fprintf(stderr,
          "usage: %s [options]\n"
          "  -u, --uri URI         IIO context (default local:)\n"
          "  -d, --data-dir DIR    where modem.conf is kept (default /mnt/jffs2/meshcore-modem)\n"
          "  -l, --listen ADDR     address for apps to connect to (default 127.0.0.1)\n"
          "  -p, --port PORT       KISS port (default 5020)\n"
          "  -c, --cli-port PORT   modem commands on 127.0.0.1:PORT, 0 disables (default 5021)\n"
          "  -m, --mqtt HOST[:PORT] broker for the dashboard, 'none' disables (default 127.0.0.1:1883)\n"
          "  -i, --import FILE     radio settings to start from when modem.conf does not exist yet\n",
          a0);
}

}  // namespace

int main(int argc, char** argv) {
  sdr::SdrConfig cfg;
  cfg.uri = "local:";
  cfg.sample_rate = 0;
  cfg.if_offset = 0;
  std::string listen_addr = "127.0.0.1", mqtt_host = "127.0.0.1", import_file;
  int port = 5020, cli_port = 5021, mqtt_port = 1883;
  static option opts[] = {{"uri", required_argument, nullptr, 'u'},    {"data-dir", required_argument, nullptr, 'd'},
                          {"listen", required_argument, nullptr, 'l'}, {"port", required_argument, nullptr, 'p'},
                          {"cli-port", required_argument, nullptr, 'c'}, {"mqtt", required_argument, nullptr, 'm'},
                          {"import", required_argument, nullptr, 'i'}, {"help", no_argument, nullptr, 'h'},
                          {nullptr, 0, nullptr, 0}};
  int o;
  while ((o = getopt_long(argc, argv, "u:d:l:p:c:m:i:h", opts, nullptr)) != -1) {
    switch (o) {
      case 'u': cfg.uri = optarg; break;
      case 'd': g_data_dir = optarg; break;
      case 'l': listen_addr = optarg; break;
      case 'p': port = atoi(optarg); break;
      case 'c': cli_port = atoi(optarg); break;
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
  g_start_ms = nowMs();
  setvbuf(stdout, nullptr, _IOLBF, 0);
  signal(SIGINT, onSignal);
  signal(SIGTERM, onSignal);
  signal(SIGPIPE, SIG_IGN);

  mkdir(g_data_dir.c_str(), 0755);
  if (access(confPath().c_str(), F_OK) != 0 && !import_file.empty()) {
    // First start: take the radio settings the repeater used until now (written by the init script).
    std::string keep = confPath();
    std::ifstream in(import_file);
    std::ofstream out(keep);
    out << in.rdbuf();
    fprintf(stderr, "modem: radio settings imported from %s\n", import_file.c_str());
  }
  loadSettings();
  saveSettings();

  std::string err;
  if (!g_radio.init(cfg, err)) {
    fprintf(stderr, "modem: SDR init failed: %s\n", err.c_str());
    return 3;
  }
  g_radio.setRssiCalibration(g_set.rssi_cal);
  applyRadio();
  fprintf(stderr, "modem: RX gain %s: %s\n", g_set.rx_gain.c_str(), applyGain() ? "ok" : "failed");
  fprintf(stderr, "modem: %s, %.4f MHz BW %.1f kHz SF%d CR4/%d, %d dBm\n", g_radio.device().hwModel().c_str(),
          g_set.freq_mhz, g_set.bw_khz, g_set.sf, g_set.cr, g_set.tx_dbm);

  int lfd = listenOn(listen_addr, port);
  if (lfd < 0) return 4;
  fprintf(stderr, "modem: KISS on %s:%d\n", listen_addr.c_str(), port);
  int cfd = cli_port > 0 ? listenOn("127.0.0.1", cli_port) : -1;

#ifdef MESHCORE_SDR_MQTT
  if (!mqtt_host.empty()) {
    mosquitto_lib_init();
    g_mosq = mosquitto_new("meshcore-sdr-modem", true, nullptr);
    std::string off = "0", will = "state/" + g_topic + "/modem/online";
    mosquitto_will_set(g_mosq, will.c_str(), 1, off.data(), 0, true);
    mosquitto_connect_callback_set(g_mosq, [](mosquitto* m, void*, int rc) {
      if (rc != 0) return;
      std::string t = "cmd/" + g_topic + "/modem";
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

  std::map<int, std::string> cli_in;   // modem command connections: fd -> partial line
  uint64_t last_status = 0;
  uint8_t pkt[256];

  while (!g_stop) {
    std::vector<pollfd> fds{{lfd, POLLIN, 0}};
    if (cfd >= 0) fds.push_back({cfd, POLLIN, 0});
    for (auto& kv : cli_in) fds.push_back({kv.first, POLLIN, 0});
    std::vector<int> ids;
    for (auto& kv : g_clients) {
      fds.push_back({kv.second->fd, (short)(POLLIN | (kv.second->out.empty() ? 0 : POLLOUT)), 0});
      ids.push_back(kv.first);
    }
    poll(fds.data(), fds.size(), 2);
    size_t i = 0;
    if (fds[i++].revents & POLLIN) {
      sockaddr_in pa{};
      socklen_t pl = sizeof pa;
      int fd = accept(lfd, (sockaddr*)&pa, &pl);
      if (fd >= 0) {
        if (g_clients.size() >= 8) {
          close(fd);
        } else {
          fcntl(fd, F_SETFL, O_NONBLOCK);
          int one = 1;
          setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
          auto c = std::make_unique<Client>();
          c->fd = fd;
          c->id = g_next_id++;
          char ip[32];
          inet_ntop(AF_INET, &pa.sin_addr, ip, sizeof ip);
          c->peer = std::string(ip) + ":" + std::to_string(ntohs(pa.sin_port));
          c->since = (long)time(nullptr);
          fprintf(stderr, "modem: app %d connected from %s\n", c->id, c->peer.c_str());
          g_clients[c->id] = std::move(c);
        }
      }
    }
    int new_cli = -1;   // added after the loops below, so fds[] still lines up with them
    if (cfd >= 0 && (fds[i++].revents & POLLIN)) new_cli = accept(cfd, nullptr, nullptr);
    std::vector<int> cli_closed;
    for (auto& kv : cli_in) {
      if (!(fds[i++].revents & (POLLIN | POLLHUP | POLLERR))) continue;
      char buf[256];
      ssize_t n = recv(kv.first, buf, sizeof buf, 0);
      if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
      if (n <= 0) { cli_closed.push_back(kv.first); continue; }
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
    for (int fd : cli_closed) { close(fd); cli_in.erase(fd); }
    if (new_cli >= 0) cli_in[new_cli];

    std::vector<int> gone;
    for (int id : ids) {
      pollfd& p = fds[i++];
      Client& c = *g_clients[id];
      if (p.revents & POLLIN) {
        uint8_t buf[1024];
        ssize_t n = recv(c.fd, buf, sizeof buf, 0);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (n <= 0) { gone.push_back(id); continue; }
        c.dec.feed(buf, (size_t)n, [&](uint8_t t, const uint8_t* d, size_t len) { handleFrame(c, t, d, len); });
      } else if (p.revents & (POLLHUP | POLLERR)) {
        gone.push_back(id);
      }
    }
    for (int id : gone) {
      fprintf(stderr, "modem: app %d disconnected\n", id);
      close(g_clients[id]->fd);
      g_clients.erase(id);
    }

    // received packets to every app
    int n;
    while ((n = g_radio.recvRaw(pkt, sizeof pkt)) > 0)
      for (auto& kv : g_clients) deliver(*kv.second, pkt, n, g_radio.getLastSNR(), g_radio.getLastRSSI());

    // transmitter
    if (g_tx_owner != 0) {
      if (g_radio.isSendComplete()) { g_radio.onSendFinished(); finishTx(true); }
      else if (nowMs() > g_tx_deadline) { fprintf(stderr, "modem: TX timeout\n"); finishTx(false); }
    }
    scheduleTx();

    // write what is queued (sockets are non-blocking)
    for (auto& kv : g_clients) {
      Client& c = *kv.second;
      if (c.out.empty()) continue;
      ssize_t w = send(c.fd, c.out.data(), c.out.size(), MSG_NOSIGNAL);
      if (w > 0) c.out.erase(0, (size_t)w);
    }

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
    if (g_mosq && nowMs() - last_status >= 5000) {
      last_status = nowMs();
      mqttPub("status", statusJson(), true);
    }
#else
    (void)last_status;
#endif
  }
  fprintf(stderr, "modem: shutting down\n");
#ifdef MESHCORE_SDR_MQTT
  if (g_mosq) { mqttPub("online", "0", true); mosquitto_loop_stop(g_mosq, true); }
#endif
  g_radio.shutdown();
  return 0;
}
