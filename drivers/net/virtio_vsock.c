/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* virtio socket device (virtio 1.2, section 5.10), transport for AF_VSOCK */

#include <string.h>

#include <zephyr/drivers/virtio.h>
#include <zephyr/drivers/virtio/virtqueue.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/vsock.h>
#include <zephyr/sys/byteorder.h>

#define DT_DRV_COMPAT virtio_vsock

LOG_MODULE_REGISTER(virtio_vsock, CONFIG_VIRTIO_LOG_LEVEL);

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) <= 1,
	     "only one virtio-vsock device is supported");

#define VSOCK_VQ_RX    0
#define VSOCK_VQ_TX    1
#define VSOCK_VQ_EVENT 2
#define VSOCK_VQ_COUNT 3

#define VIRTIO_VSOCK_F_STREAM 0

#define VIRTIO_VSOCK_EVENT_TRANSPORT_RESET 0U

#define RX_BUFFERS   CONFIG_VIRTIO_VSOCK_RX_BUFFERS
#define TX_BUFFERS   CONFIG_VIRTIO_VSOCK_TX_BUFFERS
#define CTRL_BUFFERS CONFIG_VIRTIO_VSOCK_CTRL_BUFFERS
#define BUF_SIZE     CONFIG_VIRTIO_VSOCK_BUF_SIZE

#define RX_VQ_SIZE NHPOT(RX_BUFFERS)
#define TX_VQ_SIZE NHPOT(TX_BUFFERS + CTRL_BUFFERS)

#define PKT_SIZE (sizeof(struct vsock_pkt_hdr) + BUF_SIZE)

struct virtio_vsock_config {
	const struct device *vdev;
};

/* Receive buffer index RX_BUFFERS stands for the event buffer */
#define EVENT_IDX RX_BUFFERS

struct vsock_rx_msg {
	uint32_t idx;
	uint32_t len;
};

struct virtio_vsock_data {
	struct virtq vqs[VSOCK_VQ_COUNT];
	uint32_t cid;
	struct k_thread thread;
};

static uint8_t __aligned(8) vsock_rx_bufs[RX_BUFFERS][PKT_SIZE];
static uint32_t vsock_event_buf;

/* There is a slot for every buffer the device can return */
K_MSGQ_DEFINE(vsock_rx_msgq, sizeof(struct vsock_rx_msg), RX_BUFFERS + 1, 4);

/* Transmit buffers hold the header followed by the payload */
K_MEM_SLAB_DEFINE_STATIC(vsock_tx_slab, ROUND_UP(sizeof(struct vsock_pkt_hdr) + BUF_SIZE, 8),
			 TX_BUFFERS, 8);
K_MEM_SLAB_DEFINE_STATIC(vsock_ctrl_slab, ROUND_UP(sizeof(struct vsock_pkt_hdr), 8), CTRL_BUFFERS,
			 8);

K_KERNEL_STACK_DEFINE(vsock_thread_stack, CONFIG_VIRTIO_VSOCK_THREAD_STACK_SIZE);

static int read_cid(const struct device *dev)
{
	const struct virtio_vsock_config *cfg = dev->config;
	struct virtio_vsock_data *data = dev->data;
	volatile uint32_t *cid;
	size_t len;

	cid = virtio_get_device_specific_config(cfg->vdev, &len);
	if (cid == NULL || len < sizeof(uint64_t)) {
		return -ENODEV;
	}

	/* A CID above 32 bits is reserved by the specification */
	data->cid = sys_le32_to_cpu(cid[0]);

	return 0;
}

static void tx_done(void *opaque, uint32_t used_len)
{
	struct vsock_pkt_hdr *hdr = opaque;

	ARG_UNUSED(used_len);

	k_mem_slab_free(hdr->len != 0U ? &vsock_tx_slab : &vsock_ctrl_slab, hdr);
	vsock_transport_tx_ready();
}

static int vsock_send(const struct device *dev, const struct vsock_pkt_hdr *hdr,
		      const void *payload, size_t len)
{
	const struct virtio_vsock_config *cfg = dev->config;
	struct virtio_vsock_data *data = dev->data;
	struct k_mem_slab *slab = len > 0U ? &vsock_tx_slab : &vsock_ctrl_slab;
	struct vsock_pkt_hdr *pkt;
	struct virtq_buf buf;
	int ret;

	if (len > BUF_SIZE) {
		return -EMSGSIZE;
	}

	ret = k_mem_slab_alloc(slab, (void **)&pkt, K_NO_WAIT);
	if (ret < 0) {
		return -EAGAIN;
	}

	*pkt = *hdr;
	if (len > 0U) {
		memcpy(pkt + 1, payload, len);
	}

	buf.addr = pkt;
	buf.len = sizeof(*hdr) + len;

	/* The queue has a descriptor for every slab block */
	ret = virtq_add_buffer_chain(&data->vqs[VSOCK_VQ_TX], &buf, 1, 1, tx_done, pkt, K_NO_WAIT);
	if (ret < 0) {
		k_mem_slab_free(slab, pkt);
		return ret;
	}

	virtio_notify_virtqueue(cfg->vdev, VSOCK_VQ_TX);

	return 0;
}

static uint32_t vsock_get_local_cid(const struct device *dev)
{
	struct virtio_vsock_data *data = dev->data;

	return data->cid;
}

static const struct vsock_transport virtio_vsock_transport = {
	.send = vsock_send,
	.get_local_cid = vsock_get_local_cid,
	.max_payload = BUF_SIZE,
};

static void rx_done(void *opaque, uint32_t used_len)
{
	struct vsock_rx_msg msg = {
		.idx = POINTER_TO_UINT(opaque),
		.len = used_len,
	};

	(void)k_msgq_put(&vsock_rx_msgq, &msg, K_NO_WAIT);
}

static int rx_queue_buf(const struct device *dev, uint32_t idx)
{
	const struct virtio_vsock_config *cfg = dev->config;
	struct virtio_vsock_data *data = dev->data;
	uint16_t queue = idx == EVENT_IDX ? VSOCK_VQ_EVENT : VSOCK_VQ_RX;
	struct virtq_buf buf;
	int ret;

	if (queue == VSOCK_VQ_EVENT) {
		buf.addr = &vsock_event_buf;
		buf.len = sizeof(vsock_event_buf);
	} else {
		buf.addr = vsock_rx_bufs[idx];
		buf.len = PKT_SIZE;
	}

	ret = virtq_add_buffer_chain(&data->vqs[queue], &buf, 1, 0, rx_done, UINT_TO_POINTER(idx),
				     K_NO_WAIT);
	if (ret < 0) {
		LOG_ERR("cannot queue buffer on queue %u: %d", queue, ret);
		return ret;
	}

	virtio_notify_virtqueue(cfg->vdev, queue);

	return 0;
}

static void handle_rx(const uint8_t *buf, uint32_t used_len)
{
	const struct vsock_pkt_hdr *hdr = (const struct vsock_pkt_hdr *)buf;
	uint32_t len;

	/* The device may report more than it was given */
	used_len = MIN(used_len, PKT_SIZE);
	if (used_len < sizeof(*hdr)) {
		LOG_WRN("short packet: %u bytes", used_len);
		return;
	}

	len = sys_le32_to_cpu(hdr->len);
	if (len > used_len - sizeof(*hdr)) {
		LOG_WRN("payload length %u exceeds packet of %u bytes", len, used_len);
		return;
	}

	vsock_transport_recv(hdr, buf + sizeof(*hdr), len);
}

static void vsock_thread(void *p1, void *p2, void *p3)
{
	const struct device *dev = p1;
	struct virtio_vsock_data *data = dev->data;
	struct vsock_rx_msg msg;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		(void)k_msgq_get(&vsock_rx_msgq, &msg, K_FOREVER);

		if (msg.idx != EVENT_IDX) {
			handle_rx(vsock_rx_bufs[msg.idx], msg.len);
		} else if (msg.len >= sizeof(vsock_event_buf) &&
			   sys_le32_to_cpu(vsock_event_buf) == VIRTIO_VSOCK_EVENT_TRANSPORT_RESET) {
			(void)read_cid(dev);
			LOG_INF("transport reset, local CID %u", data->cid);
			vsock_transport_reset();
		} else {
			/* Unknown event */
		}

		(void)rx_queue_buf(dev, msg.idx);
	}
}

static int virtio_vsock_init(const struct device *dev)
{
	const struct virtio_vsock_config *cfg = dev->config;
	struct virtio_vsock_data *data = dev->data;
	int ret;

	if (!device_is_ready(cfg->vdev)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->vdev);
		return -ENODEV;
	}

	/* Without any type feature the device supports stream sockets */
	if (virtio_read_device_feature_bit(cfg->vdev, VIRTIO_VSOCK_F_STREAM)) {
		ret = virtio_write_driver_feature_bit(cfg->vdev, VIRTIO_VSOCK_F_STREAM, true);
		if (ret < 0) {
			return ret;
		}
	}

	ret = virtio_commit_feature_bits(cfg->vdev);
	if (ret < 0) {
		return ret;
	}

	ret = virtio_init_virtqueues(cfg->vdev, data->vqs, VSOCK_VQ_COUNT);
	if (ret < 0) {
		LOG_ERR("cannot initialize virtqueues: %d", ret);
		return ret;
	}

	if (data->vqs[VSOCK_VQ_RX].num < RX_BUFFERS ||
	    data->vqs[VSOCK_VQ_TX].num < TX_BUFFERS + CTRL_BUFFERS ||
	    data->vqs[VSOCK_VQ_EVENT].num < 1U) {
		LOG_ERR("virtqueues are too small");
		return -EINVAL;
	}

	ret = read_cid(dev);
	if (ret < 0) {
		LOG_ERR("no device configuration");
		return ret;
	}

	virtio_finalize_init(cfg->vdev);

	(void)k_thread_create(&data->thread, vsock_thread_stack,
			      K_KERNEL_STACK_SIZEOF(vsock_thread_stack), vsock_thread, (void *)dev,
			      NULL, NULL, K_PRIO_COOP(CONFIG_VIRTIO_VSOCK_THREAD_PRIORITY), 0,
			      K_NO_WAIT);
	k_thread_name_set(&data->thread, "virtio_vsock");

	for (uint32_t i = 0U; i <= EVENT_IDX; i++) {
		ret = rx_queue_buf(dev, i);
		if (ret < 0) {
			return ret;
		}
	}

	vsock_transport_register(dev, &virtio_vsock_transport);

	return 0;
}

VIRTQ_STORAGE_DEFINE(virtio_vsock_rxq, RX_VQ_SIZE);
VIRTQ_STORAGE_DEFINE(virtio_vsock_txq, TX_VQ_SIZE);
VIRTQ_STORAGE_DEFINE(virtio_vsock_evq, 1);

static struct virtio_vsock_data virtio_vsock_data0 = {
	.vqs = {
		[VSOCK_VQ_RX] = VIRTQ_INITIALIZER(virtio_vsock_rxq, RX_VQ_SIZE),
		[VSOCK_VQ_TX] = VIRTQ_INITIALIZER(virtio_vsock_txq, TX_VQ_SIZE),
		[VSOCK_VQ_EVENT] = VIRTQ_INITIALIZER(virtio_vsock_evq, 1),
	},
};

static const struct virtio_vsock_config virtio_vsock_config0 = {
	.vdev = DEVICE_DT_GET(DT_INST_PARENT(0)),
};

DEVICE_DT_INST_DEFINE(0, virtio_vsock_init, NULL, &virtio_vsock_data0, &virtio_vsock_config0,
		      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, NULL);
