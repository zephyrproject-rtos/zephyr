/*
 * Copyright (c) 2026 Chrispine Tinega <dev@chrispinetinega.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Remoteproc control messages for a TI K3 remote core.
 *
 * TI's Linux kernel stops a K3 remote core by sending RP_MBOX_SHUTDOWN over
 * the mailbox, then waits 3 s for RP_MBOX_SHUTDOWN_ACK before it asserts the
 * core's reset. Without the ACK the stop fails, and Linux has already removed
 * the rpmsg devices by then.
 *
 * This driver sits between the application and the IPM device that carries
 * the mailbox. It answers the request and halts the core, and passes every
 * other message through, so the application uses it as its IPM device and
 * needs no TI-specific code.
 *
 * With CONFIG_IPM_TI_K3_RPROC_HOST_REBOOT it also provides sys_arch_reboot(),
 * which asks the host to restart this core with RP_MBOX_CRASH.
 */

#define DT_DRV_COMPAT ti_k3_rproc_ipm

#include <zephyr/device.h>
#include <zephyr/drivers/ipm.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_ctrl.h>

LOG_MODULE_REGISTER(ipm_ti_k3_rproc, CONFIG_IPM_LOG_LEVEL);

/* From TI's omap_remoteproc.h, which its K3 remoteproc drivers share. */
#define RP_MBOX_CRASH        0xFFFFFF02U
#define RP_MBOX_ECHO_REQUEST 0xFFFFFF03U
#define RP_MBOX_ECHO_REPLY   0xFFFFFF04U
#define RP_MBOX_SHUTDOWN     0xFFFFFF14U
#define RP_MBOX_SHUTDOWN_ACK 0xFFFFFF15U

struct ipm_ti_k3_rproc_config {
	const struct device *parent;
};

struct ipm_ti_k3_rproc_data {
	ipm_callback_t callback;
	void *user_data;
};

/*
 * After the ACK, TI's kernel polls the core's status for 2 ms and resets it
 * only once it reports WFI; otherwise the stop fails with -ETIMEDOUT. So the
 * core must halt in WFI, which k_fatal_halt() does not do: its default spins.
 */
static FUNC_NORETURN void halt_for_host_reset(void)
{
	(void)irq_lock();
	for (;;) {
		__asm__ volatile("wfi");
	}
}

static void ipm_ti_k3_rproc_callback(const struct device *parent, void *user_data, uint32_t id,
				     volatile void *msg)
{
	const struct device *dev = user_data;
	struct ipm_ti_k3_rproc_data *data = dev->data;
	uint32_t resp;

	if (msg != NULL) {
		switch (*(volatile uint32_t *)msg) {
		case RP_MBOX_SHUTDOWN:
			resp = RP_MBOX_SHUTDOWN_ACK;

			if (ipm_send(parent, 0, id, &resp, sizeof(resp)) == 0) {
				/*
				 * The host tears down the vrings and resets this core
				 * once it has the ACK, so nothing more may run.
				 */
				halt_for_host_reset();
			}
			LOG_ERR("could not acknowledge the host's shutdown request");
			return;
		case RP_MBOX_ECHO_REQUEST:
			resp = RP_MBOX_ECHO_REPLY;

			if (ipm_send(parent, 0, id, &resp, sizeof(resp)) != 0) {
				LOG_WRN("could not reply to host's echo request");
			}
			/*
			 * Echo requests are in-band signals not meant for the
			 * user application so return here instead of continuing
			 * and forwarding the message
			 */
			return;
		default:
			break;
		}
	}

	if (data->callback != NULL) {
		data->callback(dev, data->user_data, id, msg);
	}
}

static int ipm_ti_k3_rproc_send(const struct device *dev, int wait, uint32_t id, const void *msg,
				int size)
{
	const struct ipm_ti_k3_rproc_config *config = dev->config;

	return ipm_send(config->parent, wait, id, msg, size);
}

static void ipm_ti_k3_rproc_register_callback(const struct device *dev, ipm_callback_t cb,
					      void *user_data)
{
	struct ipm_ti_k3_rproc_data *data = dev->data;

	data->callback = cb;
	data->user_data = user_data;
}

static int ipm_ti_k3_rproc_max_data_size_get(const struct device *dev)
{
	const struct ipm_ti_k3_rproc_config *config = dev->config;

	return ipm_max_data_size_get(config->parent);
}

static uint32_t ipm_ti_k3_rproc_max_id_val_get(const struct device *dev)
{
	const struct ipm_ti_k3_rproc_config *config = dev->config;

	return ipm_max_id_val_get(config->parent);
}

#ifdef CONFIG_IPM_TI_K3_RPROC_HOST_REBOOT

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) <= 1,
	     "only one host can be asked to reboot this core");

/*
 * The IPM device the reboot request goes out on. It is set only while the
 * application has the mailbox enabled through this driver, so the request is
 * never sent on a device that is not ready or not set up.
 */
static const struct device *host_reboot_ipm;

/*
 * The reset request that the architecture's sys_arch_reboot() makes does not
 * reset a K3 remote core, so the host is asked to do it. The mailbox FIFO can
 * be briefly full of vring kicks, so the send is retried for up to 10 ms. If
 * the request cannot be sent, the core still halts.
 */
void sys_arch_reboot(int type)
{
	const struct device *ipm = host_reboot_ipm;
	uint32_t crash = RP_MBOX_CRASH;
	int ret = -ENODEV;

	ARG_UNUSED(type);

	LOG_PANIC();

	if (ipm != NULL) {
		for (int i = 0; i < 100; i++) {
			ret = ipm_send(ipm, 0, 0, &crash, sizeof(crash));
			if (ret != -EBUSY) {
				break;
			}
			k_busy_wait(100);
		}
	}

	if (ret == 0) {
		LOG_ERR("asked the host to reboot this core");
	} else {
		LOG_ERR("could not ask the host to reboot this core (%d)", ret);
	}

	halt_for_host_reset();
}

#endif /* CONFIG_IPM_TI_K3_RPROC_HOST_REBOOT */

static int ipm_ti_k3_rproc_set_enabled(const struct device *dev, int enable)
{
	const struct ipm_ti_k3_rproc_config *config = dev->config;
	int ret;

	ret = ipm_set_enabled(config->parent, enable);

#ifdef CONFIG_IPM_TI_K3_RPROC_HOST_REBOOT
	if (ret == 0) {
		host_reboot_ipm = enable ? config->parent : NULL;
	}
#endif

	return ret;
}

static int ipm_ti_k3_rproc_init(const struct device *dev)
{
	const struct ipm_ti_k3_rproc_config *config = dev->config;

	if (!device_is_ready(config->parent)) {
		LOG_ERR("IPM device %s is not ready", config->parent->name);
		return -ENODEV;
	}

	ipm_register_callback(config->parent, ipm_ti_k3_rproc_callback, (void *)dev);

	return 0;
}

static DEVICE_API(ipm, ipm_ti_k3_rproc_api) = {
	.send = ipm_ti_k3_rproc_send,
	.register_callback = ipm_ti_k3_rproc_register_callback,
	.max_data_size_get = ipm_ti_k3_rproc_max_data_size_get,
	.max_id_val_get = ipm_ti_k3_rproc_max_id_val_get,
	.set_enabled = ipm_ti_k3_rproc_set_enabled,
};

#define IPM_TI_K3_RPROC_DEFINE(n)                                                                  \
	static struct ipm_ti_k3_rproc_data ipm_ti_k3_rproc_data_##n;                               \
	static const struct ipm_ti_k3_rproc_config ipm_ti_k3_rproc_config_##n = {                  \
		.parent = DEVICE_DT_GET(DT_INST_PHANDLE(n, ipm_node)),                             \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, ipm_ti_k3_rproc_init, NULL, &ipm_ti_k3_rproc_data_##n,            \
			      &ipm_ti_k3_rproc_config_##n, POST_KERNEL,                            \
			      CONFIG_IPM_TI_K3_RPROC_INIT_PRIORITY, &ipm_ti_k3_rproc_api);

DT_INST_FOREACH_STATUS_OKAY(IPM_TI_K3_RPROC_DEFINE)
