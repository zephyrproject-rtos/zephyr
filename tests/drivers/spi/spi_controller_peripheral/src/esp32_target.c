/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#if defined(CONFIG_ESP32_SPI_TARGET) && defined(CONFIG_SPI_ASYNC)

#define TARGET_FRAME_SIZE 64
#define LARGE_FRAME_SIZE  MAX(TARGET_FRAME_SIZE, MIN(CONFIG_SPI_ESP32_DMA_BUF_SIZE, 257))
#define TEST_OPERATION    (SPI_WORD_SET(8) | SPI_TRANSFER_LSB)

struct target_packet {
	struct spi_config config;
	struct spi_buf buf;
	struct spi_buf_set set;
	struct k_sem done;
	atomic_t calls;
	int status;
	uint8_t rx[LARGE_FRAME_SIZE];
};

static const struct device *target_device(void)
{
	return DEVICE_DT_GET(DT_NODELABEL(dut_spis));
}

static void packet_init(struct target_packet *packet, size_t len)
{
	memset(packet, 0, sizeof(*packet));
	packet->config.operation = SPI_OP_MODE_PERIPHERAL | TEST_OPERATION;
	packet->config.frequency = DT_PROP(DT_NODELABEL(dut_spi_dt), spi_max_frequency);
	packet->config.peripheral = DT_PROP_OR(DT_PATH(zephyr_user), peripheral_cs, 0);
	packet->buf = (struct spi_buf){.buf = packet->rx, .len = len};
	packet->set = (struct spi_buf_set){.buffers = &packet->buf, .count = 1};
	memset(packet->rx, 0xa5, sizeof(packet->rx));
	k_sem_init(&packet->done, 0, 1);
}

static void target_callback(const struct device *dev, int status, void *userdata)
{
	struct target_packet *packet = userdata;

	ARG_UNUSED(dev);
	packet->status = status;
	atomic_inc(&packet->calls);
	k_sem_give(&packet->done);
}

static int packet_arm(struct target_packet *packet)
{
	return spi_transceive_cb(target_device(), &packet->config, NULL, &packet->set,
				 target_callback, packet);
}

static int controller_write(size_t len)
{
	static const struct spi_dt_spec controller =
		SPI_DT_SPEC_GET(DT_NODELABEL(dut_spi_dt), TEST_OPERATION);
	static uint8_t tx[LARGE_FRAME_SIZE];
	struct spi_buf buf = {.buf = tx, .len = len};
	struct spi_buf_set set = {.buffers = &buf, .count = 1};

	for (size_t i = 0; i < len; i++) {
		tx[i] = (uint8_t)i;
	}
	return spi_write_dt(&controller, &set);
}

static void packet_check(struct target_packet *packet, size_t len)
{
	zassert_ok(k_sem_take(&packet->done, K_SECONDS(2)));
	zassert_equal(packet->status, len);
	zassert_equal(atomic_get(&packet->calls), 1);
	for (size_t i = 0; i < len; i++) {
		zassert_equal(packet->rx[i], (uint8_t)i, "RX byte %zu", i);
	}
	for (size_t i = len; i < packet->buf.len; i++) {
		zassert_equal(packet->rx[i], 0xa5, "RX tail byte %zu overwritten", i);
	}
}

ZTEST(spi_esp32_target, test_frame_capacity)
{
	static struct target_packet packet;

	packet_init(&packet, TARGET_FRAME_SIZE);
	zassert_ok(packet_arm(&packet));
	zassert_ok(controller_write(TARGET_FRAME_SIZE));
	packet_check(&packet, TARGET_FRAME_SIZE);

	if (DT_PROP_OR(DT_NODELABEL(dut_spis), dma_enabled, false) &&
	    CONFIG_SPI_ESP32_DMA_BUF_SIZE > TARGET_FRAME_SIZE) {
		packet_init(&packet, LARGE_FRAME_SIZE);
		zassert_ok(packet_arm(&packet));
		zassert_ok(controller_write(LARGE_FRAME_SIZE));
		packet_check(&packet, LARGE_FRAME_SIZE);
	}
}

ZTEST(spi_esp32_target, test_early_cs_recovery)
{
	static struct target_packet packet;

	for (size_t i = 0; i < 16; i++) {
		packet_init(&packet, TARGET_FRAME_SIZE);
		zassert_ok(packet_arm(&packet));
		zassert_ok(controller_write(17));
		packet_check(&packet, 17);
		packet_init(&packet, TARGET_FRAME_SIZE);
		zassert_ok(packet_arm(&packet));
		zassert_ok(controller_write(TARGET_FRAME_SIZE));
		packet_check(&packet, TARGET_FRAME_SIZE);
	}
}

ZTEST(spi_esp32_target, test_async_cancel_recovery)
{
	static struct target_packet packet;

	for (size_t i = 0; i < 16; i++) {
		packet_init(&packet, TARGET_FRAME_SIZE);
		if ((i % 2) != 0) {
			packet.config.operation |= SPI_LOCK_ON;
		}
		zassert_ok(packet_arm(&packet));
		zassert_ok(spi_release(target_device(), &packet.config));
		zassert_ok(k_sem_take(&packet.done, K_SECONDS(2)));
		zassert_equal(packet.status, -ECANCELED);
		zassert_ok(spi_release(target_device(), &packet.config));
		zassert_equal(atomic_get(&packet.calls), 1);
		packet_init(&packet, TARGET_FRAME_SIZE);
		zassert_ok(packet_arm(&packet));
		zassert_ok(controller_write(TARGET_FRAME_SIZE));
		packet_check(&packet, TARGET_FRAME_SIZE);
	}
}

struct callback_rearm {
	struct target_packet *next;
	const struct spi_config *config;
	struct k_sem done;
	int status;
	int arm_status;
};

static void rearm_callback(const struct device *dev, int status, void *userdata)
{
	struct callback_rearm *rearm = userdata;

	rearm->status = status;
	rearm->arm_status = spi_transceive_cb(dev, rearm->config, NULL, &rearm->next->set,
					      target_callback, rearm->next);
	k_sem_give(&rearm->done);
}

ZTEST(spi_esp32_target, test_cancel_callback_rearm)
{
	static struct target_packet first;
	static struct target_packet next;
	struct callback_rearm rearm = {.next = &next};

	k_sem_init(&rearm.done, 0, 1);
	packet_init(&first, TARGET_FRAME_SIZE);
	packet_init(&next, TARGET_FRAME_SIZE);
	rearm.config = &next.config;
	zassert_ok(spi_transceive_cb(target_device(), &first.config, NULL, &first.set,
				     rearm_callback, &rearm));
	zassert_ok(spi_release(target_device(), &first.config));
	zassert_ok(k_sem_take(&rearm.done, K_SECONDS(2)));
	zassert_equal(rearm.status, -ECANCELED);
	zassert_ok(rearm.arm_status);
	zassert_ok(controller_write(TARGET_FRAME_SIZE));
	packet_check(&next, TARGET_FRAME_SIZE);
}

ZTEST(spi_esp32_target, test_locked_callback_rearm)
{
	static struct target_packet first;
	static struct target_packet next;
	struct callback_rearm rearm = {.next = &next};

	k_sem_init(&rearm.done, 0, 1);
	packet_init(&first, TARGET_FRAME_SIZE);
	packet_init(&next, TARGET_FRAME_SIZE);
	first.config.operation |= SPI_LOCK_ON;
	rearm.config = &first.config;
	zassert_ok(spi_transceive_cb(target_device(), &first.config, NULL, &first.set,
				     rearm_callback, &rearm));
	zassert_ok(controller_write(TARGET_FRAME_SIZE));
	zassert_ok(k_sem_take(&rearm.done, K_SECONDS(2)));
	zassert_equal(rearm.status, TARGET_FRAME_SIZE);
	zassert_ok(rearm.arm_status);
	zassert_ok(controller_write(TARGET_FRAME_SIZE));
	packet_check(&next, TARGET_FRAME_SIZE);
	zassert_ok(spi_release(target_device(), &first.config));
}

struct sync_retry {
	struct target_packet packet;
	struct k_sem started;
	struct k_sem done;
	int first_status;
	int retry_status;
};

static void sync_retry_thread(void *arg, void *unused1, void *unused2)
{
	struct sync_retry *retry = arg;

	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);
	k_sem_give(&retry->started);
	retry->first_status = spi_read(target_device(), &retry->packet.config, &retry->packet.set);
	retry->retry_status = spi_read(target_device(), &retry->packet.config, &retry->packet.set);
	k_sem_give(&retry->done);
}

struct competing_request {
	struct target_packet packet;
	struct k_sem accepted;
	int status;
};

static void competing_thread(void *arg, void *unused1, void *unused2)
{
	struct competing_request *request = arg;

	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);
	request->status = packet_arm(&request->packet);
	k_sem_give(&request->accepted);
}

ZTEST(spi_esp32_target, test_sync_cancel_retry_ownership)
{
	static K_THREAD_STACK_DEFINE(retry_stack, 2048);
	static K_THREAD_STACK_DEFINE(competing_stack, 2048);
	static struct k_thread retry_worker;
	static struct k_thread competing_worker;
	static struct sync_retry retry;
	static struct competing_request competitor;
	int old_priority = k_thread_priority_get(k_current_get());
	int accepted;

	if (IS_ENABLED(CONFIG_SMP)) {
		ztest_test_skip();
		return;
	}
	packet_init(&retry.packet, TARGET_FRAME_SIZE);
	packet_init(&competitor.packet, TARGET_FRAME_SIZE);
	k_sem_init(&retry.started, 0, 1);
	k_sem_init(&retry.done, 0, 1);
	k_sem_init(&competitor.accepted, 0, 1);
	k_thread_priority_set(k_current_get(), 5);
	k_thread_create(&retry_worker, retry_stack, K_THREAD_STACK_SIZEOF(retry_stack),
			sync_retry_thread, &retry, NULL, NULL, 0, 0, K_NO_WAIT);
	zassert_ok(k_sem_take(&retry.started, K_SECONDS(2)));
	zassert_ok(spi_release(target_device(), &retry.packet.config));
	k_thread_create(&competing_worker, competing_stack, K_THREAD_STACK_SIZEOF(competing_stack),
			competing_thread, &competitor, NULL, NULL, 0, 0, K_NO_WAIT);
	accepted = k_sem_take(&competitor.accepted, K_MSEC(1));
	if (accepted == 0) {
		k_thread_abort(&retry_worker);
		zassert_ok(spi_release(target_device(), &competitor.packet.config));
		k_thread_join(&competing_worker, K_SECONDS(2));
		k_thread_priority_set(k_current_get(), old_priority);
		zassert_unreachable("Canceled release unlocked the retry transaction");
	}
	zassert_ok(controller_write(TARGET_FRAME_SIZE));
	zassert_ok(k_sem_take(&retry.done, K_SECONDS(2)));
	zassert_ok(k_sem_take(&competitor.accepted, K_SECONDS(2)));
	zassert_ok(competitor.status);
	zassert_ok(controller_write(TARGET_FRAME_SIZE));
	packet_check(&competitor.packet, TARGET_FRAME_SIZE);
	zassert_ok(k_thread_join(&retry_worker, K_SECONDS(2)));
	zassert_ok(k_thread_join(&competing_worker, K_SECONDS(2)));
	k_thread_priority_set(k_current_get(), old_priority);
	zassert_equal(retry.first_status, -ECANCELED);
	zassert_equal(retry.retry_status, TARGET_FRAME_SIZE);
	for (size_t i = 0; i < TARGET_FRAME_SIZE; i++) {
		zassert_equal(retry.packet.rx[i], (uint8_t)i);
	}
}

#if defined(CONFIG_SMP) && defined(CONFIG_SCHED_CPU_MASK)
struct release_race {
	struct target_packet packet;
	struct k_sem start;
	struct k_sem done;
	int controller_status;
	int release_status;
};

static void race_controller(void *arg, void *unused1, void *unused2)
{
	struct release_race *race = arg;

	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);
	k_sem_take(&race->start, K_FOREVER);
	race->controller_status = controller_write(TARGET_FRAME_SIZE);
	k_sem_give(&race->done);
}

static void race_release(void *arg, void *unused1, void *unused2)
{
	struct release_race *race = arg;

	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);
	k_sem_take(&race->start, K_FOREVER);
	race->release_status = spi_release(target_device(), &race->packet.config);
	k_sem_give(&race->done);
}
#endif

ZTEST(spi_esp32_target, test_concurrent_release)
{
#if defined(CONFIG_SMP) && defined(CONFIG_SCHED_CPU_MASK)
	static K_THREAD_STACK_DEFINE(controller_stack, 2048);
	static K_THREAD_STACK_DEFINE(release_stack, 2048);
	static struct k_thread controller_worker;
	static struct k_thread release_worker;
	static struct release_race race;

	for (size_t i = 0; i < 32; i++) {
		packet_init(&race.packet, TARGET_FRAME_SIZE);
		k_sem_init(&race.start, 0, 2);
		k_sem_init(&race.done, 0, 2);
		zassert_ok(packet_arm(&race.packet));
		k_thread_create(&controller_worker, controller_stack,
				K_THREAD_STACK_SIZEOF(controller_stack), race_controller, &race,
				NULL, NULL, 0, 0, K_FOREVER);
		k_thread_create(&release_worker, release_stack,
				K_THREAD_STACK_SIZEOF(release_stack), race_release, &race, NULL,
				NULL, 0, 0, K_FOREVER);
		zassert_ok(k_thread_cpu_pin(&controller_worker, 0));
		zassert_ok(k_thread_cpu_pin(&release_worker, 1));
		k_thread_start(&controller_worker);
		k_thread_start(&release_worker);
		k_sem_give(&race.start);
		k_sem_give(&race.start);
		zassert_ok(k_sem_take(&race.done, K_SECONDS(2)));
		zassert_ok(k_sem_take(&race.done, K_SECONDS(2)));
		zassert_ok(k_thread_join(&controller_worker, K_SECONDS(2)));
		zassert_ok(k_thread_join(&release_worker, K_SECONDS(2)));
		zassert_ok(race.controller_status);
		zassert_ok(race.release_status);
		zassert_ok(k_sem_take(&race.packet.done, K_SECONDS(2)));
		zassert_equal(atomic_get(&race.packet.calls), 1);
		zassert_true(race.packet.status == TARGET_FRAME_SIZE ||
			     race.packet.status == -ECANCELED);
	}
#else
	ztest_test_skip();
#endif
}

ZTEST_SUITE(spi_esp32_target, NULL, NULL, NULL, NULL, NULL);

#endif /* CONFIG_ESP32_SPI_TARGET && CONFIG_SPI_ASYNC */
