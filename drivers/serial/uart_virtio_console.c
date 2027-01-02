/*
 * Copyright (c) 2025 Antmicro <www.antmicro.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT virtio_console
#include <zephyr/device.h>
#include <zephyr/drivers/virtio.h>
#include <zephyr/drivers/virtio/virtqueue.h>
#include <zephyr/spinlock.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(virtio_console, CONFIG_UART_LOG_LEVEL);

struct virtconsole_config {
	const struct device *vdev;
};

struct _virtio_console_config {
	uint16_t cols;
	uint16_t rows;
	uint32_t max_nr_ports;
	uint32_t emerg_wr;
};
#ifdef CONFIG_UART_VIRTIO_CONSOLE_F_MULTIPORT
struct _virtio_console_control {
	uint32_t port;
	uint16_t event;
	uint16_t value;
	/* Device can give human-readable names to ports by sending */
	/* VIRTIO_CONSOLE_PORT_NAME immediately followed by a name */
	char name[CONFIG_UART_VIRTIO_CONSOLE_NAME_BUFSIZE];
};
struct _fifo_item_virtio_console_control {
	void *fifo_reserved;
	bool pending; /* true if message is awaiting transmission */
	struct _virtio_console_control msg;
};
#endif

enum _flags {
	RX_IRQ_ENABLED,
	TX_IRQ_ENABLED,
};

enum _virtio_feature_bits {
	VIRTIO_CONSOLE_F_SIZE,
	VIRTIO_CONSOLE_F_MULTIPORT,
	VIRTIO_CONSOLE_F_EMERG_WRITE
};

/* Virtqueues frequently used explicitly */
enum _named_virtqueues {
	VIRTQ_RX,
	VIRTQ_TX,
	VIRTQ_CONTROL_RX,
	VIRTQ_CONTROL_TX
};
#ifdef CONFIG_UART_VIRTIO_CONSOLE_F_MULTIPORT
enum _virtio_ctl_events {
	VIRTIO_CONSOLE_DEVICE_READY,
	VIRTIO_CONSOLE_DEVICE_ADD,
	VIRTIO_CONSOLE_DEVICE_REMOVE,
	VIRTIO_CONSOLE_PORT_READY,
	VIRTIO_CONSOLE_CONSOLE_PORT,
	VIRTIO_CONSOLE_RESIZE,
	VIRTIO_CONSOLE_PORT_OPEN,
	VIRTIO_CONSOLE_PORT_NAME
};

struct _ctl_cb_data {
	struct virtconsole_data *data;
	int buf_no;
};
#endif

/* This should be enough as QEMU only allows 31 */
#define VIRTIO_CONSOLE_MAX_PORTS 32

#ifdef CONFIG_UART_VIRTIO_CONSOLE_F_MULTIPORT
/* A receive and a transmit virtqueue for every port and for the control messages */
#define VIRTIO_CONSOLE_NUM_VIRTQUEUES 66
BUILD_ASSERT(VIRTIO_CONSOLE_NUM_VIRTQUEUES == (VIRTIO_CONSOLE_MAX_PORTS + 1) * 2);

#define VIRTIO_CONSOLE_VIRTQUEUE_SIZE(q)                                                           \
	(((q) == VIRTQ_CONTROL_RX)   ? CONFIG_UART_VIRTIO_CONSOLE_RX_CONTROL_BUFSIZE               \
	 : (((q) == VIRTQ_CONTROL_TX) ? CONFIG_UART_VIRTIO_CONSOLE_TX_CONTROL_BUFSIZE : 1))
#else
#define VIRTIO_CONSOLE_NUM_VIRTQUEUES    2
#define VIRTIO_CONSOLE_VIRTQUEUE_SIZE(q) 1
#endif

/* Allows virtconsole_recv_cb to know which virtqueue it was called by */
struct _rx_cb_data {
	struct virtconsole_data *data;
	uint16_t port;
};

/* Convert port numbers to virtqueue indices */
#define PORT_TO_RX_VQ_IDX(p) ((p) ? ((p + 1) * 2) : (VIRTQ_RX))
#define PORT_TO_TX_VQ_IDX(p) ((uint16_t)(PORT_TO_RX_VQ_IDX(p) + 1U))

/* Convert virtqueue index to port number */
static int8_t vq_idx_to_port(uint16_t q)
{
	if (q % 2) { /* transmit queue (odd-numbered) */
		if (q == VIRTQ_TX) {
			return 0;
		} else if (q != VIRTQ_CONTROL_TX) {
			return (q / 2) - 1;
		}
	} else { /* receive queue (even-numbered) */
		if (q == VIRTQ_RX) {
			return 0;
		} else if (q != VIRTQ_CONTROL_RX) {
			return (q / 2) - 1;
		}
	}
	return -1; /* control queues are not assigned to any port */
}

struct virtconsole_data {
	const struct device *dev;
	struct virtq vqs[VIRTIO_CONSOLE_NUM_VIRTQUEUES];
	/* number of virtqueues in use, the device may have less ports than the driver */
	uint16_t n_vqs;
#ifdef CONFIG_UART_VIRTIO_CONSOLE_F_MULTIPORT
	/* bitmask of ports to be used as console */
	uint32_t console_ports;
	size_t txctlcurrent;
	struct _virtio_console_control rx_ctlbuf[CONFIG_UART_VIRTIO_CONSOLE_RX_CONTROL_BUFSIZE];
	struct _fifo_item_virtio_console_control
		tx_ctlbuf[CONFIG_UART_VIRTIO_CONSOLE_TX_CONTROL_BUFSIZE];
	struct k_fifo tx_ctlfifo;
	struct _ctl_cb_data ctl_cb_data[CONFIG_UART_VIRTIO_CONSOLE_RX_CONTROL_BUFSIZE];
	struct _rx_cb_data rx_cb_data[VIRTIO_CONSOLE_MAX_PORTS];
#else
	struct _rx_cb_data rx_cb_data[1];
#endif
	struct k_spinlock txsl;
	char rxbuf[CONFIG_UART_VIRTIO_CONSOLE_RX_BUFSIZE],
		txbuf[CONFIG_UART_VIRTIO_CONSOLE_TX_BUFSIZE];
	atomic_t flags;
	atomic_t rx_started, rx_ready;
	size_t rxcurrent, txcurrent;
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	atomic_t irq_notifications;
#endif
	uart_irq_callback_user_data_t irq_cb;
	void *irq_cb_data;
	struct _virtio_console_config *virtio_devcfg;
};

static struct virtq *virtconsole_get_virtqueue(struct virtconsole_data *data, uint16_t q_no)
{
	return (q_no < data->n_vqs) ? &data->vqs[q_no] : NULL;
}

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
static void virtconsole_notify_irq(struct virtconsole_data *data)
{
	/*
	 * Enabling RX or TX invokes the callback synchronously. Defer nested
	 * notifications until the current callback has returned.
	 */
	if (atomic_inc(&data->irq_notifications) != 0) {
		return;
	}

	do {
		atomic_val_t flags = atomic_get(&data->flags);

		if (((flags & (BIT(RX_IRQ_ENABLED) | BIT(TX_IRQ_ENABLED))) != 0U) &&
		    (data->irq_cb != NULL)) {
			data->irq_cb(data->dev, data->irq_cb_data);
		}
	} while (atomic_dec(&data->irq_notifications) > 1);
}
#endif

static void virtconsole_recv_cb(void *priv, uint32_t len)
{
	struct _rx_cb_data *cbdata = priv;
	struct virtconsole_data *data = cbdata->data;

	atomic_set_bit(&(data->rx_ready), cbdata->port);
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	if (atomic_test_bit(&data->flags, RX_IRQ_ENABLED)) {
		virtconsole_notify_irq(data);
	}
#endif
}

static void virtconsole_recv_setup(const struct device *dev, uint16_t q_no, void *addr,
				   uint32_t len, void (*recv_cb)(void *priv, uint32_t rcv_len),
				   void *cb_data)
{
	if (q_no % 2) {
		return; /* This should not be called on tx queues (odd-numbered) */
	}
	const struct virtconsole_config *config = dev->config;
	struct virtconsole_data *data = dev->data;

	int port = vq_idx_to_port(q_no);

	if ((port >= 0) && (port < VIRTIO_CONSOLE_MAX_PORTS)) {
		atomic_set_bit(&(data->rx_started), port);
	}
	struct virtq *vq = virtconsole_get_virtqueue(data, q_no);

	if (vq == NULL) {
		LOG_ERR("could not access virtqueue %u", q_no);
		return;
	}
	struct virtq_buf vqbuf[] = {{.addr = addr, .len = len}};

	if (virtq_add_buffer_chain(vq, vqbuf, 1, 0, recv_cb, cb_data, K_NO_WAIT)) {
		LOG_ERR("could not set up virtqueue %u for receiving", q_no);
		return;
	}
	virtio_notify_virtqueue(config->vdev, q_no);
}
#ifdef CONFIG_UART_VIRTIO_CONSOLE_F_MULTIPORT
static void virtconsole_control_tx_flush(void *priv, uint32_t len)
{
	struct virtconsole_data *data = priv;
	const struct device *dev = data->dev;
	const struct virtconsole_config *config = dev->config;
	struct _fifo_item_virtio_console_control *item;
	struct virtq *vq = virtconsole_get_virtqueue(data, VIRTQ_CONTROL_TX);

	if (vq == NULL) {
		LOG_ERR("could not access virtqueue 3");
		return;
	}
	int i = vq->free_desc_n;

	while ((i-- > 0) && (item = k_fifo_get(&data->tx_ctlfifo, K_NO_WAIT))) {
		struct virtq_buf vqbuf = {.addr = &item->msg, .len = sizeof(item->msg)};

		int ret = virtq_add_buffer_chain(vq, &vqbuf, 1, 1, virtconsole_control_tx_flush,
						 priv, K_NO_WAIT);

		if (ret) {
			LOG_ERR("could not send control message");
			return;
		}
		virtio_notify_virtqueue(config->vdev, VIRTQ_CONTROL_TX);
		item->pending = false;
	}
}

static void virtconsole_send_control_msg(const struct device *dev, uint32_t port, uint16_t event,
					 uint16_t value)
{
	const struct virtconsole_config *config = dev->config;
	struct virtconsole_data *data = dev->data;

	struct virtq *vq = virtconsole_get_virtqueue(data, VIRTQ_CONTROL_TX);

	if (vq == NULL) {
		LOG_ERR("could not access virtqueue 3");
		return;
	}
	struct _fifo_item_virtio_console_control *item = &(data->tx_ctlbuf[data->txctlcurrent]);
	struct _virtio_console_control *msg = &(item->msg);

	if (item->pending) {
		LOG_ERR("not enough free buffers for control message");
		return;
	}
	msg->port = sys_cpu_to_le32(port);
	msg->event = sys_cpu_to_le16(event);
	msg->value = sys_cpu_to_le16(value);
	struct virtq_buf vqbuf = {.addr = msg, .len = sizeof(*msg)};

	int ret = virtq_add_buffer_chain(vq, &vqbuf, 1, 1, virtconsole_control_tx_flush, data,
					 K_NO_WAIT);

	if (ret == -EBUSY) {
		/* put in FIFO to be sent later, mark buffer as occupied to prevent overwriting */
		k_fifo_put(&data->tx_ctlfifo, data->tx_ctlbuf + data->txctlcurrent);
		item->pending = true;
	} else if (ret == 0) {
		virtio_notify_virtqueue(config->vdev, VIRTQ_CONTROL_TX);
	} else {
		LOG_ERR("could not send control message");
		return;
	}
	data->txctlcurrent =
		(data->txctlcurrent + 1) % CONFIG_UART_VIRTIO_CONSOLE_TX_CONTROL_BUFSIZE;
}

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
static int virtconsole_tx_check(struct virtconsole_data *data, uint32_t *ports);
static void virtconsole_tx_done(void *opaque, uint32_t used_len);
#endif

/* Serialize port changes with the TX readiness check and submission. */
static void virtconsole_set_port(struct virtconsole_data *data, uint32_t port, bool enabled)
{
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	uint32_t ports;
	bool was_ready = false;
	bool now_ready = false;
	k_spinlock_key_t key = k_spin_lock(&data->txsl);
	bool tx_enabled = atomic_test_bit(&data->flags, TX_IRQ_ENABLED);

	if (tx_enabled) {
		was_ready = virtconsole_tx_check(data, &ports) == 0;
	}
	WRITE_BIT(data->console_ports, port, enabled);
	if (tx_enabled) {
		now_ready = virtconsole_tx_check(data, &ports) == 0;
	}
	k_spin_unlock(&data->txsl, key);

	/* Adding the first port or removing the last busy port can unblock TX. */
	if (!was_ready && now_ready) {
		virtconsole_tx_done(data, 0U);
	}
#else
	K_SPINLOCK(&data->txsl) {
		WRITE_BIT(data->console_ports, port, enabled);
	}
#endif
}

static void virtconsole_control_recv_cb(void *priv, uint32_t len)
{
	struct _ctl_cb_data *ctld = priv;
	struct virtconsole_data *data = ctld->data;

	for (int i = 0; i < CONFIG_UART_VIRTIO_CONSOLE_RX_CONTROL_BUFSIZE; i++) {
		if (data->rx_ctlbuf[i].port == UINT32_MAX) {
			continue;
		}
		data->rx_ctlbuf[i].port = sys_le32_to_cpu(data->rx_ctlbuf[i].port);
		data->rx_ctlbuf[i].event = sys_le16_to_cpu(data->rx_ctlbuf[i].event);
		data->rx_ctlbuf[i].value = sys_le16_to_cpu(data->rx_ctlbuf[i].value);

		switch (data->rx_ctlbuf[i].event) {
		case VIRTIO_CONSOLE_DEVICE_ADD:
			virtconsole_send_control_msg(
				data->dev, data->rx_ctlbuf[i].port, VIRTIO_CONSOLE_PORT_READY,
				(data->rx_ctlbuf[i].port) < VIRTIO_CONSOLE_MAX_PORTS);
			break;
		case VIRTIO_CONSOLE_DEVICE_REMOVE: {
			uint32_t port = data->rx_ctlbuf[i].port;

			if (port < VIRTIO_CONSOLE_MAX_PORTS) {
				virtconsole_set_port(data, port, false);
			}
			break;
		}
		case VIRTIO_CONSOLE_CONSOLE_PORT: {
			uint32_t port = data->rx_ctlbuf[i].port;

			if (port >= VIRTIO_CONSOLE_MAX_PORTS) {
				LOG_WRN("device requested invalid console port %u", port);
				break;
			}

			virtconsole_set_port(data, port, true);
			virtconsole_send_control_msg(data->dev, port, VIRTIO_CONSOLE_PORT_OPEN, 1);

			if (atomic_test_bit(&data->flags, RX_IRQ_ENABLED)) {
				if (!atomic_test_bit(&(data->rx_started), port)) {
					uint16_t q_no = PORT_TO_RX_VQ_IDX(port);

					virtconsole_recv_setup(data->dev, q_no,
							       data->rxbuf + data->rxcurrent,
							       sizeof(char), virtconsole_recv_cb,
							       data->rx_cb_data + port);
				}
			}
			break;
		}
		case VIRTIO_CONSOLE_RESIZE:
			/* Terminal sizes are not supported by Zephyr and the */
			/* VIRTIO_CONSOLE_F_SIZE feature was not enabled */
			LOG_WRN("device tried to set console size");
			break;
		case VIRTIO_CONSOLE_PORT_OPEN:
			LOG_INF("port %u is ready", data->rx_ctlbuf[i].port);
			break;
		case VIRTIO_CONSOLE_PORT_NAME:
			LOG_INF("port %u is named \"%.*s\"", data->rx_ctlbuf[i].port,
				(int)ARRAY_SIZE(data->rx_ctlbuf[i].name), data->rx_ctlbuf[i].name);
			break;
		default:
			break;
		}
		data->rx_ctlbuf[i].port = UINT32_MAX;
		memset(&(data->rx_ctlbuf[i].name), 0, ARRAY_SIZE(data->rx_ctlbuf[i].name));
	}
	virtconsole_recv_setup(data->dev, VIRTQ_CONTROL_RX, &data->rx_ctlbuf[ctld->buf_no],
			       sizeof(struct _virtio_console_control), virtconsole_control_recv_cb,
			       ctld);
}
#endif
static int virtconsole_poll_in(const struct device *dev, unsigned char *c)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct virtconsole_data *data = dev->data;
	int ready = -1;
	uint32_t port = 0U;

#ifdef CONFIG_UART_VIRTIO_CONSOLE_F_MULTIPORT
	k_spinlock_key_t key = k_spin_lock(&data->txsl);
	uint32_t ports = data->console_ports;

	k_spin_unlock(&data->txsl, key);
#else
	uint32_t ports = BIT(0);
#endif

	for (; ports != 0U; ports &= ports - 1U) {
		port = find_lsb_set(ports) - 1U;
		uint16_t q_no = PORT_TO_RX_VQ_IDX(port);

		if (!atomic_test_bit(&(data->rx_started), port)) {
			virtconsole_recv_setup(dev, q_no, data->rxbuf + data->rxcurrent,
					       sizeof(char), virtconsole_recv_cb,
					       data->rx_cb_data + port);
		}
		if (atomic_test_and_clear_bit(&(data->rx_ready), port)) {
			ready = q_no;
			break;
		}
	}
	if (ready == -1) {
		return -1;
	}
	if (c) {
		*c = data->rxbuf[data->rxcurrent];
	}
	data->rxcurrent = (data->rxcurrent + 1) % CONFIG_UART_VIRTIO_CONSOLE_RX_BUFSIZE;
	virtconsole_recv_setup(dev, ready, data->rxbuf + data->rxcurrent, sizeof(char),
			       virtconsole_recv_cb, data->rx_cb_data + port);
	return 0;
}

/* The caller holds txsl to keep the selected ports stable through submission. */
static int virtconsole_tx_check(struct virtconsole_data *data, uint32_t *ports)
{
#ifdef CONFIG_UART_VIRTIO_CONSOLE_F_MULTIPORT
	*ports = data->console_ports;
#else
	*ports = BIT(0);
#endif

	if (*ports == 0U) {
		return -ENODEV;
	}

	for (uint32_t mask = *ports; mask != 0U; mask &= mask - 1U) {
		uint32_t port = find_lsb_set(mask) - 1U;
		struct virtq *vq = virtconsole_get_virtqueue(data, PORT_TO_TX_VQ_IDX(port));

		if (vq == NULL) {
			return -ENODEV;
		}

		if (!z_virtq_poll_tx_ready(vq)) {
			return -EBUSY;
		}
	}

	return 0;
}

static int virtconsole_try_send(struct virtconsole_data *data, unsigned char c)
{
	const struct virtconsole_config *config = data->dev->config;
	uint32_t ports;
	k_spinlock_key_t key = k_spin_lock(&data->txsl);
	int ret = virtconsole_tx_check(data, &ports);

	if (ret != 0) {
		k_spin_unlock(&data->txsl, key);
		return ret;
	}

	struct virtq_buf buf = {.addr = &data->txbuf[data->txcurrent], .len = sizeof(c)};

	data->txbuf[data->txcurrent] = c;
	for (; ports != 0U; ports &= ports - 1U) {
		uint32_t port = find_lsb_set(ports) - 1U;
		uint16_t q_no = PORT_TO_TX_VQ_IDX(port);

		z_virtq_poll_tx_submit(&data->vqs[q_no], &buf);
		virtio_notify_virtqueue(config->vdev, q_no);
	}
	data->txcurrent = (data->txcurrent + 1U) % CONFIG_UART_VIRTIO_CONSOLE_TX_BUFSIZE;
	k_spin_unlock(&data->txsl, key);
	return 0;
}

static void virtconsole_poll_out(const struct device *dev, unsigned char c)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct virtconsole_data *data = dev->data;

	for (;;) {
		int ret = virtconsole_try_send(data, c);

		if ((ret != -EBUSY) || k_is_in_isr()) {
			return;
		}

		/* Do not enter the scheduler with interrupts or preemption disabled. */
		if (IS_ENABLED(CONFIG_MULTITHREADING) && k_can_yield() &&
		    (k_is_preempt_thread() != 0)) {
			k_yield();
		} else {
			arch_nop();
		}
	}
}

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
static int virtconsole_fifo_fill(const struct device *dev, const uint8_t *tx_data, int size)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct virtconsole_data *data = dev->data;
	int sent = 0;

	for (; sent < size; sent++) {
		if (virtconsole_try_send(data, tx_data[sent]) != 0) {
			break;
		}
	}
	return sent;
}

static int virtconsole_fifo_read(const struct device *dev, uint8_t *rx_data, const int size)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	int i = 0;

	for (; i < size; i++) {
		if (virtconsole_poll_in(dev, rx_data + i) == -1) {
			break;
		}
	}
	return i;
}

static void virtconsole_tx_done(void *opaque, uint32_t used_len)
{
	struct virtconsole_data *data = opaque;

	ARG_UNUSED(used_len);
	if (atomic_test_bit(&data->flags, TX_IRQ_ENABLED)) {
		virtconsole_notify_irq(data);
	}
}

static void virtconsole_irq_tx_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct virtconsole_data *data = dev->data;

	if (!atomic_test_and_set_bit(&data->flags, TX_IRQ_ENABLED)) {
		virtconsole_notify_irq(data);
	}
}

static void virtconsole_irq_tx_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct virtconsole_data *data = dev->data;

	atomic_clear_bit(&data->flags, TX_IRQ_ENABLED);
}

static int virtconsole_tx_status(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct virtconsole_data *data = dev->data;
	uint32_t ports;
	k_spinlock_key_t key = k_spin_lock(&data->txsl);
	int ret = virtconsole_tx_check(data, &ports);

	k_spin_unlock(&data->txsl, key);
	return ret;
}

static int virtconsole_irq_tx_complete(const struct device *dev)
{
	/* With no console ports, TX is idle but cannot accept a new byte. */
	return virtconsole_tx_status(dev) != -EBUSY;
}

static int virtconsole_irq_tx_ready(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct virtconsole_data *data = dev->data;

	if (!atomic_test_bit(&data->flags, TX_IRQ_ENABLED)) {
		return 0;
	}

	return virtconsole_tx_status(dev) == 0;
}

static void virtconsole_irq_rx_enable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct virtconsole_data *data = dev->data;

	/* Start receiving characters immediately */
	virtconsole_poll_in(dev, NULL);
	atomic_set_bit(&data->flags, RX_IRQ_ENABLED);
	virtconsole_notify_irq(data);
}
static int virtconsole_irq_rx_ready(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct virtconsole_data *data = dev->data;

	/* True if any port has characters ready to read */
	return atomic_get(&(data->rx_ready));
}
static int virtconsole_irq_is_pending(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct virtconsole_data *data = dev->data;

	if (atomic_test_bit(&data->flags, RX_IRQ_ENABLED) && (virtconsole_irq_rx_ready(dev) != 0)) {
		return 1;
	}

	return virtconsole_irq_tx_ready(dev);
}
static void virtconsole_irq_callback_set(const struct device *dev, uart_irq_callback_user_data_t cb,
					 void *user_data)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct virtconsole_data *data = dev->data;

	data->irq_cb = cb;
	data->irq_cb_data = user_data;
}
#endif

static int virtconsole_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct virtconsole_config *config = dev->config;
	struct virtconsole_data *data = dev->data;

	data->dev = dev;
	for (int i = 0; i < ARRAY_SIZE(data->rx_cb_data); i++) {
		data->rx_cb_data[i].data = data;
		data->rx_cb_data[i].port = i;
	}
	size_t devcfg_len;
	size_t n_queues = 2;

	__maybe_unused bool multiport =
		virtio_read_device_feature_bit(config->vdev, VIRTIO_CONSOLE_F_MULTIPORT);

	data->virtio_devcfg = virtio_get_device_specific_config(config->vdev, &devcfg_len);

	if (data->virtio_devcfg == NULL) {
		LOG_WRN("could not get device-specific config");
#ifdef CONFIG_UART_VIRTIO_CONSOLE_F_MULTIPORT
		LOG_WRN("disabling multiport feature");
		multiport = false;
#endif
	}
#ifdef CONFIG_UART_VIRTIO_CONSOLE_F_MULTIPORT
	if (multiport &&
	    devcfg_len < offsetof(struct _virtio_console_config, max_nr_ports) +
			  sizeof(data->virtio_devcfg->max_nr_ports)) {
		LOG_WRN("device-specific config too short for multiport");
		multiport = false;
	}

	if (multiport) {
		if (virtio_write_driver_feature_bit(config->vdev, VIRTIO_CONSOLE_F_MULTIPORT, 1)) {
			multiport = false;
			LOG_WRN("could not enable multiport feature");
		}
	}
#endif
	int ret = virtio_commit_feature_bits(config->vdev);

	if (ret) {
		LOG_ERR("could not commit feature bits");
		return ret;
	}
#ifdef CONFIG_UART_VIRTIO_CONSOLE_F_MULTIPORT
	if (multiport) {
		n_queues = (sys_le16_to_cpu(data->virtio_devcfg->max_nr_ports) + 1) * 2;
		/* ports beyond VIRTIO_CONSOLE_MAX_PORTS are not used */
		n_queues = MIN(n_queues, VIRTIO_CONSOLE_NUM_VIRTQUEUES);
	} else {
		/* If the multiport feature is off, use the default */
		data->console_ports = 1; /* Enable port 0 */
	}
#endif
	ret = virtio_init_virtqueues(config->vdev, data->vqs, n_queues);

	if (ret) {
		LOG_ERR("error initializing virtqueues!");
		return ret;
	}
	for (size_t i = 0; i < n_queues; i++) {
		if (data->vqs[i].num < VIRTIO_CONSOLE_VIRTQUEUE_SIZE(i)) {
			LOG_ERR("virtqueue %zu is too small", i);
			return -ENOTSUP;
		}
	}
	data->n_vqs = n_queues;
	for (uint16_t q_no = VIRTQ_TX; q_no < n_queues; q_no += 2U) {
		if (q_no == VIRTQ_CONTROL_TX) {
			continue;
		}
		struct virtq *vq = virtconsole_get_virtqueue(data, q_no);

		if (vq == NULL) {
			return -ENODEV;
		}

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
		ret = z_virtq_poll_tx_init(vq, virtconsole_tx_done, data);
#else
		ret = z_virtq_poll_tx_init(vq, NULL, NULL);
#endif
		if (ret != 0) {
			return ret;
		}
	}
	virtio_finalize_init(config->vdev);
#ifdef CONFIG_UART_VIRTIO_CONSOLE_F_MULTIPORT
	if (multiport) {
		k_fifo_init(&data->tx_ctlfifo);
		for (int i = 0; i < CONFIG_UART_VIRTIO_CONSOLE_RX_CONTROL_BUFSIZE; i++) {
			data->ctl_cb_data[i].data = data;
			data->ctl_cb_data[i].buf_no = i;
			data->rx_ctlbuf[i].port = UINT32_MAX;
			virtconsole_recv_setup(data->dev, VIRTQ_CONTROL_RX, &data->rx_ctlbuf[i],
					       sizeof(struct _virtio_console_control),
					       virtconsole_control_recv_cb, &data->ctl_cb_data[i]);
		}
		virtconsole_send_control_msg(dev, 0, VIRTIO_CONSOLE_DEVICE_READY, 1);
	}
#endif
	return 0;
}

static DEVICE_API(uart, virtconsole_api) = {
	.poll_in = virtconsole_poll_in,
	.poll_out = virtconsole_poll_out,
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	.fifo_fill = virtconsole_fifo_fill,
	.fifo_read = virtconsole_fifo_read,
	.irq_tx_enable = virtconsole_irq_tx_enable,
	.irq_tx_disable = virtconsole_irq_tx_disable,
	.irq_tx_ready = virtconsole_irq_tx_ready,
	.irq_tx_complete = virtconsole_irq_tx_complete,
	.irq_rx_enable = virtconsole_irq_rx_enable,
	.irq_rx_ready = virtconsole_irq_rx_ready,
	.irq_is_pending = virtconsole_irq_is_pending,
	.irq_callback_set = virtconsole_irq_callback_set,
#endif
};

#define VIRTIO_CONSOLE_VIRTQUEUE_STORAGE(q, inst)                                                  \
	VIRTQ_STORAGE_DEFINE(virtconsole_vq_##inst##_##q, VIRTIO_CONSOLE_VIRTQUEUE_SIZE(q))

#define VIRTIO_CONSOLE_VIRTQUEUE_INIT(q, inst)                                                     \
	VIRTQ_INITIALIZER(virtconsole_vq_##inst##_##q, VIRTIO_CONSOLE_VIRTQUEUE_SIZE(q))

#define VIRTIO_CONSOLE_DEFINE(inst)                                                                \
	LISTIFY(VIRTIO_CONSOLE_NUM_VIRTQUEUES, VIRTIO_CONSOLE_VIRTQUEUE_STORAGE, (;), inst);       \
	static struct virtconsole_data virtconsole_data_##inst = {                                 \
		.vqs = {                                                                           \
			LISTIFY(VIRTIO_CONSOLE_NUM_VIRTQUEUES, VIRTIO_CONSOLE_VIRTQUEUE_INIT,      \
				(,), inst)                                                         \
		},                                                                                 \
	};                                                                                         \
	static const struct virtconsole_config virtconsole_config_##inst = {                       \
		.vdev = DEVICE_DT_GET(DT_PARENT(DT_DRV_INST(inst))),                               \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(inst, virtconsole_init, NULL, &virtconsole_data_##inst,              \
			      &virtconsole_config_##inst, POST_KERNEL,                             \
			      CONFIG_SERIAL_INIT_PRIORITY, &virtconsole_api);

DT_INST_FOREACH_STATUS_OKAY(VIRTIO_CONSOLE_DEFINE)
