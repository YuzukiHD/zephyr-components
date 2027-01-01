/*
 * Layer2 packet handling for rwnx system
 * Copyright (C) RivieraWaves 2017-2019
 *
 * This software may be distributed under the terms of the BSD license.
 * See README for more details.
 */

#include "includes.h"

#include "common.h"
#include "l2_packet.h"
#include "eloop.h"
#include "net_al.h"
#include "mac_frame.h"

struct l2_packet_data {
	int l2_hdr; /* whether TX buffer already contain L2 (Ethernet) header */
	int sock;
	net_if_t *net_if;
	void (*rx_callback)(void *ctx, const u8 *src_addr,
			    const u8 *buf, size_t len);
	void *rx_callback_ctx;
#ifdef __ZEPHYR__
	uint8_t rx_buf[L2_PACKET_MAX_FRAME_LEN];
#endif
};

#ifdef __ZEPHYR__
#include "aic_zif.h"

static void l2_packet_drain_timeout(void *eloop_data, void *user_data);

static void l2_packet_dispatch_one(struct l2_packet_data *l2)
{
	const struct mac_eth_hdr *eth;
	const uint8_t *payload;
	size_t flen = 0;
	size_t payload_len;
	bool has_more = false;
	bool wake_armed = false;
	int rc;

	eloop_cancel_timeout(l2_packet_drain_timeout, l2, NULL);
	rc = net_l2_socket_dequeue(l2->sock, l2->rx_buf, sizeof(l2->rx_buf),
				   &flen, &has_more, &wake_armed);
	if (has_more && !wake_armed) {
		if (eloop_register_timeout(0, 0, l2_packet_drain_timeout, l2, NULL) < 0) {
			net_l2_socket_flush_if_unarmed(l2->sock);
		}
	}
	if (rc != 0 || flen < sizeof(*eth) || l2->rx_callback == NULL) {
		return;
	}

	eth = (const struct mac_eth_hdr *)l2->rx_buf;
	if (l2->l2_hdr) {
		payload = l2->rx_buf;
		payload_len = flen;
	} else {
		payload = l2->rx_buf + sizeof(*eth);
		payload_len = flen - sizeof(*eth);
	}
	l2->rx_callback(l2->rx_callback_ctx, (const u8 *)&eth->sa,
			payload, payload_len);
}

static void l2_packet_drain_timeout(void *eloop_data, void *user_data)
{
	(void)user_data;
	l2_packet_dispatch_one((struct l2_packet_data *)eloop_data);
}

static void l2_packet_receive(int sock, void *eloop_ctx, void *sock_ctx)
{
	struct l2_packet_data *l2 = eloop_ctx;
	uint8_t drain[16];
	ssize_t n = -1;
	int saved_errno = 0;
	int i;

	(void)sock_ctx;
	if (!aicz_l2_io_enter()) {
		eloop_unregister_read_sock(sock);
		eloop_cancel_timeout(l2_packet_drain_timeout, l2, NULL);
		return;
	}
	for (i = 0; i < 8; i++) {
		n = recv(sock, drain, sizeof(drain), MSG_DONTWAIT);
		if (n <= 0) {
			saved_errno = (n < 0) ? errno : 0;
			break;
		}
	}
	aicz_l2_io_exit();
	if (n == 0 || (n < 0 && saved_errno != EAGAIN &&
		       saved_errno != EWOULDBLOCK && saved_errno != EINTR)) {
		eloop_unregister_read_sock(sock);
		eloop_cancel_timeout(l2_packet_drain_timeout, l2, NULL);
		net_l2_socket_mark_dead(sock);
		return;
	}
	l2_packet_dispatch_one(l2);
}
#else
static void l2_packet_receive(int sock, void *eloop_ctx, void *sock_ctx)
{
	struct l2_packet_data *l2 = eloop_ctx;
	struct mac_eth_hdr *eth;
	uint8_t buf[500];
	uint8_t *payload;
	int len;

	len = recv(sock, buf, sizeof(buf), 0);
	if (len < (signed)sizeof(*eth)) {
		return;
	}

	eth = (struct mac_eth_hdr *)buf;
	payload = &buf[sizeof(*eth)];
	len -= sizeof(*eth);

    // aic_dbg("#L2 rx %d\r\n", rtos_now(0));
	// l2->rx_callback(l2->rx_callback_ctx, (u8 *)(&eth->sa),
	// 		payload, len);
    // aic_dbg("!!L2 rx %d\r\n", rtos_now(0));
}
#endif

struct l2_packet_data * l2_packet_init(
	const char *ifname, const u8 *own_addr, unsigned short protocol,
	void (*rx_callback)(void *ctx, const u8 *src_addr,
			    const u8 *buf, size_t len),
	void *rx_callback_ctx, int l2_hdr)
{
	struct l2_packet_data *l2;

	l2 = os_zalloc(sizeof(struct l2_packet_data));
	if (l2 == NULL)
		return NULL;

	l2->rx_callback = rx_callback;
	l2->rx_callback_ctx = rx_callback_ctx;
	l2->l2_hdr = l2_hdr;

	l2->net_if = net_if_find_from_name(ifname);
	if (!l2->net_if)
		goto err;

	l2->sock = net_l2_socket_create(l2->net_if, protocol);
	if (l2->sock < 0)
		goto err;

#ifdef __ZEPHYR__
	if (eloop_register_read_sock(l2->sock, l2_packet_receive, l2, NULL) < 0) {
		net_l2_socket_delete(l2->sock);
		goto err;
	}
#else
	eloop_register_read_sock(l2->sock, l2_packet_receive, l2, NULL);
#endif
	return l2;

err:
	os_free(l2);
	return NULL;
}

struct l2_packet_data * l2_packet_init_bridge(
	const char *br_ifname, const char *ifname, const u8 *own_addr,
	unsigned short protocol,
	void (*rx_callback)(void *ctx, const u8 *src_addr,
			    const u8 *buf, size_t len),
	void *rx_callback_ctx, int l2_hdr)
{
	return l2_packet_init(br_ifname, own_addr, protocol, rx_callback,
			      rx_callback_ctx, l2_hdr);
}

void l2_packet_deinit(struct l2_packet_data *l2)
{
	if (l2 == NULL)
		return;

#ifdef __ZEPHYR__
	eloop_cancel_timeout(l2_packet_drain_timeout, l2, NULL);
	if (l2->sock >= 0) {
		eloop_unregister_read_sock(l2->sock);
		net_l2_socket_delete(l2->sock);
	}
#else
	net_l2_socket_delete(l2->sock);
#endif
	os_free(l2);
}

int l2_packet_get_own_addr(struct l2_packet_data *l2, u8 *addr)
{
	os_memcpy(addr, net_if_get_mac_addr(l2->net_if), ETH_ALEN);
	return 0;
}

int l2_packet_send(struct l2_packet_data *l2, const u8 *dst_addr, u16 proto,
		   const u8 *buf, size_t len)
{
	if (l2 == NULL)
		return -1;

	if (l2->l2_hdr)
		dst_addr = NULL;

	if (dst_addr) {
		aic_dbg("!!! l2_packet_send dst=%02x:%02x:%02x:%02x:%02x:%02x proto=%04x len=%d\r\n",
			dst_addr[0], dst_addr[1], dst_addr[2], dst_addr[3], dst_addr[4], dst_addr[5], proto, len);
	} else {
		aic_dbg("!!! l2_packet_send (l2_hdr mode) proto=%04x len=%d\r\n",
			proto, len);
	}
	net_l2_send(l2->net_if, buf, len, proto, dst_addr, NULL);

	return 0;
}

int l2_packet_get_ip_addr(struct l2_packet_data *l2, char *buf, size_t len)
{
	/* TODO: get interface IP address (This function is not essential) */
	return -1;
}

void l2_packet_notify_auth_start(struct l2_packet_data *l2)
{
	/* This function can be left empty */
}

int l2_packet_set_packet_filter(struct l2_packet_data *l2,
				enum l2_packet_filter_type type)
{
	/* Only needed for advanced AP features */
	return -1;
}
