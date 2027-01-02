/*
 * Copyright 2026 Alif Semiconductor
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sdhc/sdhc_emul.h>
#include <zephyr/sd/sdio.h>
#include <zephyr/sd/sd_spec.h>
#include <zephyr/net_buf.h>

static const struct device *const dev = DEVICE_DT_GET(DT_ALIAS(sdhc0));
static struct sd_card card;
static struct sdio_func func1;

static void sdio_up(void)
{
	zassert_true(device_is_ready(dev), "SDHC emulator not ready");
	zassert_ok(sd_init(dev, &card));
	func1.num = SDIO_FUNC_NUM_1;
	func1.card = &card;
	func1.block_size = 64;
	func1.cis.max_blk_size = 512;
}

ZTEST(sdio_emul, test_fbr_function1)
{
	struct sdio_func func0 = {
		.num = SDIO_FUNC_NUM_0,
		.card = &card,
	};
	uint8_t val = 0xFF;

	sdio_up();
	zassert_ok(sdio_read_byte(&func0, SDIO_FBR_BASE(1), &val));
	zassert_equal(val, 0x01, "FBR standard interface code mismatch");
}

ZTEST(sdio_emul, test_sdio_invalid_function_boundary)
{
	struct sdio_func bad = {0};
	uint8_t val;

	sdio_up();
	bad.num = 3;
	bad.card = &card;
	zassert_not_equal(sdio_read_byte(&bad, 0, &val), 0,
			  "CMD52 with invalid func should fail");
}

ZTEST(sdio_emul, test_fifo_readback)
{
	uint8_t wbuf[64] = "mock_udp_payload";
	uint8_t rbuf[64];

	sdio_up();
	zassert_ok(sdio_write_fifo(&func1, 0, wbuf, sizeof(wbuf)));
	zassert_ok(sdio_read_fifo(&func1, 0, rbuf, sizeof(rbuf)));
	zassert_mem_equal(wbuf, rbuf, sizeof(wbuf));
}

/* CMD52 write/read of a CCCR byte init never touches. */
ZTEST(sdio_emul, test_cccr_bus_if_write_readback)
{
	struct sdio_func func0 = {
		.num = SDIO_FUNC_NUM_0,
		.card = &card,
	};
	uint8_t val;

	sdio_up();
	zassert_ok(sdio_write_byte(&func0, SDIO_CCCR_BUS_IF, SDIO_CCCR_BUS_IF_WIDTH_4_BIT));
	zassert_ok(sdio_read_byte(&func0, SDIO_CCCR_BUS_IF, &val));
	zassert_equal(val & SDIO_CCCR_BUS_IF_WIDTH_MASK, SDIO_CCCR_BUS_IF_WIDTH_4_BIT,
		      "CCCR bus-width readback mismatch");
}

/* CMD53 that walks past the 4096-byte function buffer. */
ZTEST(sdio_emul, test_cmd53_out_of_bounds)
{
	uint8_t wbuf[64];

	sdio_up();
	zassert_not_equal(sdio_write_addr(&func1, 4090, wbuf, sizeof(wbuf)), 0,
			  "Write past end of SDIO function buffer should fail");
}

static int irq_fire_count;
static int irq_last_reason;

static void sdio_irq_cb(const struct device *irq_dev, int reason, const void *user_data)
{
	ARG_UNUSED(irq_dev);
	ARG_UNUSED(user_data);
	irq_last_reason = reason;
	irq_fire_count++;
}

/* Enable, fire, disable. Callback must stop after disable. */
ZTEST(sdio_emul, test_sdio_irq_delivery)
{
	sdio_up();
	irq_fire_count = 0;
	irq_last_reason = 0;

	zassert_ok(sdhc_enable_interrupt(dev, sdio_irq_cb, SDHC_INT_SDIO, NULL));
	sdhc_emul_trigger_sdio_irq(dev, SDIO_FUNC_NUM_1);
	zassert_equal(irq_fire_count, 1, "SDIO IRQ callback did not fire");
	zassert_equal(irq_last_reason, SDHC_INT_SDIO, "Wrong IRQ reason reported");

	zassert_ok(sdhc_disable_interrupt(dev, SDHC_INT_SDIO));
	sdhc_emul_trigger_sdio_irq(dev, SDIO_FUNC_NUM_1);
	zassert_equal(irq_fire_count, 1, "IRQ fired after being disabled");
}

#if defined(CONFIG_SDHC_SCATTER_GATHER_TRANSFER)

NET_BUF_POOL_DEFINE(sg_pool, 8, 256, 0, NULL);

/* A chain with fragments of the given lengths, filled with seed, seed + 1, ... */
static struct net_buf *sg_chain(const uint16_t *lens, size_t count, uint8_t seed)
{
	struct net_buf *head = NULL;
	uint8_t val = seed;

	for (size_t i = 0; i < count; i++) {
		struct net_buf *buf = net_buf_alloc(&sg_pool, K_NO_WAIT);
		uint8_t *p;

		zassert_not_null(buf, "net_buf pool empty");
		p = net_buf_add(buf, lens[i]);
		for (uint16_t j = 0; j < lens[i]; j++) {
			p[j] = val++;
		}
		if (head == NULL) {
			head = buf;
		} else {
			net_buf_frag_add(head, buf);
		}
	}

	return head;
}

static void sg_pattern(uint8_t *buf, size_t len, uint8_t seed)
{
	for (size_t i = 0; i < len; i++) {
		buf[i] = (uint8_t)(seed + i);
	}
}

/* 100 bytes is not a block multiple, so the chain goes in one byte mode CMD53. */
ZTEST(sdio_emul, test_sg_write_byte_mode)
{
	static const uint16_t lens[] = {30, 0, 41, 29};
	struct net_buf *chain;
	uint8_t expect[100];
	uint8_t rbuf[100];

	sdio_up();
	chain = sg_chain(lens, ARRAY_SIZE(lens), 0x10);
	sg_pattern(expect, sizeof(expect), 0x10);

	zassert_ok(sdio_write_sg_addr(&func1, 0x100, chain));
	zassert_ok(sdio_read_addr(&func1, 0x100, rbuf, sizeof(rbuf)));
	zassert_mem_equal(expect, rbuf, sizeof(rbuf));
	net_buf_unref(chain);
}

/* 256 bytes on a multi-block card is four blocks in one block mode CMD53. */
ZTEST(sdio_emul, test_sg_read_block_mode)
{
	static const uint16_t lens[] = {100, 156};
	struct net_buf *chain;
	uint8_t wbuf[256];
	uint8_t rbuf[256];

	sdio_up();
	card.cccr_flags |= SDIO_SUPPORT_MULTIBLOCK;
	sg_pattern(wbuf, sizeof(wbuf), 0x40);
	zassert_ok(sdio_write_addr(&func1, 0x200, wbuf, sizeof(wbuf)));

	chain = sg_chain(lens, ARRAY_SIZE(lens), 0);
	zassert_ok(sdio_read_sg_addr(&func1, 0x200, chain));
	zassert_equal(net_buf_linearize(rbuf, sizeof(rbuf), chain, 0, sizeof(rbuf)), sizeof(rbuf));
	zassert_mem_equal(wbuf, rbuf, sizeof(rbuf));
	net_buf_unref(chain);
}

ZTEST(sdio_emul, test_sg_fifo_readback)
{
	static const uint16_t wlens[] = {64, 1, 63};
	static const uint16_t rlens[] = {16, 112};
	struct net_buf *wchain;
	struct net_buf *rchain;
	uint8_t expect[128];
	uint8_t rbuf[128];

	sdio_up();
	card.cccr_flags |= SDIO_SUPPORT_MULTIBLOCK;
	wchain = sg_chain(wlens, ARRAY_SIZE(wlens), 0x80);
	rchain = sg_chain(rlens, ARRAY_SIZE(rlens), 0);
	sg_pattern(expect, sizeof(expect), 0x80);

	zassert_ok(sdio_write_sg_fifo(&func1, 0, wchain));
	zassert_ok(sdio_read_sg_fifo(&func1, 0, rchain));
	zassert_equal(net_buf_linearize(rbuf, sizeof(rbuf), rchain, 0, sizeof(rbuf)), sizeof(rbuf));
	zassert_mem_equal(expect, rbuf, sizeof(rbuf));
	net_buf_unref(wchain);
	net_buf_unref(rchain);
}

/* Lengths one CMD53 cannot carry are rejected, not split. */
ZTEST(sdio_emul, test_sg_bad_length)
{
	static const uint16_t empty[] = {0};
	static const uint16_t odd[] = {200, 200, 200};
	struct net_buf *chain;

	sdio_up();
	card.cccr_flags |= SDIO_SUPPORT_MULTIBLOCK;
	zassert_equal(sdio_write_sg_addr(&func1, 0, NULL), -EINVAL);

	chain = sg_chain(empty, ARRAY_SIZE(empty), 0);
	zassert_equal(sdio_write_sg_addr(&func1, 0, chain), -EINVAL);
	net_buf_unref(chain);

	/* 600 bytes: not a multiple of the 64 byte block, and over 512 for byte mode */
	chain = sg_chain(odd, ARRAY_SIZE(odd), 0);
	zassert_equal(sdio_write_sg_addr(&func1, 0, chain), -EINVAL);
	zassert_equal(sdio_read_sg_addr(&func1, 0, chain), -EINVAL);
	net_buf_unref(chain);
}

#else

ZTEST(sdio_emul, test_sg_disabled)
{
	sdio_up();
	zassert_equal(sdio_write_sg_addr(&func1, 0, NULL), -ENOTSUP);
	zassert_equal(sdio_read_sg_fifo(&func1, 0, NULL), -ENOTSUP);
}

#endif /* CONFIG_SDHC_SCATTER_GATHER_TRANSFER */

ZTEST_SUITE(sdio_emul, NULL, NULL, NULL, NULL, NULL);
