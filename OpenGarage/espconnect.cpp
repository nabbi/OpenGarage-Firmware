/* OpenGarage Firmware
 *
 * ESPConnect functions
 * Mar 2016 @ OpenGarage.io
 *
 * This file is part of the OpenGarage library
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see
 * <http://www.gnu.org/licenses/>.
 */

#include "espconnect.h"
#include "OpenGarage.h"
#include "json_escape.h"
#include "gateway_ping.h"

og_wifi::Recovery station_recovery;
uint8_t station_disconnect_reason = 0;
static WiFiEventHandler station_disconnect_handler;

// Latched at network startup; option changes take effect after reboot.
static WiFiPhyMode_t station_phy = WIFI_PHY_MODE_11N;
og_wifi::Selection station_selection;
static og_wifi::Selection::Scan station_scan = og_wifi::Selection::Scan::NONE;
static uint32_t station_scan_ms = 0;
static bool station_was_online = false, station_scan_broken = false;
// Probe scans while waiting out a long backoff; see service_station_network.
static bool station_probe = false, station_probe_retried = false;
static uint32_t station_probe_ms = 0, station_probe_attempts = 0;
static const char *station_selection_result = "Idle";

const char *station_selection_status() { return station_selection_result; }

static void begin_station_scan(const char *ssid, og_wifi::Selection::Scan scan) {
	station_scan = scan; station_scan_ms = millis();
	station_selection.begin(scan);
	station_selection_result = scan == og_wifi::Selection::Scan::CONFIRM ? "Confirming candidate" : "Scanning";
	// Never call this during an association/DHCP attempt: the pinned SDK scan
	// path disconnects an in-progress attempt. Connected scans retain the link.
	WiFi.scanNetworks(true, true, scan == og_wifi::Selection::Scan::CONFIRM ? station_selection.confirm_channel() : 0,
		 reinterpret_cast<uint8_t *>(const_cast<char *>(ssid)));
}

static bool usable_scan_result(int i, const char *ssid, const char *pass) {
	if (WiFi.SSID(i) != ssid) return false;
	const uint8_t enc = WiFi.encryptionType(i);
	// No downgrade to an open network when a password is configured.
	return *pass ? (enc == ENC_TYPE_CCMP || enc == ENC_TYPE_TKIP || enc == ENC_TYPE_AUTO) : enc == ENC_TYPE_NONE;
}

// Full STA radio reset. Reapplies settings the SDK does not keep across modes.
static void reset_station_radio() {
	const auto hostname = WiFi.hostname();
	WiFi.mode(WIFI_OFF);
	// mode() reports SDK failures; never leave the radio off until the next
	// attempt. WiFi.begin() would retry enableSTA, but only once per backoff.
	for (int tries = 0; tries < 3 && !WiFi.mode(WIFI_STA); ++tries) {}
	WiFi.setPhyMode(station_phy);
	WiFi.hostname(hostname.c_str());
	WiFi.setAutoReconnect(false);
	WiFi.setSleep(false);
	WiFi.setOutputPower(20.5);
	// Reapply configured addressing before the next connection. A radio
	// reset must not rely on SDK retention of static IP/DNS.
	OpenGarage::config_ip();
}

// Continuous offline time, for escalation by the caller.
static bool station_offline = false;
static uint32_t station_offline_since = 0, station_radio_reset_ms = 0, station_radio_reset_count = 0;
uint32_t station_offline_ms() { return station_offline ? millis()-station_offline_since : 0; }
uint32_t station_radio_resets() { return station_radio_reset_count; }

// A link can stay "connected" with an address while no frame reaches the
// gateway; WiFi.status() never changes and recovery never starts.
static og_wifi::GatewayWatch station_gateway;
static uint32_t station_gateway_reset_count = 0;
uint32_t station_gateway_resets() { return station_gateway_reset_count; }
bool station_gateway_armed() { return station_gateway.armed(); }

void service_station_network(const char *ssid, const char *pass, bool critical_busy, bool motion_busy,
                             bool selection_enabled, bool roam_busy) {
	using Scan = og_wifi::Selection::Scan;
	using Action = og_wifi::Recovery::Action;
	const uint32_t now = millis();
	bool online = WiFi.status() == WL_CONNECTED && WiFi.localIP();
	if (online && !station_was_online) {
		const bool different = station_selection.target.valid && !station_selection.target.same(WiFi.BSSID());
		if (different) station_selection.cancel();
		station_selection.connected(now);
		station_gateway.connected(now, uint32_t(WiFi.gatewayIP()));
		station_selection_result = different ? "Connected to different AP" : "Connected";
	} else if (!online && station_was_online) { station_selection.disconnected(); station_gateway.disconnected(); }
	station_was_online = online;
	if (online) station_offline = station_probe_retried = false;
	else if (!station_offline) { station_offline = true; station_offline_since = station_radio_reset_ms = now; }
	station_selection.sample(now, online ? WiFi.RSSI() : -127);

	if (gateway_ping_take_reply()) station_gateway.reply(now);
	if (online && station_scan == Scan::NONE) {
		if (station_gateway.silent(now) && !critical_busy && !motion_busy) {
			// The gateway answered before and has not for 3 min (longer after
			// repeated trips). Treat the link as lost; recovery reconnects.
			++station_gateway_reset_count;
			reset_station_radio();
			online = false; station_was_online = false;
			station_selection.disconnected(); station_selection.cancel();
			station_gateway.tripped();
			station_selection_result = "Gateway silent; radio reset";
		} else if (station_gateway.due(now)) {
			station_gateway.sent(now);
			gateway_ping_send(uint32_t(WiFi.gatewayIP()));
		}
	}

	if (station_scan != Scan::NONE) {
		const int n = WiFi.scanComplete();
		if (n == WIFI_SCAN_RUNNING && uint32_t(now-station_scan_ms) < 10000) return;
		const Scan completed = station_scan; station_scan = Scan::NONE;
		if (n == WIFI_SCAN_RUNNING) {
			// A missing scan callback must not strand recovery. Reset only the
			// radio and use SSID-only recovery for this boot; scanDelete alone
			// cannot cancel a scan in the pinned core. No MCU reboot/flash write.
			reset_station_radio();
			station_scan_broken = true; station_selection.plain_next = true;
			online = false; station_was_online = false;
			station_selection.disconnected(); station_selection.cancel();
			station_selection_result = "Scan timed out; plain SSID recovery";
		} else if (selection_enabled) {
			for (int i=0; i<n; ++i) {
				if (!usable_scan_result(i, ssid, pass)) continue;
				og_wifi::AccessPoint ap;
				memcpy(ap.bssid, WiFi.BSSID(i), 6); ap.channel = WiFi.channel(i);
				ap.rssi = WiFi.RSSI(i); ap.valid = true;
				station_selection.offer(now, ap, online ? WiFi.BSSID() : nullptr);
			}
			const bool roam = station_selection.finish(now, online ? WiFi.RSSI() : -127);
			station_selection_result = completed == Scan::RECOVERY ? "Scan complete" :
				(roam ? "Candidate confirmed" : "Scan complete; waiting");
			if (completed != Scan::RECOVERY && (!online || critical_busy || motion_busy || roam_busy)) {
				station_selection.no_candidate(now); // discard stale/busy scan results
			} else if (roam) {
				WiFi.disconnect(false, false); online = false; station_was_online = false;
				station_recovery.roam(now); station_selection_result = "Roaming";
			}
		} else station_selection.cancel();
		WiFi.scanDelete();
		if (station_probe) {
			// The AP was absent at the last attempt and is visible again: retry now
			// instead of waiting out a backoff of up to five minutes. Credential
			// failures report other reasons and keep their full backoff. At most
			// one early retry per backoff step: roam() does not advance the
			// backoff, and an AP that is visible but never joinable must not be
			// retried every probe.
			station_probe = false;
			bool seen = false;
			for (int i=0; i<n && !seen; ++i) seen = usable_scan_result(i, ssid, pass);
			if (seen && (station_disconnect_reason == WIFI_DISCONNECT_REASON_BEACON_TIMEOUT ||
			             station_disconnect_reason == WIFI_DISCONNECT_REASON_NO_AP_FOUND) &&
			    station_recovery.state() == og_wifi::Recovery::State::WAITING &&
			    !(station_probe_retried && station_recovery.attempts() == station_probe_attempts + 1)) {
				station_probe_retried = true; station_probe_attempts = station_recovery.attempts();
				station_recovery.roam(now);
				station_selection_result = "Network visible again; retrying";
			}
		} else if (completed == Scan::RECOVERY) station_recovery.scan_finished(now);
		// A connected scan that lost its link must not carry a roam candidate
		// into offline recovery. Recovery will schedule its own fresh scan.
		if (completed != Scan::RECOVERY && !online && station_recovery.state() != og_wifi::Recovery::State::WAITING)
			station_selection.cancel();
	}

	// Plain reconnects cannot clear a wedged radio. After 10 min offline, reset
	// the radio between attempts, at most once per 10 min.
	if (!online && station_offline && uint32_t(now-station_radio_reset_ms) >= 600000 &&
	    station_recovery.state() == og_wifi::Recovery::State::WAITING) {
		station_radio_reset_ms = now; ++station_radio_reset_count;
		reset_station_radio();
		station_selection_result = "Offline 10 min; radio reset";
	}

	if (station_scan_broken && WiFi.scanComplete() >= 0) WiFi.scanDelete(); // discard a late callback
	// While waiting out a long backoff after the AP vanished (router reboot or
	// outage), look for it every 30 s. Scans run only between attempts.
	if (!online && !critical_busy && !motion_busy && !station_scan_broken && station_scan == Scan::NONE &&
	    station_recovery.state() == og_wifi::Recovery::State::WAITING &&
	    station_recovery.retry_in_ms(now) > 30000 && uint32_t(now-station_probe_ms) >= 30000 &&
	    (station_disconnect_reason == WIFI_DISCONNECT_REASON_BEACON_TIMEOUT ||
	     station_disconnect_reason == WIFI_DISCONNECT_REASON_NO_AP_FOUND)) {
		station_probe = true; station_probe_ms = now;
		begin_station_scan(ssid, Scan::RECOVERY);
		return;
	}
	const bool select = selection_enabled && !station_scan_broken;
	const auto action = station_recovery.step(now, online, critical_busy, motion_busy,
		select && !station_selection.plain_next);
	if (action == Action::SCAN) { begin_station_scan(ssid, Scan::RECOVERY); return; }
	if (action == Action::DISCONNECT) {
		station_selection.failed(now);
		station_selection_result = "Attempt expired; retry scheduled";
	}
	if (action == Action::CONNECT || action == Action::DISCONNECT) {
		WiFi.setAutoReconnect(false);
		WiFi.disconnect(false, false);
		if (action == Action::CONNECT) {
			const auto &target = station_selection.target;
			const bool targeted = select && target.valid && !station_selection.plain_next;
			WiFi.begin(ssid, pass, targeted ? target.channel : 0, targeted ? target.bssid : nullptr);
			station_selection.plain_next = false;
			station_selection_result = targeted ? "Trying selected AP" : "Trying SSID fallback";
		}
		return;
	}
	if (!select) {
		if (online) {
			station_selection.cancel();
			station_selection_result = selection_enabled ? "Scanning disabled after timeout" : "AP selection off";
		}
		return;
	}
	if (online) {
		const auto scan = station_selection.due(now, !critical_busy && !motion_busy && !roam_busy);
		if (scan != Scan::NONE) begin_station_scan(ssid, scan);
	}
}


String scan_network() {
	DEBUG_PRINTLN(F("scan network"));
	WiFi.mode(WIFI_STA);
	WiFi.disconnect();
	byte n = WiFi.scanNetworks();
	String wirelessinfo;
	if (n>32) n = 32; // limit to 32 ssids max
	wirelessinfo.reserve(STRING_RESERVE_SIZE); // pre-reserve memory to reduce the overhead of String's +=
	//Maintain old format of wireless network JSON for mobile app compat
	wirelessinfo = "{\"ssids\":[";
	for(int i=0;i<n;i++) {
		wirelessinfo += "\"";
		append_json_escaped(wirelessinfo, WiFi.SSID(i));
		wirelessinfo += "\"";
		if(i<n-1) wirelessinfo += ",\r\n";
	}
	wirelessinfo += "],";
	wirelessinfo += "\"rssis\":[";
	for(int i=0;i<n;i++) {
		wirelessinfo += "\"";
		wirelessinfo += WiFi.RSSI(i);
		wirelessinfo += "\"";
		if(i<n-1) wirelessinfo += ",\r\n";
	}
	wirelessinfo += "]";
	return wirelessinfo;
}

void start_network_ap(const char *ssid, const char *pass) {
	if(!ssid) return;
	DEBUG_PRINTLN(F("AP mode"));
	if(pass)
		WiFi.softAP(ssid, pass);
	else
		WiFi.softAP(ssid);
	WiFi.mode(WIFI_AP_STA); // start in AP_STA mode
	WiFi.disconnect();  // disconnect from router
}

void start_network_sta(const char *ssid, const char *pass, const char *hostname, bool staonly) {
	if(!ssid || !pass) return;
	DEBUG_PRINTLN(F("Sarting start_network_sta"));
	if(staonly){
		DEBUG_PRINTLN(F("Setting STA mode"));
		//WiFi.mode(WIFI_OFF); //Fix for bug in 2.3 on connect after SoftAP mode
		if(WiFi.getMode() != WIFI_STA)  WiFi.mode(WIFI_STA);
	}else{
		//WiFi.mode(WIFI_OFF);
		if(WiFi.getMode() != WIFI_AP_STA) WiFi.mode(WIFI_AP_STA);
		DEBUG_PRINTLN(F("Setting to AP+STA mode"));
	}
	station_phy = OpenGarage::options[OPTION_WFG].ival == 1 ? WIFI_PHY_MODE_11G : WIFI_PHY_MODE_11N;
	WiFi.setPhyMode(station_phy);
	if(hostname != NULL) {
		WiFi.hostname(hostname);
	}
	// Both paths record why the station disconnects. AP setup reports it so the
	// page can tell a wrong password or a missing network from a slow join.
	station_disconnect_reason = 0;
	station_disconnect_handler = WiFi.onStationModeDisconnected([](const WiFiEventStationModeDisconnected &event) {
		station_disconnect_reason = event.reason;
	});
	if (staonly) {
		// Configured station mode has one reconnect owner. AP provisioning keeps
		// its existing trial-connect flow and does not run this manager.
		WiFi.setAutoReconnect(false);
		WiFi.disconnect(false, false);
		station_recovery.start(millis());
		station_selection.reset(); station_scan = og_wifi::Selection::Scan::NONE;
		station_scan_broken = station_was_online = false;
		// A probe scan in flight would otherwise claim the next recovery scan
		// and leave recovery waiting for scan_finished() forever.
		station_probe = station_probe_retried = station_offline = false;
		station_gateway = og_wifi::GatewayWatch();
	} else {
		WiFi.begin(ssid, pass);
		WiFi.setAutoReconnect(true);
	}
	WiFi.setSleep(false); // work-around for ARP issue: disable sleep mode
	WiFi.setOutputPower(20.5);
}

void start_network_sta_with_ap(const char *ssid, const char *pass, const char *hostname) {
	start_network_sta(ssid, pass, hostname, false);
}

void start_network_sta(const char *ssid, const char *pass, const char *hostname) {
	start_network_sta(ssid, pass, hostname, true);
}

