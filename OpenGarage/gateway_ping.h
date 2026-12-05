#pragma once
#include <stdint.h>

// Minimal ICMP echo to the station gateway over the lwIP raw API.
// gateway is an IPv4 address in network byte order, as from IPAddress.
bool gateway_ping_send(uint32_t gateway);
// True once per echo reply from that gateway since the last call.
bool gateway_ping_take_reply();
