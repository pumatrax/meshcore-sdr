// MeshCore companion protocol over TCP on Linux: one app connection at a time, as on the
// Ethernet boards (a new connection replaces the old one).
#pragma once
#include <helpers/ethernet/SerialEthernetInterface.h>
#include <string>

extern int g_companion_tcp_port;          // default ETHERNET_TCP_PORT (5000)
extern std::string g_companion_listen;    // default 0.0.0.0: the phone app connects over the LAN
extern std::string g_companion_peer;      // address of the connected app, empty when none
extern long g_companion_peer_since;       // when it connected (unix time)

class LinuxEthernetInterface : public SerialEthernetInterface {
  int listen_fd_ = -1, client_fd_ = -1;
  uint8_t buf_[512];
  size_t head_ = 0, tail_ = 0;
  void dropClient();
  void fill();

public:
  bool begin();
  void loop() override;
  bool isConnected() const override { return client_fd_ >= 0; }
  int available() override;
  int read() override;
  size_t write(const uint8_t* buf, size_t size) override;
};
