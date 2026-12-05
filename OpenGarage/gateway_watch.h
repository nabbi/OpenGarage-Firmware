#pragma once
#include <stdint.h>

namespace og_wifi {
// Detects a station that still reports a connection but no longer exchanges
// traffic with its gateway. The caller sends one ICMP echo when due() and
// reports each reply. Arms on the first reply from a gateway, so a gateway
// that ignores ICMP is never reported silent. The arming survives reconnects
// to the same gateway: a link that is silent from the start of a session is
// still caught. Each trip without a reply in between doubles the silence
// window (3 to 48 min), bounding the cost if the gateway stops answering ICMP
// for good. All times are millis(); wrap-safe.
class GatewayWatch {
 public:
  static constexpr uint32_t INTERVAL_MS = 15000;
  static constexpr uint32_t SILENT_MS = 180000; // 12 echoes without a reply
  void connected(uint32_t now, uint32_t gateway) {
    if (gateway != gateway_) { gateway_ = gateway; armed_ = false; strikes_ = 0; }
    active_ = true; last_sent_ = now - INTERVAL_MS; last_reply_ = now;
  }
  void disconnected() { active_ = false; }
  bool due(uint32_t now) const { return active_ && uint32_t(now-last_sent_) >= INTERVAL_MS; }
  void sent(uint32_t now) { last_sent_ = now; }
  void reply(uint32_t now) { if (active_) { armed_ = true; strikes_ = 0; last_reply_ = now; } }
  bool silent(uint32_t now) const { return active_ && armed_ && uint32_t(now-last_reply_) >= window(); }
  // The caller reset the link because of silent().
  void tripped() { active_ = false; if (strikes_ < 4) ++strikes_; }
  bool armed() const { return armed_; }
  uint32_t window() const { return SILENT_MS << strikes_; }
 private:
  bool active_ = false, armed_ = false;
  uint8_t strikes_ = 0;
  uint32_t gateway_ = 0, last_sent_ = 0, last_reply_ = 0;
};
}
