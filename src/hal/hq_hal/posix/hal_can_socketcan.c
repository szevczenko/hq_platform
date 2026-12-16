/**
 * @file hal_can_socketcan.c
 * @brief Linux SocketCAN backend of the POSIX CAN HAL
 *
 * Works with any SocketCAN interface: a virtual `vcan0`, a native `can0`
 * (gs_usb, PEAK, ...) or an slcan adapter attached with `slcand`.
 *
 * Per controller two raw CAN sockets are opened on the interface:
 *
 *   - the data socket: non-blocking, carries the acceptance filters and, in
 *     LOOPBACK mode, receives the controller's own frames;
 *   - the error socket: receives only kernel error frames (bus-off,
 *     error-passive, restarted, TX counters). They are folded into the
 *     status returned by hal_can_get_status(), so the data path never sees
 *     them.
 *
 * An eventfd lets hal_can_deinit() wake a receiver blocked in poll().
 *
 * What the socket layer cannot do: set the bitrate or the interface mode
 * (done outside with `ip link` / `slcand`), bound the transmit queue (the
 * kernel's txqueuelen does; a full queue reports #HAL_ERR_QUEUE_FULL) and
 * report a transmit backlog (tx_pending stays 0). LISTEN_ONLY is enforced by
 * refusing hal_can_send(); the interface itself is not switched.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <linux/can.h>
#include <linux/can/error.h>
#include <linux/can/netlink.h>
#include <linux/can/raw.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "hal_can.h"
#include "hal_can_posix_internal.h"
#include "hal_posix_can.h"

typedef struct sc_ctx {
	int data_fd;
	int err_fd;
	int wake_fd;
	int ifindex;
	pthread_mutex_t lock; /* guards status */
	hal_can_status_t status;
} sc_ctx_t;

static hal_status_t map_errno(int err)
{
	switch (err) {
	case EAGAIN:
#if EWOULDBLOCK != EAGAIN
	case EWOULDBLOCK:
#endif
	case ENOBUFS:
		return HAL_ERR_QUEUE_FULL;
	case EPERM:
	case EACCES:
		return HAL_ERR_PERMISSION;
	case EAFNOSUPPORT:
	case EPROTONOSUPPORT:
	case EOPNOTSUPP:
		return HAL_ERR_NOT_SUPPORTED;
	default:
		return HAL_ERROR;
	}
}

static int open_raw(int ifindex)
{
	struct sockaddr_can addr;
	int fd = socket(PF_CAN, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK,
			CAN_RAW);

	if (fd < 0)
		return -1;
	memset(&addr, 0, sizeof(addr));
	addr.can_family = AF_CAN;
	addr.can_ifindex = ifindex;
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		int saved = errno;

		close(fd);
		errno = saved;
		return -1;
	}
	return fd;
}

/* Fold pending kernel error frames into the status. Caller holds c->lock. */
static void drain_errors(sc_ctx_t *c)
{
	struct can_frame cf;

	while (read(c->err_fd, &cf, sizeof(cf)) == (ssize_t)sizeof(cf)) {
		if ((cf.can_id & CAN_ERR_FLAG) == 0u)
			continue;
		if (cf.can_id & CAN_ERR_BUSOFF)
			c->status.state = HAL_CAN_STATE_BUS_OFF;
		if (cf.can_id & CAN_ERR_RESTARTED)
			c->status.state = HAL_CAN_STATE_ERROR_ACTIVE;
		if (cf.can_id & (CAN_ERR_ACK | CAN_ERR_TX_TIMEOUT))
			c->status.tx_failed_count++;
		if (cf.can_id & CAN_ERR_CRTL) {
			if (cf.data[1] & (CAN_ERR_CRTL_RX_PASSIVE |
					  CAN_ERR_CRTL_TX_PASSIVE))
				c->status.state = HAL_CAN_STATE_ERROR_PASSIVE;
			else if (cf.data[1] & CAN_ERR_CRTL_ACTIVE)
				c->status.state = HAL_CAN_STATE_ERROR_ACTIVE;
			if (cf.data[1] & CAN_ERR_CRTL_RX_OVERFLOW)
				c->status.rx_overflow_count++;
			/* Controller state changes carry the error counters
			 * in data[6] (TX) and data[7] (RX). */
			c->status.tx_error_counter = cf.data[6];
			c->status.rx_error_counter = cf.data[7];
		}
	}
}

static hal_status_t sc_open(void **ctx_out, hal_can_controller_t controller,
			    const char *iface, const hal_can_config_t *config)
{
	sc_ctx_t *c;
	struct ifreq ifr;
	int one = 1;
	can_err_mask_t err_mask = CAN_ERR_MASK;
	hal_status_t status;

	(void)controller;

	c = calloc(1, sizeof(*c));
	if (c == NULL)
		return HAL_ERR_NO_RESOURCE;
	c->data_fd = c->err_fd = c->wake_fd = -1;
	pthread_mutex_init(&c->lock, NULL);

	c->data_fd = socket(PF_CAN, SOCK_RAW | SOCK_CLOEXEC, CAN_RAW);
	if (c->data_fd < 0) {
		status = map_errno(errno);
		goto fail;
	}
	memset(&ifr, 0, sizeof(ifr));
	(void)strncpy(ifr.ifr_name, iface, IFNAMSIZ - 1);
	if (ioctl(c->data_fd, SIOCGIFINDEX, &ifr) < 0) {
		status = HAL_ERROR; /* no such interface */
		goto fail;
	}
	c->ifindex = ifr.ifr_ifindex;
	close(c->data_fd);

	c->data_fd = open_raw(c->ifindex);
	c->err_fd = open_raw(c->ifindex);
	c->wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (c->data_fd < 0 || c->err_fd < 0 || c->wake_fd < 0) {
		status = map_errno(errno);
		goto fail;
	}

	/* Error socket: kernel error frames only, no data frames. */
	if (setsockopt(c->err_fd, SOL_CAN_RAW, CAN_RAW_ERR_FILTER, &err_mask,
		       sizeof(err_mask)) < 0 ||
	    setsockopt(c->err_fd, SOL_CAN_RAW, CAN_RAW_FILTER, NULL, 0) < 0) {
		status = HAL_ERROR;
		goto fail;
	}

	if (config->mode == HAL_CAN_MODE_LOOPBACK &&
	    setsockopt(c->data_fd, SOL_CAN_RAW, CAN_RAW_RECV_OWN_MSGS, &one,
		       sizeof(one)) < 0) {
		status = HAL_ERROR;
		goto fail;
	}
	if (config->rx_queue_len != 0u) {
		int bytes = (int)(config->rx_queue_len * sizeof(struct can_frame));

		/* Best effort: the kernel clamps and doubles the value. */
		(void)setsockopt(c->data_fd, SOL_SOCKET, SO_RCVBUF, &bytes,
				 sizeof(bytes));
	}

	c->status.state = HAL_CAN_STATE_ERROR_ACTIVE;
	*ctx_out = c;
	return HAL_OK;

fail:
	if (c->data_fd >= 0)
		close(c->data_fd);
	if (c->err_fd >= 0)
		close(c->err_fd);
	if (c->wake_fd >= 0)
		close(c->wake_fd);
	pthread_mutex_destroy(&c->lock);
	free(c);
	return status;
}

static void sc_wake(void *ctx)
{
	sc_ctx_t *c = ctx;
	const uint64_t one = 1u;
	ssize_t written = write(c->wake_fd, &one, sizeof(one));

	(void)written; /* an eventfd write of 8 bytes cannot fail short */
}

static void sc_close(void *ctx)
{
	sc_ctx_t *c = ctx;

	close(c->data_fd);
	close(c->err_fd);
	close(c->wake_fd);
	pthread_mutex_destroy(&c->lock);
	free(c);
}

static hal_status_t sc_send(void *ctx, const hal_can_frame_t *frame)
{
	sc_ctx_t *c = ctx;
	struct can_frame cf;
	hal_can_state_t state;
	ssize_t n;

	pthread_mutex_lock(&c->lock);
	drain_errors(c);
	state = c->status.state;
	pthread_mutex_unlock(&c->lock);
	if (state == HAL_CAN_STATE_BUS_OFF)
		return HAL_ERR_PERMISSION;

	memset(&cf, 0, sizeof(cf));
	cf.can_id = frame->id;
	if (frame->extended)
		cf.can_id |= CAN_EFF_FLAG;
	if (frame->remote)
		cf.can_id |= CAN_RTR_FLAG;
	cf.can_dlc = frame->len;
	memcpy(cf.data, frame->data, frame->len);

	n = write(c->data_fd, &cf, sizeof(cf));
	if (n == (ssize_t)sizeof(cf))
		return HAL_OK;
	if (n < 0)
		return map_errno(errno);
	return HAL_ERROR;
}

static hal_status_t sc_receive(void *ctx, hal_can_frame_t *frame,
			       uint32_t timeout_ms)
{
	sc_ctx_t *c = ctx;
	struct timespec start;

	clock_gettime(CLOCK_MONOTONIC, &start);

	for (;;) {
		struct pollfd fds[2];
		struct can_frame cf;
		ssize_t n;
		int wait_ms;
		int rc;

		/* Frames already queued are returned even with a 0 timeout. */
		n = read(c->data_fd, &cf, sizeof(cf));
		if (n == (ssize_t)sizeof(cf)) {
			memset(frame, 0, sizeof(*frame));
			frame->extended = (cf.can_id & CAN_EFF_FLAG) != 0u;
			frame->remote = (cf.can_id & CAN_RTR_FLAG) != 0u;
			frame->id = cf.can_id & (frame->extended ?
							 CAN_EFF_MASK :
							 CAN_SFF_MASK);
			frame->len = cf.can_dlc > HAL_CAN_MAX_DATA_LEN ?
					     (uint8_t)HAL_CAN_MAX_DATA_LEN :
					     cf.can_dlc;
			if (!frame->remote)
				memcpy(frame->data, cf.data, frame->len);
			return HAL_OK;
		}
		if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
		    errno != EINTR)
			return map_errno(errno);

		if (timeout_ms == 0u) {
			wait_ms = 0;
		} else if (timeout_ms == UINT32_MAX) {
			wait_ms = -1;
		} else {
			struct timespec now;
			long elapsed;

			clock_gettime(CLOCK_MONOTONIC, &now);
			elapsed = (long)(now.tv_sec - start.tv_sec) * 1000L +
				  (now.tv_nsec - start.tv_nsec) / 1000000L;
			if (elapsed >= (long)timeout_ms)
				return HAL_ERR_TIMEOUT;
			wait_ms = (int)((long)timeout_ms - elapsed);
		}

		fds[0].fd = c->data_fd;
		fds[0].events = POLLIN;
		fds[1].fd = c->wake_fd;
		fds[1].events = POLLIN;
		rc = poll(fds, 2, wait_ms);
		if (rc < 0 && errno != EINTR)
			return HAL_ERROR;
		if (rc > 0 && (fds[1].revents & POLLIN))
			return HAL_ERR_NOT_INITIALIZED;
		if (rc == 0 && timeout_ms != UINT32_MAX)
			return HAL_ERR_TIMEOUT;
	}
}

static hal_status_t sc_set_filters(void *ctx, const hal_can_filter_t *filters,
				   size_t count)
{
	sc_ctx_t *c = ctx;
	struct can_filter kf[HAL_CAN_MAX_FILTERS];
	size_t i;

	if (count == 0u) {
		/* An empty list would disable reception: use accept-all. */
		kf[0].can_id = 0u;
		kf[0].can_mask = 0u;
		count = 1u;
	} else {
		for (i = 0; i < count; ++i) {
			const canid_t id_mask = filters[i].extended ?
							CAN_EFF_MASK :
							CAN_SFF_MASK;

			kf[i].can_id = (filters[i].id & id_mask) |
				       (filters[i].extended ? CAN_EFF_FLAG : 0u);
			/* CAN_EFF_FLAG in the mask pins the frame format. */
			kf[i].can_mask = (filters[i].mask & id_mask) |
					 CAN_EFF_FLAG;
		}
	}
	if (setsockopt(c->data_fd, SOL_CAN_RAW, CAN_RAW_FILTER, kf,
		       (socklen_t)(count * sizeof(kf[0]))) < 0)
		return map_errno(errno);
	return HAL_OK;
}

static hal_status_t sc_get_status(void *ctx, hal_can_status_t *status)
{
	sc_ctx_t *c = ctx;

	pthread_mutex_lock(&c->lock);
	drain_errors(c);
	*status = c->status;
	pthread_mutex_unlock(&c->lock);
	return HAL_OK;
}

/* Ask the kernel to restart the interface (`ip link set X type can restart`). */
static hal_status_t netlink_restart(int ifindex)
{
	struct {
		struct nlmsghdr nh;
		struct ifinfomsg ifi;
		char attrs[96];
	} req;
	struct rtattr *linkinfo;
	struct rtattr *kind;
	struct rtattr *infodata;
	struct rtattr *restart;
	char reply[256];
	struct nlmsghdr *rh;
	hal_status_t status;
	int fd;
	ssize_t n;
	uint32_t one = 1u;

	memset(&req, 0, sizeof(req));
	req.nh.nlmsg_type = RTM_NEWLINK;
	req.nh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	req.ifi.ifi_family = AF_UNSPEC;
	req.ifi.ifi_index = ifindex;
	req.nh.nlmsg_len = NLMSG_LENGTH(sizeof(req.ifi));

	linkinfo = (struct rtattr *)((char *)&req + NLMSG_ALIGN(req.nh.nlmsg_len));
	linkinfo->rta_type = IFLA_LINKINFO;

	kind = (struct rtattr *)RTA_DATA(linkinfo);
	kind->rta_type = IFLA_INFO_KIND;
	kind->rta_len = RTA_LENGTH(3u); /* "can" without the NUL */
	memcpy(RTA_DATA(kind), "can", 3u);

	infodata = (struct rtattr *)((char *)kind + RTA_ALIGN(kind->rta_len));
	infodata->rta_type = IFLA_INFO_DATA;

	restart = (struct rtattr *)RTA_DATA(infodata);
	restart->rta_type = IFLA_CAN_RESTART;
	restart->rta_len = RTA_LENGTH(sizeof(one));
	memcpy(RTA_DATA(restart), &one, sizeof(one));

	infodata->rta_len = (unsigned short)((char *)restart +
					     RTA_ALIGN(restart->rta_len) -
					     (char *)infodata);
	linkinfo->rta_len = (unsigned short)((char *)infodata +
					     RTA_ALIGN(infodata->rta_len) -
					     (char *)linkinfo);
	req.nh.nlmsg_len = (uint32_t)(NLMSG_ALIGN(req.nh.nlmsg_len) +
				      RTA_ALIGN(linkinfo->rta_len));

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0)
		return map_errno(errno);
	if (send(fd, &req, req.nh.nlmsg_len, 0) < 0) {
		status = map_errno(errno);
		close(fd);
		return status;
	}
	n = recv(fd, reply, sizeof(reply), 0);
	close(fd);
	if (n < (ssize_t)NLMSG_LENGTH(sizeof(struct nlmsgerr)))
		return HAL_ERROR;
	rh = (struct nlmsghdr *)reply;
	if (rh->nlmsg_type != NLMSG_ERROR)
		return HAL_ERROR;
	{
		const int err = ((struct nlmsgerr *)NLMSG_DATA(rh))->error;

		if (err == 0)
			return HAL_OK;
		/* EINVAL: not a CAN link type; EOPNOTSUPP: no restart op. */
		if (-err == EINVAL || -err == EOPNOTSUPP || -err == ENODEV)
			return HAL_ERR_NOT_SUPPORTED;
		return map_errno(-err);
	}
}

static hal_status_t sc_recover(void *ctx)
{
	sc_ctx_t *c = ctx;
	hal_can_state_t state;

	pthread_mutex_lock(&c->lock);
	drain_errors(c);
	state = c->status.state;
	pthread_mutex_unlock(&c->lock);
	if (state != HAL_CAN_STATE_BUS_OFF)
		return HAL_OK;
	return netlink_restart(c->ifindex);
}

const hal_can_backend_ops_t hal_can_socketcan_ops = {
	.open = sc_open,
	.close = sc_close,
	.wake = sc_wake,
	.send = sc_send,
	.receive = sc_receive,
	.set_filters = sc_set_filters,
	.get_status = sc_get_status,
	.recover = sc_recover,
};
