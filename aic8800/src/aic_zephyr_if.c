/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 *
 * Zephyr network interface of the AIC8800 station: an Ethernet L2 interface with the
 * WiFi management API (scan, connect, disconnect, status). The frames are handed to
 * and taken from the driver in net_al.c; the WiFi core is started on first use.
 */

#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/dhcpv4.h>
#ifdef CONFIG_NET_DHCPV4_SERVER
#include <zephyr/net/dhcpv4_server.h>
#endif
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/sys/printk.h>

#include "aic_pbuf.h"
#include "aic_zif.h"

void aic_mem_stats(size_t *used, size_t *peak);

#define CONNECT_STACK_SIZE	6144
#define CONNECT_PRIORITY	10
/* the join is reported once the keys are in place; a join that does not complete in this time failed */
#define JOIN_TIMEOUT_MS		20000

struct aicz_data {
	struct net_if *iface;
	struct k_work_q connect_q;
	struct k_work connect_work;
	struct k_sem joined;
	struct k_mutex lock;
	uint8_t ssid[33];
	uint8_t ssid_len;
	uint8_t psk[65];
	uint8_t psk_len;
	uint8_t channel;
	bool connecting;
	bool connected;
	scan_result_cb_t scan_cb;
};

static struct aicz_data aicz;
static K_THREAD_STACK_DEFINE(connect_stack, CONNECT_STACK_SIZE);
static K_SEM_DEFINE(l2_filter_sem, 1, 1);
static K_SEM_DEFINE(drv_ev_sem, 1, 1);
static struct k_spinlock l2_io_lock;
static bool l2_io_stopping;
static int l2_io_inflight;

/* ---- seam to the driver ---- */

void aicz_l2_lock(void)
{
	k_sem_take(&l2_filter_sem, K_FOREVER);
}

void aicz_l2_unlock(void)
{
	k_sem_give(&l2_filter_sem);
}

void aicz_drv_ev_lock(void)
{
	k_sem_take(&drv_ev_sem, K_FOREVER);
}

void aicz_drv_ev_unlock(void)
{
	k_sem_give(&drv_ev_sem);
}

bool aicz_l2_io_enter(void)
{
	k_spinlock_key_t key = k_spin_lock(&l2_io_lock);

	if (l2_io_stopping) {
		k_spin_unlock(&l2_io_lock, key);
		return false;
	}
	l2_io_inflight++;
	k_spin_unlock(&l2_io_lock, key);
	return true;
}

void aicz_l2_io_exit(void)
{
	k_spinlock_key_t key = k_spin_lock(&l2_io_lock);

	if (l2_io_inflight > 0) {
		l2_io_inflight--;
	}
	k_spin_unlock(&l2_io_lock, key);
}

bool aicz_l2_quiesce(int timeout_ms)
{
	int waited_ms = 0;
	int inflight;
	k_spinlock_key_t key;

	key = k_spin_lock(&l2_io_lock);
	l2_io_stopping = true;
	inflight = l2_io_inflight;
	k_spin_unlock(&l2_io_lock, key);

	while (inflight > 0 && waited_ms < timeout_ms) {
		k_msleep(5);
		waited_ms += 5;
		key = k_spin_lock(&l2_io_lock);
		inflight = l2_io_inflight;
		k_spin_unlock(&l2_io_lock, key);
	}

	return (inflight == 0);
}

struct aicz_l2_wake {
	struct k_poll_signal read_sig;
	struct k_spinlock lock;
	int fd;
	bool in_use;
	bool pending;
	uint8_t mux_slots;
};

static struct aicz_l2_wake l2_wakes[AICZ_WAKE_MAX_SLOTS];
static struct k_spinlock l2_wake_alloc_lock;
static struct k_poll_signal l2_wake_any_sig = K_POLL_SIGNAL_INITIALIZER(l2_wake_any_sig);

/* After I/O quiesces, the published descriptors are stable. Never take
 * an fdtable mutex while holding the allocation spinlock.
 */
static size_t aicz_wake_snapshot(int *fds)
{
	k_spinlock_key_t key = k_spin_lock(&l2_wake_alloc_lock);
	size_t n = 0;

	for (size_t i = 0; i < ARRAY_SIZE(l2_wakes); i++) {
		if (l2_wakes[i].in_use && l2_wakes[i].fd >= 0) {
			fds[n++] = l2_wakes[i].fd;
		}
	}
	k_spin_unlock(&l2_wake_alloc_lock, key);
	return n;
}

int aicz_wake_quiesce_locks(int timeout_ms, void **locks_out, size_t *locked_count)
{
	int fds[AICZ_WAKE_MAX_SLOTS];
	size_t count = aicz_wake_snapshot(fds);
	int64_t deadline = k_uptime_get() + timeout_ms;

	*locked_count = 0;
	for (size_t i = 0; i < count; i++) {
		const struct fd_op_vtable *vtable;
		struct k_mutex *lock;
		int64_t rem = deadline - k_uptime_get();

		if (!zvfs_get_fd_obj_and_vtable(fds[i], &vtable, &lock) ||
		    k_mutex_lock(lock, K_MSEC(MAX(rem, 0))) != 0) {
			aicz_l2_fd_locks_release(locks_out, i);
			return -ETIMEDOUT;
		}
		locks_out[i] = lock;
	}
	*locked_count = count;
	return 0;
}

void aicz_wake_close_all(void)
{
	int fds[AICZ_WAKE_MAX_SLOTS];
	size_t count = aicz_wake_snapshot(fds);

	for (size_t i = 0; i < count; i++) {
		zsock_close(fds[i]);
	}
	k_spinlock_key_t key = k_spin_lock(&l2_wake_alloc_lock);

	k_poll_signal_init(&l2_wake_any_sig);
	k_spin_unlock(&l2_wake_alloc_lock, key);
}

void aicz_l2_fd_locks_release(void **locks, size_t count)
{
	if (locks == NULL) {
		return;
	}
	while (count > 0U) {
		count--;
		if (locks[count] != NULL) {
			k_mutex_unlock((struct k_mutex *)locks[count]);
			locks[count] = NULL;
		}
	}
}

void aicz_l2_reset(void)
{
	k_spinlock_key_t key = k_spin_lock(&l2_io_lock);

	l2_io_stopping = false;
	l2_io_inflight = 0;
	k_spin_unlock(&l2_io_lock, key);
	k_sem_reset(&l2_filter_sem);
	k_sem_give(&l2_filter_sem);
	k_sem_reset(&drv_ev_sem);
	k_sem_give(&drv_ev_sem);
	key = k_spin_lock(&l2_wake_alloc_lock);
	k_poll_signal_init(&l2_wake_any_sig);
	k_spin_unlock(&l2_wake_alloc_lock, key);
}

/* Only eloop reads these descriptors. The allocation lock serializes
 * membership changes, publishing pending data and arming the shared signal.
 */
bool aicz_wake_select_prepare(int nfds, const uint32_t *rd_bits, const uint32_t *wr_bits,
			      const uint32_t *ex_bits, int max_fds, int *rep_fd_out,
			      uint8_t *slots_mask_out, int fds_out[AICZ_WAKE_MAX_SLOTS],
			      size_t *cnt_out)
{
	k_spinlock_key_t key = k_spin_lock(&l2_wake_alloc_lock);
	struct aicz_l2_wake *rep = NULL;
	uint8_t mask = 0;
	size_t n = 0;

	for (size_t i = 0; i < ARRAY_SIZE(l2_wakes); i++) {
		struct aicz_l2_wake *w = &l2_wakes[i];
		int fd = w->fd;

		if (!w->in_use || fd < 0 || fd >= nfds || fd >= max_fds ||
		    !(rd_bits[fd / 32] & BIT(fd % 32))) {
			continue;
		}
		if ((wr_bits && (wr_bits[fd / 32] & BIT(fd % 32))) ||
		    (ex_bits && (ex_bits[fd / 32] & BIT(fd % 32)))) {
			k_spin_unlock(&l2_wake_alloc_lock, key);
			return false;
		}
		if (!rep) {
			rep = w;
		}
		mask |= BIT(i);
		fds_out[n++] = fd;
	}
	if (n < 2 || rep->mux_slots) {
		k_spin_unlock(&l2_wake_alloc_lock, key);
		return false;
	}
	rep->mux_slots = mask;
	*rep_fd_out = rep->fd;
	*slots_mask_out = mask;
	*cnt_out = n;
	k_spin_unlock(&l2_wake_alloc_lock, key);
	return true;
}

void aicz_wake_select_finish(int rep_fd, uint8_t slots_mask,
			     const int fds_in[AICZ_WAKE_MAX_SLOTS], size_t cnt_in,
			     int ready_fds_out[AICZ_WAKE_MAX_SLOTS], size_t *ready_cnt_out)
{
	k_spinlock_key_t key = k_spin_lock(&l2_wake_alloc_lock);
	size_t n = 0;

	*ready_cnt_out = 0;
	for (size_t i = 0; i < ARRAY_SIZE(l2_wakes) && n < cnt_in; i++) {
		struct aicz_l2_wake *w = &l2_wakes[i];

		if (!(slots_mask & BIT(i))) {
			continue;
		}
		k_spinlock_key_t wkey = k_spin_lock(&w->lock);

		if (w->fd == rep_fd) {
			w->mux_slots = 0;
		}
		if (w->in_use && w->fd == fds_in[n] && w->pending) {
			ready_fds_out[(*ready_cnt_out)++] = w->fd;
		}
		k_spin_unlock(&w->lock, wkey);
		n++;
	}
	k_spin_unlock(&l2_wake_alloc_lock, key);
}

static ssize_t aicz_l2_wake_read(void *obj, void *buf, size_t max_len)
{
	struct aicz_l2_wake *w = (struct aicz_l2_wake *)obj;
	k_spinlock_key_t key;

	if (w == NULL || (max_len > 0U && buf == NULL)) {
		errno = EINVAL;
		return -1;
	}

	key = k_spin_lock(&w->lock);
	if (!w->in_use) {
		k_spin_unlock(&w->lock, key);
		errno = EBADF;
		return -1;
	}
	if (max_len == 0U) {
		k_spin_unlock(&w->lock, key);
		return 0;
	}
	if (!w->pending) {
		k_spin_unlock(&w->lock, key);
		errno = EAGAIN;
		return -1;
	}
	w->pending = false;
	k_poll_signal_reset(&w->read_sig);
	k_spin_unlock(&w->lock, key);

	*((uint8_t *)buf) = 1U;
	return 1;
}

static ssize_t aicz_l2_wake_write(void *obj, const void *buf, size_t len)
{
	struct aicz_l2_wake *w = (struct aicz_l2_wake *)obj;
	k_spinlock_key_t key;

	if (w == NULL || (len > 0U && buf == NULL)) {
		errno = EINVAL;
		return -1;
	}

	key = k_spin_lock(&l2_wake_alloc_lock);
	k_spinlock_key_t wkey = k_spin_lock(&w->lock);

	if (!w->in_use) {
		k_spin_unlock(&w->lock, wkey);
		k_spin_unlock(&l2_wake_alloc_lock, key);
		errno = EBADF;
		return -1;
	}
	if (len > 0U) {
		w->pending = true;
		(void)k_poll_signal_raise(&w->read_sig, 0);
		(void)k_poll_signal_raise(&l2_wake_any_sig, 0);
	}
	k_spin_unlock(&w->lock, wkey);
	k_spin_unlock(&l2_wake_alloc_lock, key);

	return (ssize_t)len;
}

static ssize_t aicz_l2_wake_sendto(void *obj, const void *buf, size_t len, int flags,
				   const struct net_sockaddr *dest_addr, net_socklen_t addrlen)
{
	ARG_UNUSED(flags);
	ARG_UNUSED(dest_addr);
	ARG_UNUSED(addrlen);

	return aicz_l2_wake_write(obj, buf, len);
}

static ssize_t aicz_l2_wake_recvfrom(void *obj, void *buf, size_t max_len, int flags,
				     struct net_sockaddr *src_addr, net_socklen_t *addrlen)
{
	ARG_UNUSED(flags);
	ARG_UNUSED(src_addr);

	if (addrlen != NULL) {
		*addrlen = 0;
	}

	return aicz_l2_wake_read(obj, buf, max_len);
}

static int aicz_l2_wake_close2(void *obj, int fd)
{
	struct aicz_l2_wake *w = (struct aicz_l2_wake *)obj;
	k_spinlock_key_t key;

	ARG_UNUSED(fd);
	if (w == NULL) {
		errno = EBADF;
		return -1;
	}

	key = k_spin_lock(&l2_wake_alloc_lock);
	{
		k_spinlock_key_t wkey = k_spin_lock(&w->lock);

		w->in_use = false;
		w->pending = false;
		w->fd = -1;
		w->mux_slots = 0;
		/* Re-initialize the signal dlist without raising so forced shutdown
		 * after rtos_al_shutdown() aborts eloop mid-k_poll() never touches
		 * any aborted stack k_poll_event and leaves the slot clean for reuse. */
		k_poll_signal_init(&w->read_sig);
		k_spin_unlock(&w->lock, wkey);
	}
	k_spin_unlock(&l2_wake_alloc_lock, key);

	return 0;
}

static int aicz_l2_wake_ioctl(void *obj, unsigned int request, va_list args)
{
	struct aicz_l2_wake *w = obj;
	struct zsock_pollfd *pfd;
	struct k_poll_event **pev;
	k_spinlock_key_t key, wkey;
	bool active, pending;
	uint8_t mask;
	int ret = 0;

	if (request != ZFD_IOCTL_POLL_PREPARE && request != ZFD_IOCTL_POLL_UPDATE) {
		errno = EOPNOTSUPP;
		return -1;
	}
	pfd = va_arg(args, struct zsock_pollfd *);
	pev = va_arg(args, struct k_poll_event **);
	key = k_spin_lock(&l2_wake_alloc_lock);
	wkey = k_spin_lock(&w->lock);
	active = w->in_use;
	pending = w->pending;
	mask = w->mux_slots;
	k_spin_unlock(&w->lock, wkey);

	if (!active && request == ZFD_IOCTL_POLL_PREPARE) {
		ret = -EBADF;
		goto out;
	}
	if (!(pfd->events & ZSOCK_POLLIN)) {
		goto out;
	}
	if (request == ZFD_IOCTL_POLL_PREPARE) {
		struct k_poll_event *pev_end = va_arg(args, struct k_poll_event *);

		if (*pev == pev_end) {
			ret = -ENOMEM;
			goto out;
		}
	}

	for (size_t i = 0; mask && i < ARRAY_SIZE(l2_wakes); i++) {
		struct aicz_l2_wake *other = &l2_wakes[i];

		if (other == w || !(mask & BIT(i))) {
			continue;
		}
		wkey = k_spin_lock(&other->lock);
		active &= other->in_use;
		pending |= other->pending;
		k_spin_unlock(&other->lock, wkey);
	}

	if (request == ZFD_IOCTL_POLL_PREPARE) {
		if (!active) {
			ret = -EBADF;
			goto out;
		}
		if (mask && !pending) {
			k_poll_signal_reset(&l2_wake_any_sig);
		}
		(*pev)->obj = mask ? &l2_wake_any_sig : &w->read_sig;
		(*pev)->type = K_POLL_TYPE_SIGNAL;
		(*pev)->mode = K_POLL_MODE_NOTIFY_ONLY;
		(*pev)->state = K_POLL_STATE_NOT_READY;
		ret = mask && pending ? -EALREADY : 0;
	} else if (!active) {
		pfd->revents |= ZSOCK_POLLNVAL;
	} else if (pending) {
		pfd->revents |= ZSOCK_POLLIN;
	} else if (mask && (*pev)->state != K_POLL_STATE_NOT_READY) {
		/* A descriptor outside this select set raised the shared signal. */
		k_poll_signal_reset(&l2_wake_any_sig);
		(*pev)->state = K_POLL_STATE_NOT_READY;
		ret = -EAGAIN;
	}
	(*pev)++;
out:
	k_spin_unlock(&l2_wake_alloc_lock, key);
	return ret;
}

static const struct socket_op_vtable aicz_l2_wake_vtable = {
	.fd_vtable = {
		.read = aicz_l2_wake_read,
		.write = aicz_l2_wake_write,
		.close2 = aicz_l2_wake_close2,
		.ioctl = aicz_l2_wake_ioctl,
	},
	.sendto = aicz_l2_wake_sendto,
	.recvfrom = aicz_l2_wake_recvfrom,
};

int aicz_l2_wake_fd_open(void)
{
	struct aicz_l2_wake *w = NULL;
	k_spinlock_key_t key;
	int fd;

	key = k_spin_lock(&l2_wake_alloc_lock);
	for (size_t i = 0; i < AICZ_WAKE_MAX_SLOTS; i++) {
		if (!l2_wakes[i].in_use) {
			k_spinlock_key_t wkey = k_spin_lock(&l2_wakes[i].lock);

			l2_wakes[i].in_use = true;
			l2_wakes[i].pending = false;
			l2_wakes[i].fd = -1;
			l2_wakes[i].mux_slots = 0;
			k_poll_signal_init(&l2_wakes[i].read_sig);
			k_spin_unlock(&l2_wakes[i].lock, wkey);
			w = &l2_wakes[i];
			break;
		}
	}
	k_spin_unlock(&l2_wake_alloc_lock, key);

	if (w == NULL) {
		errno = ENOMEM;
		return -1;
	}

	fd = zvfs_reserve_fd();
	if (fd < 0) {
		key = k_spin_lock(&l2_wake_alloc_lock);
		{
			k_spinlock_key_t wkey = k_spin_lock(&w->lock);

			w->in_use = false;
			w->pending = false;
			w->fd = -1;
			k_spin_unlock(&w->lock, wkey);
		}
		k_spin_unlock(&l2_wake_alloc_lock, key);
		return -1;
	}

	key = k_spin_lock(&l2_wake_alloc_lock);
	k_spinlock_key_t wkey = k_spin_lock(&w->lock);

	w->fd = fd;
	k_spin_unlock(&w->lock, wkey);
	k_spin_unlock(&l2_wake_alloc_lock, key);
	zvfs_finalize_typed_fd(fd, w, &aicz_l2_wake_vtable.fd_vtable, ZVFS_MODE_IFSOCK);
	return fd;
}

void *aicz_zif(void)
{
	return aicz.iface;
}

int aicz_zif_set_mac(void *zif, const uint8_t *mac)
{
	return net_if_set_link_addr(zif, (uint8_t *)mac, 6, NET_LINK_ETHERNET);
}

void aicz_zif_carrier(void *zif, bool on)
{
	if (on) {
		net_eth_carrier_on(zif);
	} else {
		net_eth_carrier_off(zif);
	}
}

int aicz_zif_rx(void *zif, const void *data, size_t len)
{
	struct net_pkt *pkt;

	pkt = net_pkt_rx_alloc_with_buffer(zif, len, AF_UNSPEC, 0, K_NO_WAIT);
	if (pkt == NULL) {
		return -ENOMEM;
	}
	if (net_pkt_write(pkt, data, len) != 0) {
		net_pkt_unref(pkt);
		return -EIO;
	}
	if (net_recv_data(zif, pkt) < 0) {
		net_pkt_unref(pkt);
		return -EIO;
	}

	return 0;
}

void aicz_zif_set_default(void *zif)
{
	net_if_set_default(zif);
}

int aicz_zif_dhcp_start(void *zif)
{
#if defined(CONFIG_NET_DHCPV4)
	net_dhcpv4_start(zif);
	return 0;
#else
	return -ENOTSUP;
#endif
}

void aicz_zif_dhcp_stop(void *zif)
{
#if defined(CONFIG_NET_DHCPV4)
	net_dhcpv4_stop(zif);
#endif
}

int aicz_zif_ip_assigned(void *zif)
{
	return net_if_ipv4_get_global_addr(zif, NET_ADDR_PREFERRED) != NULL ? 0 : -1;
}

int aicz_zif_ip_get(void *zif, uint32_t *ip, uint32_t *mask, uint32_t *gw)
{
	struct in_addr *addr = net_if_ipv4_get_global_addr(zif, NET_ADDR_PREFERRED);

	if (addr == NULL) {
		return -1;
	}
	if (ip != NULL) {
		*ip = addr->s_addr;
	}
	if (mask != NULL) {
		*mask = net_if_ipv4_get_netmask_by_addr(zif, addr).s_addr;
	}
	if (gw != NULL) {
		*gw = net_if_ipv4_get_gw(zif).s_addr;
	}

	return 0;
}

int aicz_zif_ip_set(void *zif, uint32_t ip, uint32_t mask, uint32_t gw)
{
	struct in_addr addr = {.s_addr = ip};
	struct in_addr nm = {.s_addr = mask};
	struct in_addr gateway = {.s_addr = gw};
	struct in_addr *old = net_if_ipv4_get_global_addr(zif, NET_ADDR_PREFERRED);

	/* one address per interface: setting one replaces the other */
	if (old != NULL) {
		struct in_addr o = *old;

		net_if_ipv4_addr_rm(zif, &o);
	}
	if (ip == 0) {
		return 0;
	}
	if (net_if_ipv4_addr_add(zif, &addr, NET_ADDR_MANUAL, 0) == NULL) {
		return -ENOMEM;
	}
	if (mask != 0) {
		net_if_ipv4_set_netmask_by_addr(zif, &addr, &nm);
	}
	if (gw != 0) {
		net_if_ipv4_set_gw(zif, &gateway);
	}

	return 0;
}

void aicz_link_event(enum aicz_link_event ev)
{
	struct aicz_data *d = &aicz;

	if (d->iface == NULL) {
		return;
	}
	switch (ev) {
	case AICZ_LINK_CONNECTED:
		d->connected = true;
		k_sem_give(&d->joined);
		/* DHCP does nothing on an interface that is not up and running */
		net_if_up(d->iface);
		net_eth_carrier_on(d->iface);
		wifi_mgmt_raise_connect_result_event(d->iface, WIFI_STATUS_CONN_SUCCESS);
		aicz_zif_dhcp_start(d->iface);
		{
			size_t used, peak;

			aic_mem_stats(&used, &peak);
			printk("memory pool: %u KiB used, at most %u KiB of %u KiB\n",
			       (unsigned int)(used / 1024), (unsigned int)(peak / 1024),
			       (unsigned int)CONFIG_AIC8800_MEM_POOL_KB);
		}
		break;
	case AICZ_LINK_DISCONNECTED:
		if (d->connected) {
			d->connected = false;
			aicz_zif_dhcp_stop(d->iface);
			wifi_mgmt_raise_disconnect_result_event(d->iface, 0);
		}
		break;
	}
}

/* the interface after the driver was stopped: no carrier, no address lease, nothing connecting */
void aicz_zif_down(void)
{
	struct aicz_data *d = &aicz;

	if (d->iface == NULL) {
		return;
	}
#ifdef CONFIG_NET_DHCPV4_SERVER
	net_dhcpv4_server_stop(d->iface);
#endif
	if (d->connected) {
		aicz_zif_dhcp_stop(d->iface);
	}
	d->connected = false;
	d->connecting = false;
	aicz_zif_ip_set(d->iface, 0, 0, 0);
	net_eth_carrier_off(d->iface);
}

/* ---- Ethernet side ---- */

static int aicz_send(const struct device *dev, struct net_pkt *pkt)
{
	size_t len = net_pkt_get_len(pkt);
	struct pbuf *p;

	p = pbuf_alloc(PBUF_RAW, len, PBUF_RAM);
	if (p == NULL) {
		return -ENOMEM;
	}
	net_pkt_cursor_init(pkt);
	if (net_pkt_read(pkt, p->payload, len) != 0) {
		pbuf_free(p);
		return -EIO;
	}

	return aicz_net_tx(p) == 0 ? 0 : -EIO;
}

static enum ethernet_hw_caps aicz_caps(const struct device *dev, struct net_if *iface)
{
	return 0;
}

static void aicz_iface_init(struct net_if *iface)
{
	/* a locally administered address until the chip has told its own one */
	static const uint8_t mac[6] = {0x02, 0x00, 0x00, 0xa1, 0xc8, 0x00};

	aicz.iface = iface;
	net_if_set_link_addr(iface, (uint8_t *)mac, sizeof(mac), NET_LINK_ETHERNET);
	ethernet_init(iface);
	/* the Ethernet layer tells a WiFi interface from a wired one by this type */
	((struct ethernet_context *)net_if_l2_data(iface))->eth_if_type = L2_ETH_IF_TYPE_WIFI;
	/* no carrier until the station has joined a network */
	net_if_carrier_off(iface);
}

/* ---- WiFi management ---- */

static void scan_one(const struct aicz_scan_ap *ap, void *arg)
{
	struct aicz_data *d = arg;
	struct wifi_scan_result res = {0};

	res.ssid_length = ap->ssid_len;
	memcpy(res.ssid, ap->ssid, ap->ssid_len);
	res.band = ap->band ? WIFI_FREQ_BAND_5_GHZ : WIFI_FREQ_BAND_2_4_GHZ;
	res.channel = ap->channel;
	res.rssi = ap->rssi;
	memcpy(res.mac, ap->bssid, 6);
	res.mac_length = 6;
	switch (ap->security) {
	case 0:
		res.security = WIFI_SECURITY_TYPE_NONE;
		break;
	case 1:
		res.security = WIFI_SECURITY_TYPE_WPA_PSK;
		break;
	case 2:
		res.security = WIFI_SECURITY_TYPE_PSK;
		break;
	case 3:
		res.security = WIFI_SECURITY_TYPE_SAE;
		break;
	default:
		res.security = WIFI_SECURITY_TYPE_UNKNOWN;
		break;
	}
	d->scan_cb(d->iface, 0, &res);
}

static int aicz_scan(const struct device *dev, struct net_if *iface,
		     struct wifi_scan_params *params, scan_result_cb_t cb)
{
	struct aicz_data *d = &aicz;
	int ret;

	ARG_UNUSED(dev);
	ARG_UNUSED(iface);
	ARG_UNUSED(params);

	if (cb == NULL) {
		return -EINVAL;
	}
	if (k_mutex_lock(&d->lock, K_NO_WAIT) != 0) {
		return -EBUSY;
	}
	/* Reject nested scan calls on the same thread (k_mutex is reentrant). */
	if (d->scan_cb != NULL) {
		k_mutex_unlock(&d->lock);
		return -EBUSY;
	}
	d->scan_cb = cb;
	ret = aicz_wifi_scan(scan_one, d);
	if (ret == 0) {
		/* the end of the list */
		cb(d->iface, 0, NULL);
	}
	d->scan_cb = NULL;
	k_mutex_unlock(&d->lock);

	return ret == 0 ? 0 : -EIO;
}

/* the join waits for the connection, so it runs in a thread of its own */
static void connect_work_fn(struct k_work *work)
{
	struct aicz_data *d = CONTAINER_OF(work, struct aicz_data, connect_work);
	int ret;

	k_sem_reset(&d->joined);
	ret = aicz_wifi_connect(d->ssid, d->ssid_len, d->psk_len ? d->psk : NULL, d->psk_len,
				d->channel);
	if (ret == 0 && k_sem_take(&d->joined, K_MSEC(JOIN_TIMEOUT_MS)) == 0) {
		d->connecting = false;
		return;
	}
	d->connecting = false;
	wifi_mgmt_raise_connect_result_event(d->iface, ret == 0 ? WIFI_STATUS_CONN_TIMEOUT :
							       WIFI_STATUS_CONN_FAIL);
}

static int aicz_connect(const struct device *dev, struct net_if *iface,
			struct wifi_connect_req_params *params)
{
	struct aicz_data *d = &aicz;

	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	if (params == NULL || params->ssid == NULL ||
	    params->ssid_length == 0 || params->ssid_length > 32) {
		return -EINVAL;
	}
	switch (params->security) {
	case WIFI_SECURITY_TYPE_NONE:
		break;
	case WIFI_SECURITY_TYPE_PSK:
		if (params->psk == NULL || params->psk_length < 8 || params->psk_length > 64) {
			return -EINVAL;
		}
		break;
	default:
		return -ENOTSUP;
	}
	if (d->connecting) {
		return -EBUSY;
	}

	memcpy(d->ssid, params->ssid, params->ssid_length);
	d->ssid_len = params->ssid_length;
	d->psk_len = params->security == WIFI_SECURITY_TYPE_NONE ? 0 : params->psk_length;
	if (d->psk_len > 0) {
		memcpy(d->psk, params->psk, d->psk_len);
	}
	d->channel = params->channel == WIFI_CHANNEL_ANY ? 0 : params->channel;
	d->connecting = true;
	k_work_submit_to_queue(&d->connect_q, &d->connect_work);

	return 0;
}

static int aicz_disconnect(const struct device *dev, struct net_if *iface)
{
	struct aicz_data *d = &aicz;
	int ret = aicz_wifi_disconnect();

	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	if (d->connected) {
		d->connected = false;
		aicz_zif_dhcp_stop(d->iface);
		wifi_mgmt_raise_disconnect_result_event(d->iface, 0);
	}

	return ret == 0 ? 0 : -EIO;
}

static int aicz_iface_status(const struct device *dev, struct net_if *iface,
			     struct wifi_iface_status *status)
{
	struct aicz_sta_info info;

	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	if (status == NULL) {
		return -EINVAL;
	}

	memset(status, 0, sizeof(*status));
	aicz_wifi_sta_info(&info);
	status->iface_mode = WIFI_MODE_INFRA;
	status->link_mode = WIFI_LINK_MODE_UNKNOWN;
	status->security = WIFI_SECURITY_TYPE_UNKNOWN;
	if (!info.connected) {
		status->state = aicz.connecting ? WIFI_STATE_ASSOCIATING : WIFI_STATE_DISCONNECTED;
		return 0;
	}
	status->state = WIFI_STATE_COMPLETED;
	status->ssid_len = info.ssid_len;
	memcpy(status->ssid, info.ssid, info.ssid_len);
	memcpy(status->bssid, info.bssid, 6);
	status->band = info.band ? WIFI_FREQ_BAND_5_GHZ : WIFI_FREQ_BAND_2_4_GHZ;
	status->channel = info.channel;
	status->rssi = info.rssi;

	return 0;
}

static const struct wifi_mgmt_ops aicz_mgmt = {
	.scan = aicz_scan,
	.connect = aicz_connect,
	.disconnect = aicz_disconnect,
	.iface_status = aicz_iface_status,
};

static const struct net_wifi_mgmt_offload aicz_api = {
	.wifi_iface.iface_api.init = aicz_iface_init,
	.wifi_iface.send = aicz_send,
	.wifi_iface.get_capabilities = aicz_caps,
	.wifi_mgmt_api = &aicz_mgmt,
};

static int aicz_init(const struct device *dev)
{
	static const struct k_work_queue_config cfg = {
		.name = "aic_connect",
	};
	struct aicz_data *d = &aicz;

	ARG_UNUSED(dev);

	k_mutex_init(&d->lock);
	k_sem_init(&d->joined, 0, 1);
	k_work_init(&d->connect_work, connect_work_fn);
	k_work_queue_init(&d->connect_q);
	k_work_queue_start(&d->connect_q, connect_stack, K_THREAD_STACK_SIZEOF(connect_stack),
			   CONNECT_PRIORITY, &cfg);

	return 0;
}

ETH_NET_DEVICE_INIT(aic8800_wlan, "wlan0", aicz_init, NULL, &aicz, NULL,
		    CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &aicz_api, NET_ETH_MTU);
