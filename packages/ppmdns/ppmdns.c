/* SPDX-License-Identifier: GPL-3.0-or-later */
/* PaperJetOS: tiny zero-dependency RFC 6762 IPv4 mDNS responder for <hostname>.local.
 *
 * Usage:
 *   ppmdns [hostname [iface]]   default: paperjet wlan0
 *   ppmdns --self-test          run wire-format self-tests and exit 0
 *
 * Listens on UDP 224.0.0.251:5353, announces <hostname>.local -> IPv4 on start,
 * answers A/ANY queries dynamically using only the named interface's IPv4 address,
 * formats RFC 6762 §6.7 legacy unicast replies (QDCOUNT=1, no cache-flush, TTL<=10),
 * and sends a TTL=0 goodbye packet on SIGTERM/SIGINT.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#define MDNS_ADDR       "224.0.0.251"
#define MDNS_PORT       5353
#define MDNS_TTL        120u
#define MDNS_LEGACY_TTL 10u

static volatile sig_atomic_t g_stop;
static volatile sig_atomic_t g_hup;

static void on_sig(int sig)
{
	if (sig == SIGHUP) g_hup = 1;
	else g_stop = 1;
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)((uint16_t)p[0] << 8 | p[1]); }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void wr32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

/* Decode a DNS name at pkt[off..len) into dotted lowercase out (no trailing dot).
 * Returns next offset after the name in the original stream, or -1 on malformed input/loop. */
static int decode_name(const uint8_t *pkt, size_t len, size_t off, char *out, size_t cap)
{
	size_t cur = off, end_off = 0, o = 0;
	int jumped = 0, steps = 0;
	if (!cap) return -1;
	out[0] = 0;
	while (cur < len && steps++ < 128) {
		uint8_t b = pkt[cur];
		if (b == 0) {
			if (!jumped) end_off = cur + 1;
			out[o] = 0;
			return (int)end_off;
		}
		if ((b & 0xC0u) == 0xC0u) {
			if (cur + 1 >= len) return -1;
			size_t ptr = ((size_t)(b & 0x3Fu) << 8) | pkt[cur + 1];
			if (ptr >= len || ptr == cur) return -1;
			if (!jumped) { end_off = cur + 2; jumped = 1; }
			cur = ptr;
			continue;
		}
		if (b & 0xC0u) return -1;
		cur++;
		if (cur + b > len) return -1;
		if (o && o + 1 < cap) out[o++] = '.';
		if (o + b >= cap) return -1;
		for (uint8_t i = 0; i < b; i++)
			out[o++] = (char)tolower((unsigned char)pkt[cur + i]);
		cur += b;
	}
	return -1;
}

static size_t write_host_local(uint8_t *buf, size_t cap, size_t p, const char *host, size_t hlen)
{
	if (p + 1 + hlen + 7 > cap) return 0;
	buf[p++] = (uint8_t)hlen;
	memcpy(buf + p, host, hlen);
	p += hlen;
	buf[p++] = 5;
	memcpy(buf + p, "local", 5);
	p += 5;
	buf[p++] = 0;
	return p;
}

/* Build an mDNS or RFC 6762 §6.7 legacy unicast A-record response for "<host>.local" -> ip4 (network byte order). */
static size_t build_a_response_ex(uint8_t *buf, size_t cap, uint16_t id, const char *host, uint32_t ip4,
                                  uint32_t ttl, int legacy, uint16_t qtype, uint16_t qclass)
{
	size_t hlen = strlen(host);
	if (hlen == 0 || hlen > 63) return 0;
	size_t name_len = 1 + hlen + 7;
	size_t need = 12 + (legacy ? name_len + 4 : 0) + name_len + 10 + 4;
	if (need > cap) return 0;
	memset(buf, 0, need);
	wr16(buf + 0, legacy ? id : 0);
	wr16(buf + 2, 0x8400u);              /* QR=1, AA=1 */
	wr16(buf + 4, legacy ? 1u : 0u);     /* QDCOUNT=1 for RFC 6762 §6.7 legacy unicast */
	wr16(buf + 6, 1u);                   /* ANCOUNT=1 */
	size_t p = 12;
	if (legacy) {
		p = write_host_local(buf, cap, p, host, hlen);
		if (!p) return 0;
		wr16(buf + p, qtype ? qtype : 1u);
		wr16(buf + p + 2, (uint16_t)(qclass & 0x7FFFu ? qclass & 0x7FFFu : 1u));
		p += 4;
	}
	p = write_host_local(buf, cap, p, host, hlen);
	if (!p) return 0;
	wr16(buf + p, 1u);                                           /* TYPE A */
	wr16(buf + p + 2, legacy ? 0x0001u : 0x8001u);               /* no cache-flush for legacy unicast */
	wr32(buf + p + 4, (legacy && ttl > MDNS_LEGACY_TTL) ? MDNS_LEGACY_TTL : ttl);
	wr16(buf + p + 8, 4u);                                       /* RDLENGTH */
	memcpy(buf + p + 10, &ip4, 4);
	return p + 14;
}

static size_t build_a_response(uint8_t *buf, size_t cap, uint16_t id, const char *host, uint32_t ip4, uint32_t ttl)
{
	return build_a_response_ex(buf, cap, id, host, ip4, ttl, 0, 0, 0);
}

/* Inspect query packet; sets *want_unicast, *qtype_out, and *qclass_out.
 * Returns 1 if it asks A/ANY for target ("host.local"). */
static int query_matches(const uint8_t *pkt, size_t len, const char *target,
                         int *want_unicast, uint16_t *qtype_out, uint16_t *qclass_out)
{
	*want_unicast = 0;
	if (qtype_out) *qtype_out = 0;
	if (qclass_out) *qclass_out = 0;
	if (len < 12) return 0;
	uint16_t flags = rd16(pkt + 2);
	if (flags & 0x8000u) return 0;       /* response, not query */
	if ((flags & 0x7800u) != 0) return 0; /* non-standard opcode */
	uint16_t qd = rd16(pkt + 4);
	if (qd == 0 || qd > 64) return 0;
	size_t off = 12;
	for (uint16_t i = 0; i < qd; i++) {
		char name[256];
		int next = decode_name(pkt, len, off, name, sizeof name);
		if (next < 0 || (size_t)next + 4 > len) return 0;
		uint16_t qtype = rd16(pkt + next);
		uint16_t qclass = rd16(pkt + next + 2);
		off = (size_t)next + 4;
		uint16_t cls = qclass & 0x7FFFu;
		if ((cls == 1 || cls == 255) && (qtype == 1 || qtype == 255) && !strcasecmp(name, target)) {
			*want_unicast = (qclass & 0x8000u) != 0;
			if (qtype_out) *qtype_out = qtype;
			if (qclass_out) *qclass_out = cls;
			return 1;
		}
	}
	return 0;
}

/* Find current IPv4 address for iface strictly (never fall back to tailscale0/other links when iface is named).
 * Skips loopback and point-to-point interfaces. Returns network byte order, or 0. */
static uint32_t get_ipv4(const char *iface)
{
	struct ifaddrs *ifa = NULL;
	if (getifaddrs(&ifa) != 0) return 0;
	uint32_t found = 0;
	for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
		if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
		if (!(p->ifa_flags & IFF_UP) || (p->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT))) continue;
		uint32_t addr = ((const struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr;
		if (!addr) continue;
		if (iface && iface[0]) {
			if (p->ifa_name && !strcmp(p->ifa_name, iface)) {
				found = addr;
				break;
			}
			continue;
		}
		found = addr;
		break;
	}
	freeifaddrs(ifa);
	return found;
}

static void drop_mdns(int fd, uint32_t ip4)
{
	if (!ip4) return;
	struct ip_mreq mreq;
	memset(&mreq, 0, sizeof mreq);
	inet_pton(AF_INET, MDNS_ADDR, &mreq.imr_multiaddr);
	mreq.imr_interface.s_addr = ip4;
	(void)setsockopt(fd, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq, sizeof mreq);
}

static int join_mdns(int fd, uint32_t ip4)
{
	if (!ip4) return -1;
	struct ip_mreq mreq;
	memset(&mreq, 0, sizeof mreq);
	inet_pton(AF_INET, MDNS_ADDR, &mreq.imr_multiaddr);
	mreq.imr_interface.s_addr = ip4;
	(void)setsockopt(fd, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq, sizeof mreq);
	struct in_addr ifa;
	ifa.s_addr = ip4;
	(void)setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &ifa, sizeof ifa);
	return setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof mreq);
}

static void send_pkt(int fd, const uint8_t *pkt, size_t len, const struct sockaddr_in *dst)
{
	if (!len) return;
	(void)sendto(fd, pkt, len, 0, (const struct sockaddr *)dst, sizeof *dst);
}

static int self_test(void)
{
	uint8_t q[128];
	memset(q, 0, sizeof q);
	wr16(q + 0, 0x1234);
	wr16(q + 4, 1);
	size_t p = write_host_local(q, sizeof q, 12, "PaperJet", 8);
	if (!p) return 1;
	wr16(q + p, 1); wr16(q + p + 2, 0x8001); p += 4;
	int uc = 0;
	uint16_t qt = 0, qc = 0;
	if (!query_matches(q, p, "paperjet.local", &uc, &qt, &qc) || !uc || qt != 1 || qc != 1) return 2;
	if (query_matches(q, p, "other.local", &uc, &qt, &qc)) return 3;

	/* ANY (255) query */
	wr16(q + p - 4, 255);
	wr16(q + p - 2, 255);
	if (!query_matches(q, p, "paperjet.local", &uc, &qt, &qc) || uc || qt != 255 || qc != 255) return 4;

	/* Compression pointer decode */
	uint8_t comp[64];
	memset(comp, 0, sizeof comp);
	size_t cp = write_host_local(comp, sizeof comp, 12, "paperjet", 8);
	comp[cp] = 0xC0; comp[cp + 1] = 12;
	char nm[64];
	int next = decode_name(comp, cp + 2, cp, nm, sizeof nm);
	if (next != (int)(cp + 2) || strcmp(nm, "paperjet.local") != 0) return 5;

	/* Pointer loop rejection */
	uint8_t loop[32];
	memset(loop, 0, sizeof loop);
	loop[12] = 0xC0; loop[13] = 12;
	if (decode_name(loop, 14, 12, nm, sizeof nm) >= 0) return 6;
	loop[12] = 0xC0; loop[13] = 14;
	loop[14] = 0xC0; loop[15] = 12;
	if (decode_name(loop, 16, 12, nm, sizeof nm) >= 0) return 7;

	/* Standard mDNS A response */
	uint8_t resp[160];
	uint32_t ip = htonl(0xC0A8012Au);
	size_t rl = build_a_response(resp, sizeof resp, 0, "paperjet", ip, MDNS_TTL);
	if (rl != 42 || rd16(resp + 4) != 0 || rd16(resp + 6) != 1) return 8;
	next = decode_name(resp, rl, 12, nm, sizeof nm);
	if (next < 0 || strcmp(nm, "paperjet.local") != 0) return 9;
	if (rd16(resp + next) != 1 || rd16(resp + next + 2) != 0x8001) return 10;
	if (memcmp(resp + next + 10, &ip, 4) != 0) return 11;

	/* RFC 6762 §6.7 legacy unicast response: echoes id, QDCOUNT=1, no cache-flush, TTL<=10 */
	rl = build_a_response_ex(resp, sizeof resp, 0x4321, "paperjet", ip, MDNS_TTL, 1, 255, 1);
	if (rl != 62 || rd16(resp + 0) != 0x4321 || rd16(resp + 4) != 1 || rd16(resp + 6) != 1) return 12;
	next = decode_name(resp, rl, 12, nm, sizeof nm);
	if (next < 0 || rd16(resp + next) != 255 || rd16(resp + next + 2) != 1) return 13;
	next = decode_name(resp, rl, (size_t)next + 4, nm, sizeof nm);
	if (next < 0 || strcmp(nm, "paperjet.local") != 0) return 14;
	if (rd16(resp + next) != 1 || rd16(resp + next + 2) != 0x0001) return 15;
	uint32_t ttl_got = ((uint32_t)resp[next + 4] << 24) | ((uint32_t)resp[next + 5] << 16) |
	                   ((uint32_t)resp[next + 6] << 8) | resp[next + 7];
	if (ttl_got != MDNS_LEGACY_TTL) return 16;

	/* Goodbye packet (TTL=0) */
	rl = build_a_response(resp, sizeof resp, 0, "paperjet", ip, 0);
	next = decode_name(resp, rl, 12, nm, sizeof nm);
	if (next < 0 || resp[next + 4] || resp[next + 5] || resp[next + 6] || resp[next + 7]) return 17;
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 2 && !strcmp(argv[1], "--self-test")) return self_test();

	char host[64] = "paperjet";
	const char *iface = "wlan0";
	if (argc >= 2 && argv[1][0]) {
		size_t n = 0;
		for (const char *s = argv[1]; *s && n + 1 < sizeof host; s++) {
			unsigned char c = (unsigned char)*s;
			if (isalnum(c) || c == '-') host[n++] = (char)tolower(c);
		}
		if (n) host[n] = 0;
	}
	if (argc >= 3 && argv[2][0]) iface = argv[2];

	char target[80];
	snprintf(target, sizeof target, "%s.local", host);

	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_sig;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);

	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0) return 1;
	int one = 1;
	(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
	(void)setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif
	unsigned char ttl = 255, loop = 0;
	(void)setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
	(void)setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop);

	struct sockaddr_in bind_addr;
	memset(&bind_addr, 0, sizeof bind_addr);
	bind_addr.sin_family = AF_INET;
	bind_addr.sin_port = htons(MDNS_PORT);
	bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(fd, (struct sockaddr *)&bind_addr, sizeof bind_addr) < 0) {
		close(fd);
		return 1;
	}

	struct sockaddr_in mcast_dst;
	memset(&mcast_dst, 0, sizeof mcast_dst);
	mcast_dst.sin_family = AF_INET;
	mcast_dst.sin_port = htons(MDNS_PORT);
	inet_pton(AF_INET, MDNS_ADDR, &mcast_dst.sin_addr);

	uint32_t cur_ip = get_ipv4(iface);
	uint8_t out[160];
	int announce_ticks = 0;
	if (cur_ip) {
		join_mdns(fd, cur_ip);
		size_t n = build_a_response(out, sizeof out, 0, host, cur_ip, MDNS_TTL);
		send_pkt(fd, out, n, &mcast_dst);
		announce_ticks = 1; /* follow-up announcement after ~1 s */
	}

	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	while (!g_stop) {
		int pr = poll(&pfd, 1, 1000);
		uint32_t ip = get_ipv4(iface);
		if (ip != cur_ip) {
			if (cur_ip) drop_mdns(fd, cur_ip);
			cur_ip = ip;
			if (cur_ip) {
				join_mdns(fd, cur_ip);
				announce_ticks = 1;
			} else {
				announce_ticks = 0;
			}
		}
		if (g_hup) {
			g_hup = 0;
			if (cur_ip) {
				join_mdns(fd, cur_ip);
				announce_ticks = 1;
			}
		}
		if (announce_ticks > 0 && cur_ip) {
			announce_ticks--;
			size_t n = build_a_response(out, sizeof out, 0, host, cur_ip, MDNS_TTL);
			send_pkt(fd, out, n, &mcast_dst);
		}
		if (pr <= 0 || !(pfd.revents & POLLIN)) continue;

		uint8_t pkt[1500];
		struct sockaddr_in src;
		socklen_t slen = sizeof src;
		ssize_t r = recvfrom(fd, pkt, sizeof pkt, 0, (struct sockaddr *)&src, &slen);
		if (r < 12 || !cur_ip) continue;

		int want_uc = 0;
		uint16_t qt = 0, qc = 0;
		if (!query_matches(pkt, (size_t)r, target, &want_uc, &qt, &qc)) continue;
		int legacy = ntohs(src.sin_port) != MDNS_PORT;
		uint16_t id = legacy ? rd16(pkt) : 0;
		size_t n = build_a_response_ex(out, sizeof out, id, host, cur_ip, MDNS_TTL, legacy, qt, qc);
		send_pkt(fd, out, n, (want_uc || legacy) ? &src : &mcast_dst);
	}

	if (cur_ip) {
		size_t n = build_a_response(out, sizeof out, 0, host, cur_ip, 0);
		send_pkt(fd, out, n, &mcast_dst);
		drop_mdns(fd, cur_ip);
	}
	close(fd);
	return 0;
}
