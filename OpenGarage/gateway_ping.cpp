#include "gateway_ping.h"
#include <lwip/raw.h>
#include <lwip/icmp.h>
#include <lwip/inet_chksum.h>
#include <lwip/ip_addr.h>

namespace {
constexpr uint16_t ECHO_ID = 0x4f47; // "OG"
raw_pcb *echo_pcb = nullptr;
uint16_t echo_seq = 0;
uint32_t echo_target = 0;
volatile bool echo_reply = false;

// Raw IPv4 input starts at the IP header. Consume only our own echo replies;
// everything else continues to lwIP unchanged.
u8_t on_icmp(void *, raw_pcb *, pbuf *p, const ip_addr_t *addr) {
	if (!addr || !IP_IS_V4(addr) || ip4_addr_get_u32(ip_2_ip4(addr)) != echo_target) return 0;
	uint8_t vhl;
	if (pbuf_copy_partial(p, &vhl, 1, 0) != 1) return 0;
	icmp_echo_hdr echo;
	if (pbuf_copy_partial(p, &echo, sizeof(echo), uint16_t((vhl & 0x0f) * 4)) != sizeof(echo)) return 0;
	if (ICMPH_TYPE(&echo) != ICMP_ER || echo.id != PP_HTONS(ECHO_ID)) return 0;
	echo_reply = true;
	pbuf_free(p);
	return 1;
}
}

bool gateway_ping_send(uint32_t gateway) {
	if (!gateway) return false;
	if (!echo_pcb) {
		echo_pcb = raw_new(IP_PROTO_ICMP);
		if (!echo_pcb) return false;
		raw_recv(echo_pcb, on_icmp, nullptr);
	}
	echo_target = gateway;
	pbuf *p = pbuf_alloc(PBUF_IP, sizeof(icmp_echo_hdr), PBUF_RAM);
	if (!p) return false;
	auto *echo = static_cast<icmp_echo_hdr *>(p->payload);
	ICMPH_TYPE_SET(echo, ICMP_ECHO);
	ICMPH_CODE_SET(echo, 0);
	echo->id = PP_HTONS(ECHO_ID);
	echo->seqno = lwip_htons(++echo_seq);
	echo->chksum = 0;
	echo->chksum = inet_chksum(echo, sizeof(*echo));
	ip_addr_t dst;
	ip_addr_set_ip4_u32(&dst, gateway);
	const err_t err = raw_sendto(echo_pcb, p, &dst);
	pbuf_free(p);
	return err == ERR_OK;
}

bool gateway_ping_take_reply() {
	const bool seen = echo_reply;
	echo_reply = false;
	return seen;
}
