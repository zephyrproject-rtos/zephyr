/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>

#include "qcr373_wifi.h"
#include "wifi_mgmr.h"

#define WIFI_IRQ DT_IRQ_BY_NAME(DT_NODELABEL(wifi0), wifi, irq)
#define WIFI_IRQ_PRIO DT_IRQ_BY_NAME(DT_NODELABEL(wifi0), wifi, priority)

LOG_MODULE_REGISTER(qcr373_wifi_startup, CONFIG_WIFI_LOG_LEVEL);

extern void wifi_main(void *param);
extern void interrupt0_handler(void);
extern int _fhost_init(void);
extern int _wifi_mgmr_task_start(void);

static K_THREAD_STACK_DEFINE(wifi_stack, 8192);
static struct k_thread wifi_thread;
static atomic_t macsw_ready;
static atomic_t manager_ready;
static K_SEM_DEFINE(macsw_startup, 0, 1);
static K_SEM_DEFINE(fhost_startup, 0, 1);
static K_SEM_DEFINE(manager_startup, 0, 1);
static K_SEM_DEFINE(wifi_wake, 0, 1);

static void qcr373_wifi_isr(const void *arg)
{
	ARG_UNUSED(arg);
	interrupt0_handler();
}

static void qcr373_macsw_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);
	wifi_main(NULL);
}

void wifi_task_suspend(void)
{
	if (atomic_cas(&macsw_ready, 0, 1)) {
		k_sem_give(&macsw_startup);
	}
	k_sem_take(&wifi_wake, K_FOREVER);
}

void wifi_task_resume(bool isr)
{
	ARG_UNUSED(isr);
	k_sem_give(&wifi_wake);
}

uint32_t wifi_sys_now_ms(bool isr)
{
	ARG_UNUSED(isr);
	return k_uptime_get_32();
}

int macsw_platform_get_time_us(uint64_t *time_us)
{
	*time_us = k_cyc_to_us_floor64(k_cycle_get_64());
	return 0;
}

/* The Zephyr build keeps the MACSW deep-sleep resume path disabled. */
int hal_macsw_lp_get_resume_wifi(void)
{
	return 0;
}

void hal_macsw_lp_clear_resume_wifi(void)
{
}

int hal_macsw_lp_is_wake_by_traffic(void)
{
	return 0;
}

int hal_macsw_lp_is_wake_by_ap_existence_check(void)
{
	return 0;
}

int hal_macsw_lp_is_wake_by_ap_disconnected(void)
{
	return 0;
}

bool wifi_verbosity_enabled(uint8_t severity)
{
	ARG_UNUSED(severity);
	return false;
}

void wifi_syslog(int priority, const char *fmt, ...)
{
	ARG_UNUSED(priority);
	ARG_UNUSED(fmt);
}

bool wifi_mgmr_is_ready(void)
{
	return atomic_get(&manager_ready) != 0;
}

void qcr373_wifi_startup_event(int code)
{
	if (code == CODE_WIFI_ON_INIT_DONE_SYS) {
		k_sem_give(&fhost_startup);
	} else if (code == CODE_WIFI_ON_MGMR_DONE_SYS) {
		atomic_set(&manager_ready, 1);
		k_sem_give(&manager_startup);
	}
}

static int qcr373_wifi_start(void)
{
	if (!device_is_ready(DEVICE_DT_GET(DT_NODELABEL(wifi0)))) {
		return -ENODEV;
	}
	IRQ_CONNECT(WIFI_IRQ, WIFI_IRQ_PRIO, qcr373_wifi_isr, NULL, 0);
	irq_enable(WIFI_IRQ);

	k_thread_create(&wifi_thread, wifi_stack, K_THREAD_STACK_SIZEOF(wifi_stack),
			qcr373_macsw_thread, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	if (k_sem_take(&macsw_startup, K_SECONDS(2)) != 0) {
		irq_disable(WIFI_IRQ);
		LOG_ERR("MACSW startup timed out");
		return -ETIMEDOUT;
	}
	if (_fhost_init() != 0) {
		LOG_ERR("FHOST initialization failed");
		return -EIO;
	}
	if (k_sem_take(&fhost_startup, K_SECONDS(2)) != 0) {
		LOG_ERR("FHOST startup timed out");
		return -ETIMEDOUT;
	}
	if (_wifi_mgmr_task_start() != 0) {
		LOG_ERR("Wi-Fi manager initialization failed");
		return -EIO;
	}
	if (k_sem_take(&manager_startup, K_SECONDS(2)) != 0) {
		LOG_ERR("Wi-Fi manager startup timed out");
		return -ETIMEDOUT;
	}
	return 0;
}

/* FHOST binds its virtual interfaces to the initialized Zephyr interfaces. */
SYS_INIT(qcr373_wifi_start, APPLICATION, 0);
