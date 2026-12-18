// LibreSDR replacement for MeshCore's helpers/ethernet/EthernetInterface.h.
//
// MeshCore's companion_radio serves the companion protocol (the phone app's) over Ethernet
// through ETHERNET_CLASS, a SerialEthernetInterface subclass that owns the TCP socket; the
// framing is MeshCore's own (SerialEthernetInterface.cpp, compiled unmodified). Boards with an
// Ethernet chip use ch390/ or RAK13800/; here the socket is Linux's.
#pragma once
#include "LinuxEthernetInterface.h"
#define ETHERNET_CLASS LinuxEthernetInterface
