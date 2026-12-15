// LibreSDR replacement for MeshCore's nRF52 Ethernet CLI.
//
// MeshCore's simple_repeater calls these hooks when ETHERNET_ENABLED is defined. Because
// src/port is searched before MeshCore's src, this header replaces the nRF52 one. Here the
// hooks are backed by src/control/ControlChannel.cpp: a localhost TCP line socket and,
// when built with libmosquitto, MQTT for the Tezuka dashboard.
#pragma once
#include <stddef.h>

void ethernet_start_task();
void ethernet_loop_maintain();
bool ethernet_read_line(char* ethernet_command, size_t buf_size);
bool ethernet_handle_command(const char* command, char* reply);
void ethernet_send_reply(const char* reply);
