// Remote control for the repeater: MeshCore CLI commands and a JSON status feed, over a
// localhost TCP line socket and (when built with libmosquitto) MQTT. MeshCore reaches this
// through its ETHERNET_ENABLED hooks (src/port/helpers/nrf52/EthernetCLI.h).
#pragma once
#include <string>

#ifndef MESHCORE_SDR_ROLE
#define MESHCORE_SDR_ROLE "repeater"
#endif
#define MESHCORE_SDR_ROLE_DEFAULT MESHCORE_SDR_ROLE

namespace control {

struct Config {
  int tcp_port = 5010;                  // 127.0.0.1 only; 0 disables
  std::string mqtt_host = "127.0.0.1";  // empty disables MQTT
  int mqtt_port = 1883;
  std::string data_dir = ".";           // where observer.conf lives (the repeater data dir)
  std::string topic = "meshcore";       // publishes state/<topic>/{status,reply,online}; listens on cmd/<topic>/cli
  int status_period_ms = 5000;
  std::string role = MESHCORE_SDR_ROLE_DEFAULT;   // "repeater", "room" or "observer" (status JSON)
  bool observer = false;                // report packets to MQTT analyzers (observer.conf); always on without the modem service
};

extern Config g_config;

// The full status document (also what the "status" command returns).
std::string statusJson();

// Run one MeshCore CLI command (as the serial console would) and return its reply.
std::string runCli(const std::string& cmd);

}  // namespace control
