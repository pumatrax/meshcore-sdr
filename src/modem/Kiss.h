// MeshCore KISS modem protocol (MeshCore docs/kiss_modem_protocol.md, examples/kiss_modem):
// framing and the command codes, shared by the modem service and the KissRadio client.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace kiss {

constexpr uint8_t FEND = 0xC0, FESC = 0xDB, TFEND = 0xDC, TFESC = 0xDD;
constexpr size_t MAX_FRAME = 512;    // unescaped type + data
constexpr size_t MAX_PACKET = 255;   // MeshCore MAX_TRANS_UNIT

// Standard KISS commands (low nibble of the type byte; the high nibble is the port).
constexpr uint8_t CMD_DATA = 0x00, CMD_TXDELAY = 0x01, CMD_PERSISTENCE = 0x02, CMD_SLOTTIME = 0x03,
                  CMD_TXTAIL = 0x04, CMD_FULLDUPLEX = 0x05, CMD_SETHARDWARE = 0x06, CMD_RETURN = 0xFF;

// SetHardware sub-commands (host to modem).
enum : uint8_t {
  HW_GET_IDENTITY = 0x01, HW_GET_RANDOM = 0x02, HW_VERIFY_SIGNATURE = 0x03, HW_SIGN_DATA = 0x04,
  HW_ENCRYPT_DATA = 0x05, HW_DECRYPT_DATA = 0x06, HW_KEY_EXCHANGE = 0x07, HW_HASH = 0x08,
  HW_SET_RADIO = 0x09, HW_SET_TX_POWER = 0x0A, HW_GET_RADIO = 0x0B, HW_GET_TX_POWER = 0x0C,
  HW_GET_CURRENT_RSSI = 0x0D, HW_IS_CHANNEL_BUSY = 0x0E, HW_GET_AIRTIME = 0x0F, HW_GET_NOISE_FLOOR = 0x10,
  HW_GET_VERSION = 0x11, HW_GET_STATS = 0x12, HW_GET_BATTERY = 0x13, HW_GET_MCU_TEMP = 0x14,
  HW_GET_SENSORS = 0x15, HW_GET_DEVICE_NAME = 0x16, HW_PING = 0x17, HW_REBOOT = 0x18,
  HW_SET_SIGNAL_REPORT = 0x19, HW_GET_SIGNAL_REPORT = 0x1A, HW_GET_CAPABILITIES = 0x1B,
  HW_SET_AGC_RESET_INTERVAL = 0x1C, HW_GET_AGC_RESET_INTERVAL = 0x1D, HW_SET_FEM_STATE = 0x1E,
  HW_GET_FEM_STATE = 0x1F, HW_SET_RX_BOOSTED_GAIN = 0x20, HW_GET_RX_BOOSTED_GAIN = 0x21,
};
constexpr uint8_t hwResp(uint8_t cmd) { return cmd | 0x80; }
constexpr uint8_t HW_RESP_OK = 0xF0, HW_RESP_ERROR = 0xF1, HW_RESP_TX_DONE = 0xF8, HW_RESP_RX_META = 0xF9;
constexpr uint8_t ERR_INVALID_LENGTH = 0x01, ERR_INVALID_PARAM = 0x02, ERR_NO_CALLBACK = 0x03,
                  ERR_UNKNOWN_CMD = 0x05, ERR_TX_BUSY = 0x07, ERR_UNSUPPORTED = 0x08;
constexpr uint32_t CAP_AGC_RESET = 1u << 0;
constexpr uint8_t PROTOCOL_VERSION = 2;    // the protocol version this implements (KISS_FIRMWARE_VERSION)

// Appends one escaped frame to out.
inline void encode(uint8_t type, const uint8_t* data, size_t len, std::string& out) {
  auto put = [&](uint8_t b) {
    if (b == FEND) { out += (char)FESC; out += (char)TFEND; }
    else if (b == FESC) { out += (char)FESC; out += (char)TFESC; }
    else out += (char)b;
  };
  out += (char)FEND;
  put(type);
  for (size_t i = 0; i < len; i++) put(data[i]);
  out += (char)FEND;
}

inline void encodeHw(uint8_t sub, const uint8_t* data, size_t len, std::string& out) {
  std::vector<uint8_t> b(1 + len);
  b[0] = sub;
  for (size_t i = 0; i < len; i++) b[1 + i] = data[i];
  encode(CMD_SETHARDWARE, b.data(), b.size(), out);
}

// Byte-stream decoder: call feed() with whatever arrived; on_frame(type, data, len) runs once
// per complete frame. Oversized frames are dropped.
class Decoder {
public:
  template <typename F>
  void feed(const uint8_t* p, size_t n, F&& on_frame) {
    for (size_t i = 0; i < n; i++) {
      uint8_t b = p[i];
      if (b == FEND) {
        if (!buf_.empty() && !overflow_) on_frame(buf_[0], buf_.data() + 1, buf_.size() - 1);
        buf_.clear();
        esc_ = overflow_ = false;
        continue;
      }
      if (esc_) {
        esc_ = false;
        b = b == TFEND ? FEND : b == TFESC ? FESC : b;
      } else if (b == FESC) {
        esc_ = true;
        continue;
      }
      if (buf_.size() >= MAX_FRAME) overflow_ = true;
      else buf_.push_back(b);
    }
  }
private:
  std::vector<uint8_t> buf_;
  bool esc_ = false, overflow_ = false;
};

inline void putLe32(uint8_t* p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
inline uint32_t getLe32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

}  // namespace kiss
