/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* AF_VSOCK sockets over a fake transport: the test plays the host side */

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/vsock.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/ztest.h>

#define GUEST_CID 3U
#define HOST_CID  NET_VMADDR_CID_HOST
#define PEER_BUF  65536U
#define BUF_SIZE  CONFIG_NET_SOCKETS_VSOCK_BUF_SIZE

#define PKT_TIMEOUT K_SECONDS(1)
#define STACK_SIZE  2048

struct sent_pkt {
	struct vsock_pkt_hdr hdr;
	uint8_t data[16];
};

/* Host end of a connection */
struct conn {
	int fd;
	uint32_t port;
	uint32_t peer_port;
	uint32_t buf_alloc;
	uint32_t fwd_cnt;
};

K_MSGQ_DEFINE(sent_q, sizeof(struct sent_pkt), 64, 4);
/* The transport refuses every packet while set */
static atomic_t tp_full;

K_THREAD_STACK_ARRAY_DEFINE(helper_stacks, 2, STACK_SIZE);
static struct k_thread helper_threads[2];

static int fake_send(const struct device *dev, const struct vsock_pkt_hdr *hdr, const void *payload,
		     size_t len)
{
	struct sent_pkt p = {.hdr = *hdr};

	ARG_UNUSED(dev);

	if (atomic_get(&tp_full) != 0) {
		return -EAGAIN;
	}

	zassert_equal(sys_le32_to_cpu(hdr->len), len);
	if (len > 0U) {
		memcpy(p.data, payload, MIN(len, sizeof(p.data)));
	}
	zassert_ok(k_msgq_put(&sent_q, &p, K_NO_WAIT));

	return 0;
}

static uint32_t fake_get_local_cid(const struct device *dev)
{
	ARG_UNUSED(dev);

	return GUEST_CID;
}

static const struct vsock_transport fake_transport = {
	.send = fake_send,
	.get_local_cid = fake_get_local_cid,
	.max_payload = 512U,
};

DEVICE_DEFINE(fake_vsock, "fake_vsock", NULL, NULL, NULL, NULL, POST_KERNEL, 0, NULL);

static void tp_set_full(bool full)
{
	(void)atomic_set(&tp_full, full ? 1 : 0);
	if (!full) {
		vsock_transport_tx_ready();
	}
}

static struct sent_pkt expect_pkt(enum vsock_op op)
{
	struct sent_pkt p;

	zassert_ok(k_msgq_get(&sent_q, &p, PKT_TIMEOUT), "no packet, expected op %d", op);
	zassert_equal(sys_le16_to_cpu(p.hdr.op), op, "op %u, expected %d",
		      sys_le16_to_cpu(p.hdr.op), op);
	zassert_equal(sys_le16_to_cpu(p.hdr.type), VSOCK_TYPE_STREAM);
	zassert_equal(sys_le64_to_cpu(p.hdr.src_cid), GUEST_CID);

	return p;
}

static void expect_no_pkt(void)
{
	zassert_equal(k_msgq_num_used_get(&sent_q), 0U, "unexpected packet");
}

static void inject(uint32_t dst_port, uint32_t src_port, enum vsock_op op, uint32_t flags,
		   uint32_t buf_alloc, uint32_t fwd_cnt, const void *data, size_t len)
{
	struct vsock_pkt_hdr hdr = {
		.src_cid = sys_cpu_to_le64(HOST_CID),
		.dst_cid = sys_cpu_to_le64(GUEST_CID),
		.src_port = sys_cpu_to_le32(src_port),
		.dst_port = sys_cpu_to_le32(dst_port),
		.len = sys_cpu_to_le32(len),
		.type = sys_cpu_to_le16(VSOCK_TYPE_STREAM),
		.op = sys_cpu_to_le16(op),
		.flags = sys_cpu_to_le32(flags),
		.buf_alloc = sys_cpu_to_le32(buf_alloc),
		.fwd_cnt = sys_cpu_to_le32(fwd_cnt),
	};

	vsock_transport_recv(&hdr, data, len);
}

static void conn_inject(struct conn *c, enum vsock_op op, uint32_t flags, const void *data,
			size_t len)
{
	inject(c->port, c->peer_port, op, flags, c->buf_alloc, c->fwd_cnt, data, len);
}

static void set_nonblock(int fd, bool nonblock)
{
	zassert_ok(zsock_fcntl(fd, ZVFS_F_SETFL, nonblock ? ZVFS_O_NONBLOCK : 0));
}

static void conn_open(struct conn *c, uint32_t peer_port, uint32_t buf_alloc)
{
	struct net_sockaddr_vm addr = {
		.svm_family = NET_AF_VSOCK,
		.svm_cid = HOST_CID,
		.svm_port = peer_port,
	};
	struct sent_pkt p;

	c->fd = zsock_socket(NET_AF_VSOCK, NET_SOCK_STREAM, 0);
	zassert_true(c->fd >= 0, "socket() failed: %d", errno);

	set_nonblock(c->fd, true);
	zassert_equal(zsock_connect(c->fd, (struct net_sockaddr *)&addr, sizeof(addr)), -1);
	zassert_equal(errno, EINPROGRESS);
	set_nonblock(c->fd, false);

	p = expect_pkt(VSOCK_OP_REQUEST);
	zassert_equal(sys_le64_to_cpu(p.hdr.dst_cid), HOST_CID);
	zassert_equal(sys_le32_to_cpu(p.hdr.dst_port), peer_port);

	c->port = sys_le32_to_cpu(p.hdr.src_port);
	c->peer_port = peer_port;
	c->buf_alloc = buf_alloc;
	c->fwd_cnt = 0U;
	conn_inject(c, VSOCK_OP_RESPONSE, 0U, NULL, 0U);
}

/* close() with both directions open waits for the peer to reset */
static void conn_close(struct conn *c)
{
	struct sent_pkt p;

	zassert_ok(zsock_close(c->fd));
	p = expect_pkt(VSOCK_OP_SHUTDOWN);
	zassert_equal(sys_le32_to_cpu(p.hdr.flags), VSOCK_SHUTDOWN_RCV | VSOCK_SHUTDOWN_SEND);
	conn_inject(c, VSOCK_OP_RST, 0U, NULL, 0U);
}

static int listen_on(uint32_t port)
{
	struct net_sockaddr_vm addr = {
		.svm_family = NET_AF_VSOCK,
		.svm_cid = NET_VMADDR_CID_ANY,
		.svm_port = port,
	};
	int fd = zsock_socket(NET_AF_VSOCK, NET_SOCK_STREAM, 0);

	zassert_true(fd >= 0, "socket() failed: %d", errno);
	zassert_ok(zsock_bind(fd, (struct net_sockaddr *)&addr, sizeof(addr)));
	zassert_ok(zsock_listen(fd, 2));

	return fd;
}

static void *vsock_setup(void)
{
	vsock_transport_register(DEVICE_GET(fake_vsock), &fake_transport);

	return NULL;
}

/* Every test must leave all sockets free and no packet unchecked */
static void vsock_after(void *fixture)
{
	int fds[CONFIG_NET_SOCKETS_VSOCK_MAX];

	ARG_UNUSED(fixture);

	tp_set_full(false);
	expect_no_pkt();
	k_msgq_purge(&sent_q);

	ARRAY_FOR_EACH(fds, i) {
		fds[i] = zsock_socket(NET_AF_VSOCK, NET_SOCK_STREAM, 0);
		zassert_true(fds[i] >= 0, "socket %zu still in use", i);
	}

	ARRAY_FOR_EACH(fds, i) {
		zassert_ok(zsock_close(fds[i]));
	}
}

ZTEST_SUITE(socket_vsock, NULL, vsock_setup, NULL, vsock_after, NULL);

ZTEST(socket_vsock, test_connect_send_recv)
{
	struct conn c;
	struct sent_pkt p;
	char buf[8];

	conn_open(&c, 1234U, PEER_BUF);

	zassert_equal(zsock_send(c.fd, "hello", 5, 0), 5);
	p = expect_pkt(VSOCK_OP_RW);
	zassert_equal(sys_le32_to_cpu(p.hdr.len), 5U);
	zassert_mem_equal(p.data, "hello", 5);

	conn_inject(&c, VSOCK_OP_RW, 0U, "world", 5U);
	zassert_equal(zsock_recv(c.fd, buf, sizeof(buf), 0), 5);
	zassert_mem_equal(buf, "world", 5);

	conn_close(&c);
}

ZTEST(socket_vsock, test_connect_refused)
{
	struct conn c;
	struct zsock_pollfd pfd;
	int err;
	net_socklen_t len = sizeof(err);

	conn_open(&c, 1235U, PEER_BUF);
	zassert_ok(zsock_close(c.fd));
	(void)expect_pkt(VSOCK_OP_SHUTDOWN);
	conn_inject(&c, VSOCK_OP_RST, 0U, NULL, 0U);

	c.fd = zsock_socket(NET_AF_VSOCK, NET_SOCK_STREAM, 0);
	zassert_true(c.fd >= 0);
	set_nonblock(c.fd, true);
	{
		struct net_sockaddr_vm addr = {
			.svm_family = NET_AF_VSOCK,
			.svm_cid = HOST_CID,
			.svm_port = 1236U,
		};

		zassert_equal(zsock_connect(c.fd, (struct net_sockaddr *)&addr, sizeof(addr)), -1);
		zassert_equal(errno, EINPROGRESS);
	}
	c.port = sys_le32_to_cpu(expect_pkt(VSOCK_OP_REQUEST).hdr.src_port);
	c.peer_port = 1236U;
	c.fwd_cnt = 0U;
	conn_inject(&c, VSOCK_OP_RST, 0U, NULL, 0U);

	pfd = (struct zsock_pollfd){.fd = c.fd, .events = ZSOCK_POLLOUT};
	zassert_equal(zsock_poll(&pfd, 1, 0), 1);
	zassert_ok(zsock_getsockopt(c.fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_ERROR, &err, &len));
	zassert_equal(err, ECONNRESET);
	zassert_ok(zsock_close(c.fd));
}

ZTEST(socket_vsock, test_accept)
{
	struct net_sockaddr_vm addr;
	net_socklen_t len = sizeof(addr);
	struct conn c = {.port = 5000U, .peer_port = 40000U, .buf_alloc = PEER_BUF};
	int lfd = listen_on(c.port);
	char buf[4];

	inject(c.port, c.peer_port, VSOCK_OP_REQUEST, 0U, PEER_BUF, 0U, NULL, 0U);
	(void)expect_pkt(VSOCK_OP_RESPONSE);

	c.fd = zsock_accept(lfd, (struct net_sockaddr *)&addr, &len);
	zassert_true(c.fd >= 0, "accept() failed: %d", errno);
	zassert_equal(addr.svm_family, NET_AF_VSOCK);
	zassert_equal(addr.svm_cid, HOST_CID);
	zassert_equal(addr.svm_port, c.peer_port);

	conn_inject(&c, VSOCK_OP_RW, 0U, "ping", 4U);
	zassert_equal(zsock_recv(c.fd, buf, sizeof(buf), 0), 4);
	zassert_mem_equal(buf, "ping", 4);

	conn_close(&c);
	zassert_ok(zsock_close(lfd));
}

ZTEST(socket_vsock, test_flow_control)
{
	struct conn c;
	uint8_t data[20] = {0};

	conn_open(&c, 1237U, 8U);

	zassert_equal(zsock_send(c.fd, data, sizeof(data), ZSOCK_MSG_DONTWAIT), 8);
	zassert_equal(sys_le32_to_cpu(expect_pkt(VSOCK_OP_RW).hdr.len), 8U);
	zassert_equal(zsock_send(c.fd, data, sizeof(data), ZSOCK_MSG_DONTWAIT), -1);
	zassert_equal(errno, EAGAIN);

	c.fwd_cnt = 8U;
	conn_inject(&c, VSOCK_OP_CREDIT_UPDATE, 0U, NULL, 0U);
	zassert_equal(zsock_send(c.fd, data, sizeof(data), ZSOCK_MSG_DONTWAIT), 8);
	(void)expect_pkt(VSOCK_OP_RW);

	conn_close(&c);
}

/* Reading a full buffer one byte at a time announces the space every quarter */
ZTEST(socket_vsock, test_credit_update_rate)
{
	static uint8_t data[BUF_SIZE];
	struct conn c;
	struct sent_pkt p;
	uint8_t byte;

	conn_open(&c, 1238U, PEER_BUF);
	conn_inject(&c, VSOCK_OP_RW, 0U, data, sizeof(data));

	for (size_t i = 0U; i < sizeof(data); i++) {
		zassert_equal(zsock_recv(c.fd, &byte, 1, 0), 1);
	}

	for (uint32_t i = 1U; i <= 4U; i++) {
		p = expect_pkt(VSOCK_OP_CREDIT_UPDATE);
		zassert_equal(sys_le32_to_cpu(p.hdr.fwd_cnt), i * BUF_SIZE / 4U);
	}
	expect_no_pkt();

	conn_close(&c);
}

static void poll_thread(void *p1, void *p2, void *p3)
{
	struct zsock_pollfd pfd = {
		.fd = POINTER_TO_INT(p1),
		.events = (short)POINTER_TO_INT(p2),
	};

	ARG_UNUSED(p3);

	zassert_equal(zsock_poll(&pfd, 1, 2000), 1);
	zassert_true((pfd.revents & pfd.events) != 0);
}

static k_tid_t helper_start(int idx, k_thread_entry_t fn, void *p1, void *p2, void *p3, int prio)
{
	return k_thread_create(&helper_threads[idx], helper_stacks[idx], STACK_SIZE, fn, p1, p2, p3,
			       prio, 0, K_NO_WAIT);
}

/* A reader and a writer poll the same socket, each must be woken by its event */
ZTEST(socket_vsock, test_poll_reader_writer)
{
	struct conn c;
	k_tid_t reader;
	k_tid_t writer;

	conn_open(&c, 1239U, 4U);
	zassert_equal(zsock_send(c.fd, "full", 4, 0), 4);
	(void)expect_pkt(VSOCK_OP_RW);

	/* The writer polls first, a wakeup for the reader must not go to it */
	writer = helper_start(0, poll_thread, INT_TO_POINTER(c.fd), INT_TO_POINTER(ZSOCK_POLLOUT),
			      NULL, K_PRIO_PREEMPT(1));
	k_sleep(K_MSEC(10));
	reader = helper_start(1, poll_thread, INT_TO_POINTER(c.fd), INT_TO_POINTER(ZSOCK_POLLIN),
			      NULL, K_PRIO_PREEMPT(1));
	k_sleep(K_MSEC(50));

	conn_inject(&c, VSOCK_OP_RW, 0U, "data", 4U);
	zassert_ok(k_thread_join(reader, K_MSEC(500)), "reader not woken");
	zassert_equal(k_thread_join(writer, K_NO_WAIT), -EBUSY, "writer woken without credit");

	c.fwd_cnt = 4U;
	conn_inject(&c, VSOCK_OP_CREDIT_UPDATE, 0U, NULL, 0U);
	zassert_ok(k_thread_join(writer, K_MSEC(500)), "writer not woken");

	conn_close(&c);
}

ZTEST(socket_vsock, test_shutdown)
{
	struct conn c;
	char buf[4];

	conn_open(&c, 1240U, PEER_BUF);

	zassert_ok(zsock_shutdown(c.fd, ZSOCK_SHUT_WR));
	zassert_equal(sys_le32_to_cpu(expect_pkt(VSOCK_OP_SHUTDOWN).hdr.flags),
		      VSOCK_SHUTDOWN_SEND);
	zassert_equal(zsock_send(c.fd, "x", 1, 0), -1);
	zassert_equal(errno, EPIPE);

	conn_inject(&c, VSOCK_OP_SHUTDOWN, VSOCK_SHUTDOWN_SEND, NULL, 0U);
	zassert_equal(zsock_recv(c.fd, buf, sizeof(buf), 0), 0);

	conn_close(&c);
}

/* A SHUTDOWN or CREDIT_UPDATE the transport refused is sent once a buffer is free */
ZTEST(socket_vsock, test_ctrl_retry)
{
	static uint8_t data[BUF_SIZE];
	struct conn c;

	conn_open(&c, 1241U, PEER_BUF);

	conn_inject(&c, VSOCK_OP_RW, 0U, data, sizeof(data));
	tp_set_full(true);
	zassert_equal(zsock_recv(c.fd, data, sizeof(data), 0), sizeof(data));
	zassert_ok(zsock_shutdown(c.fd, ZSOCK_SHUT_WR));
	expect_no_pkt();

	tp_set_full(false);
	zassert_equal(sys_le32_to_cpu(expect_pkt(VSOCK_OP_SHUTDOWN).hdr.flags),
		      VSOCK_SHUTDOWN_SEND);
	zassert_equal(sys_le32_to_cpu(expect_pkt(VSOCK_OP_CREDIT_UPDATE).hdr.fwd_cnt), BUF_SIZE);

	conn_close(&c);
}

static void send_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	zassert_equal(zsock_send(POINTER_TO_INT(p1), "abc", 3, 0), 3);
}

static void send_closed_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	zassert_equal(zsock_send(POINTER_TO_INT(p1), "abc", 3, 0), -1);
	zassert_equal(errno, EBADF);
}

/* Without a free transport buffer poll() does not report POLLOUT, send() waits
 * without the descriptor lock and is woken when a buffer is freed.
 */
ZTEST(socket_vsock, test_send_no_buffer)
{
	struct zsock_pollfd pfd;
	struct conn c;
	k_tid_t t;

	conn_open(&c, 1242U, PEER_BUF);

	tp_set_full(true);
	zassert_equal(zsock_send(c.fd, "abc", 3, ZSOCK_MSG_DONTWAIT), -1);
	zassert_equal(errno, EAGAIN);
	pfd = (struct zsock_pollfd){.fd = c.fd, .events = ZSOCK_POLLOUT};
	zassert_equal(zsock_poll(&pfd, 1, 0), 0);

	t = helper_start(0, send_thread, INT_TO_POINTER(c.fd), NULL, NULL, K_PRIO_PREEMPT(1));
	k_sleep(K_MSEC(50));
	zassert_equal(k_thread_join(t, K_NO_WAIT), -EBUSY);
	tp_set_full(false);
	zassert_ok(k_thread_join(t, K_MSEC(500)));
	zassert_mem_equal(expect_pkt(VSOCK_OP_RW).data, "abc", 3);

	tp_set_full(true);
	t = helper_start(0, send_closed_thread, INT_TO_POINTER(c.fd), NULL, NULL,
			 K_PRIO_PREEMPT(1));
	k_sleep(K_MSEC(50));
	zassert_ok(zsock_close(c.fd));
	zassert_ok(k_thread_join(t, K_MSEC(500)));

	tp_set_full(false);
	(void)expect_pkt(VSOCK_OP_SHUTDOWN);
	conn_inject(&c, VSOCK_OP_RST, 0U, NULL, 0U);
}

/* A transport reset is reported as ECONNRESET after the buffered data */
ZTEST(socket_vsock, test_transport_reset)
{
	struct conn c;
	char buf[8];

	conn_open(&c, 1243U, PEER_BUF);
	conn_inject(&c, VSOCK_OP_RW, 0U, "abc", 3U);

	vsock_transport_reset();
	zassert_equal(zsock_recv(c.fd, buf, sizeof(buf), 0), 3);
	zassert_equal(zsock_recv(c.fd, buf, sizeof(buf), 0), -1);
	zassert_equal(errno, ECONNRESET);
	zassert_equal(zsock_recv(c.fd, buf, sizeof(buf), 0), 0);
	zassert_equal(zsock_send(c.fd, "x", 1, 0), -1);
	zassert_equal(errno, ECONNRESET);
	zassert_ok(zsock_close(c.fd));
}

/* A reset by the peer ends the stream without an error */
ZTEST(socket_vsock, test_peer_reset)
{
	struct conn c;
	char buf[8];

	conn_open(&c, 1244U, PEER_BUF);
	conn_inject(&c, VSOCK_OP_RST, 0U, NULL, 0U);
	zassert_equal(zsock_recv(c.fd, buf, sizeof(buf), 0), 0);
	zassert_ok(zsock_close(c.fd));
}

static void inject_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sleep(K_MSEC(50));
	conn_inject(p1, VSOCK_OP_RW, 0U, "4567890", 7U);
}

ZTEST(socket_vsock, test_recv_waitall)
{
	struct zsock_timeval tv = {.tv_usec = 100000};
	struct conn c;
	char buf[10];
	k_tid_t t;

	conn_open(&c, 1245U, PEER_BUF);

	conn_inject(&c, VSOCK_OP_RW, 0U, "123", 3U);
	t = helper_start(0, inject_thread, &c, NULL, NULL, K_PRIO_PREEMPT(1));
	zassert_equal(zsock_recv(c.fd, buf, sizeof(buf), ZSOCK_MSG_WAITALL), sizeof(buf));
	zassert_mem_equal(buf, "1234567890", sizeof(buf));
	zassert_ok(k_thread_join(t, K_FOREVER));

	/* A timeout returns what was received */
	zassert_ok(zsock_setsockopt(c.fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &tv, sizeof(tv)));
	conn_inject(&c, VSOCK_OP_RW, 0U, "123", 3U);
	zassert_equal(zsock_recv(c.fd, buf, sizeof(buf), ZSOCK_MSG_WAITALL), 3);

	conn_close(&c);
}

struct accept_ctx {
	int lfd;
	int new_lfd;
	int err;
	struct k_sem done;
};

/* The first thread to fail opens a new listener at once */
static void accept_reopen_thread(void *p1, void *p2, void *p3)
{
	struct accept_ctx *ctx = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	zassert_equal(zsock_accept(ctx->lfd, NULL, NULL), -1);
	zassert_equal(errno, EBADF);
	ctx->new_lfd = listen_on(6001U);
	k_sem_give(&ctx->done);
}

static void accept_thread(void *p1, void *p2, void *p3)
{
	struct accept_ctx *ctx = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	ctx->err = zsock_accept(ctx->lfd, NULL, NULL) < 0 ? errno : 0;
	k_sem_give(&ctx->done);
}

/* Closing a listener wakes every thread blocked in accept() with EBADF, also
 * when one of them opens a new listener before the others have run.
 */
ZTEST(socket_vsock, test_close_blocked_accept)
{
	struct accept_ctx ctx = {.new_lfd = -1, .err = -1};
	struct conn c = {.port = 6001U, .peer_port = 40001U, .buf_alloc = PEER_BUF};
	int prio = k_thread_priority_get(k_current_get());

	k_sem_init(&ctx.done, 0, 2);
	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(5));

	ctx.lfd = listen_on(6000U);
	(void)helper_start(0, accept_reopen_thread, &ctx, NULL, NULL, K_PRIO_PREEMPT(3));
	(void)helper_start(1, accept_thread, &ctx, NULL, NULL, K_PRIO_PREEMPT(4));
	k_sleep(K_MSEC(50));

	zassert_ok(zsock_close(ctx.lfd));
	zassert_ok(k_sem_take(&ctx.done, K_MSEC(500)));
	zassert_ok(k_sem_take(&ctx.done, K_MSEC(500)), "accept() not woken");
	zassert_equal(ctx.err, EBADF);
	k_thread_priority_set(k_current_get(), prio);

	/* The new listener is not used by a stale waiter */
	inject(c.port, c.peer_port, VSOCK_OP_REQUEST, 0U, PEER_BUF, 0U, NULL, 0U);
	(void)expect_pkt(VSOCK_OP_RESPONSE);
	c.fd = zsock_accept(ctx.new_lfd, NULL, NULL);
	zassert_true(c.fd >= 0);
	conn_close(&c);
	zassert_ok(zsock_close(ctx.new_lfd));
}

static void recv_closed_thread(void *p1, void *p2, void *p3)
{
	char buf[4];

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	zassert_equal(zsock_recv(POINTER_TO_INT(p1), buf, sizeof(buf), 0), -1);
	zassert_equal(errno, EBADF);
}

ZTEST(socket_vsock, test_close_blocked_recv)
{
	struct conn c;
	k_tid_t t;

	conn_open(&c, 1246U, PEER_BUF);

	t = helper_start(0, recv_closed_thread, INT_TO_POINTER(c.fd), NULL, NULL,
			 K_PRIO_PREEMPT(1));
	k_sleep(K_MSEC(50));
	conn_close(&c);
	zassert_ok(k_thread_join(t, K_MSEC(500)));
}

ZTEST(socket_vsock, test_poll_both_directions)
{
	struct zsock_pollfd pfds[CONFIG_NET_SOCKETS_VSOCK_MAX];

	ARRAY_FOR_EACH(pfds, i) {
		pfds[i].fd = zsock_socket(NET_AF_VSOCK, NET_SOCK_STREAM, 0);
		zassert_true(pfds[i].fd >= 0);
		pfds[i].events = ZSOCK_POLLIN | ZSOCK_POLLOUT;
	}

	zassert_equal(zsock_poll(pfds, ARRAY_SIZE(pfds), 0), 0, "poll() failed: %d", errno);

	ARRAY_FOR_EACH(pfds, i) {
		zassert_ok(zsock_close(pfds[i].fd));
	}
}

static void connect_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p3);

	zassert_ok(zsock_connect(POINTER_TO_INT(p1), p2, sizeof(struct net_sockaddr_vm)));
}

/* A blocking connect() waits for a free transport buffer */
ZTEST(socket_vsock, test_connect_no_buffer)
{
	struct net_sockaddr_vm addr = {
		.svm_family = NET_AF_VSOCK,
		.svm_cid = HOST_CID,
		.svm_port = 1247U,
	};
	struct conn c = {.peer_port = 1247U, .buf_alloc = PEER_BUF};
	k_tid_t t;

	c.fd = zsock_socket(NET_AF_VSOCK, NET_SOCK_STREAM, 0);
	zassert_true(c.fd >= 0);

	tp_set_full(true);
	set_nonblock(c.fd, true);
	zassert_equal(zsock_connect(c.fd, (struct net_sockaddr *)&addr, sizeof(addr)), -1);
	zassert_equal(errno, EAGAIN);
	set_nonblock(c.fd, false);

	t = helper_start(0, connect_thread, INT_TO_POINTER(c.fd), &addr, NULL, K_PRIO_PREEMPT(1));
	k_sleep(K_MSEC(50));
	zassert_equal(k_thread_join(t, K_NO_WAIT), -EBUSY);
	expect_no_pkt();

	tp_set_full(false);
	c.port = sys_le32_to_cpu(expect_pkt(VSOCK_OP_REQUEST).hdr.src_port);
	conn_inject(&c, VSOCK_OP_RESPONSE, 0U, NULL, 0U);
	zassert_ok(k_thread_join(t, K_MSEC(500)));

	conn_close(&c);
}

/* Data beyond the announced buffer resets the connection */
ZTEST(socket_vsock, test_credit_overrun)
{
	static uint8_t data[BUF_SIZE];
	struct conn c;

	conn_open(&c, 1248U, PEER_BUF);

	conn_inject(&c, VSOCK_OP_RW, 0U, data, sizeof(data));
	conn_inject(&c, VSOCK_OP_RW, 0U, "x", 1U);
	(void)expect_pkt(VSOCK_OP_RST);

	zassert_equal(zsock_recv(c.fd, data, sizeof(data), 0), sizeof(data));
	zassert_equal(zsock_recv(c.fd, data, sizeof(data), 0), -1);
	zassert_equal(errno, ECONNRESET);
	zassert_ok(zsock_close(c.fd));
}
