/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stddef.h>
#include <string.h>

#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "virtio_pci.h"

#if !IS_ENABLED(CONFIG_MMU)
#include "virtio_pci.c"
#endif

#define GUARD_LEN  16U
#define REGION_LEN 8U
#define CANARY     0xA5U

static uint8_t backing[GUARD_LEN + REGION_LEN + GUARD_LEN] __aligned(2);
static uint8_t *const region = &backing[GUARD_LEN];

static void reset_region(void)
{
	memset(backing, CANARY, sizeof(backing));
}

static void assert_untouched(void)
{
	for (size_t i = 0U; i < sizeof(backing); i++) {
		zassert_equal(backing[i], CANARY, "unexpected write at byte %zu", i);
	}
}

static void assert_only_written(size_t offset, uint16_t value)
{
	uint8_t expected[sizeof(uint16_t)];

	sys_put_le16(value, expected);

	for (size_t i = 0U; i < sizeof(backing); i++) {
		if (i >= GUARD_LEN + offset && i < GUARD_LEN + offset + sizeof(expected)) {
			zassert_equal(backing[i], expected[i - GUARD_LEN - offset],
				      "unexpected byte at offset %zu", i);
		} else {
			zassert_equal(backing[i], CANARY, "unexpected write at byte %zu", i);
		}
	}
}

ZTEST(virtio_pci_notify, test_valid_offset_writes_queue_index)
{
	reset_region();

	zassert_true(virtio_pci_notify_write(region, REGION_LEN, 3U, 2U, 0x1234U));
	assert_only_written(6U, 0x1234U);
}

ZTEST(virtio_pci_notify, test_unaligned_offset_is_rejected)
{
	reset_region();

	zassert_false(virtio_pci_notify_write(region, REGION_LEN, 3U, 1U, 0x2345U));
	assert_untouched();
}

ZTEST(virtio_pci_notify, test_unaligned_region_is_rejected)
{
	uint8_t unaligned[sizeof(uint16_t) + 1U] __aligned(2);

	memset(unaligned, CANARY, sizeof(unaligned));

	zassert_false(virtio_pci_notify_write(&unaligned[1], sizeof(uint16_t), 0U, 0U, 0x3456U));

	for (size_t i = 0U; i < sizeof(unaligned); i++) {
		zassert_equal(unaligned[i], CANARY, "unexpected write at byte %zu", i);
	}
}

ZTEST(virtio_pci_notify, test_last_two_bytes_are_valid)
{
	reset_region();

	zassert_true(virtio_pci_notify_write(region, REGION_LEN, 6U, 1U, 0x2345U));
	assert_only_written(6U, 0x2345U);
}

ZTEST(virtio_pci_notify, test_one_byte_remaining_is_rejected)
{
	reset_region();

	zassert_false(virtio_pci_notify_write(region, REGION_LEN, 7U, 1U, 0x3456U));
	/* An aligned final byte is still outside an odd-length region. */
	zassert_false(virtio_pci_notify_write(region, 3U, 2U, 1U, 0x3456U));
	assert_untouched();
}

ZTEST(virtio_pci_notify, test_offset_at_region_end_is_rejected)
{
	reset_region();

	zassert_false(virtio_pci_notify_write(region, REGION_LEN, 8U, 1U, 0x4567U));
	assert_untouched();
}

ZTEST(virtio_pci_notify, test_offset_past_region_end_is_rejected)
{
	reset_region();

	zassert_false(virtio_pci_notify_write(region, REGION_LEN, 9U, 1U, 0x5678U));
	assert_untouched();
}

ZTEST(virtio_pci_notify, test_region_shorter_than_access_is_rejected)
{
	reset_region();

	zassert_false(virtio_pci_notify_write(region, 0U, 0U, 0U, 0x6789U));
	zassert_false(virtio_pci_notify_write(region, 1U, 0U, 0U, 0x6789U));
	assert_untouched();
}

ZTEST(virtio_pci_notify, test_zero_multiplier_is_valid)
{
	reset_region();

	zassert_true(virtio_pci_notify_write(region, sizeof(uint16_t), UINT16_MAX, 0U, 0x789AU));
	assert_only_written(0U, 0x789AU);
}

ZTEST(virtio_pci_notify, test_multiplication_overflow_is_rejected)
{
	reset_region();

	/* The product is larger than the 32-bit NOTIFY region length. */
	zassert_false(virtio_pci_notify_write(region, REGION_LEN, UINT16_MAX, UINT32_MAX, 0x89ABU));
	/* The product exceeds the region with either size_t width. */
	zassert_false(virtio_pci_notify_write(region, REGION_LEN, UINT16_MAX, 0x10002U, 0x89ABU));
	assert_untouched();
}

ZTEST(virtio_pci_notify, test_device_changes_offset_after_first_notification)
{
	reset_region();

	zassert_true(virtio_pci_notify_write(region, REGION_LEN, 0U, 2U, 0x9ABCU));
	assert_only_written(0U, 0x9ABCU);

	zassert_false(virtio_pci_notify_write(region, REGION_LEN, 4U, 2U, 0xABCDU));
	assert_only_written(0U, 0x9ABCU);
}

ZTEST(virtio_pci_notify, test_32bit_product_wrap_is_rejected)
{
	reset_region();

	/*
	 * 0x8000 * 0x20000 is 2^32, which wraps to zero in 32-bit
	 * arithmetic. The validation must use the 64-bit product.
	 */
	zassert_false(virtio_pci_notify_write(region, REGION_LEN, 0x8000U, 0x20000U, 0x1111U));
	assert_untouched();
}

ZTEST(virtio_pci_notify, test_offset_plus_two_wrap_is_rejected)
{
	reset_region();

	/*
	 * 0xffff * 0x10001 is 0xffffffff. Adding the two-byte access
	 * width wraps to one in 32-bit arithmetic.
	 */
	zassert_false(virtio_pci_notify_write(region, REGION_LEN, 0xffffU, 0x10001U, 0x2222U));
	assert_untouched();
}

ZTEST_SUITE(virtio_pci_notify, NULL, NULL, NULL, NULL, NULL);

#if !IS_ENABLED(CONFIG_MMU)

/*
 * The driver fixtures serve MMIO from a static array, which the driver can only
 * use directly when the MMU mapping path is compiled out. The helper tests above
 * still run on MMU targets.
 */

#define PCI_CONFIG_SPACE_SIZE 256U
#define MMIO_SIZE             0x1000U
#define NOTIFY_OFFSET         0x300U
#define NOTIFY_REGION_LEN     8U

static uint8_t config_space[PCI_CONFIG_SPACE_SIZE];
static uint8_t mmio[MMIO_SIZE] __aligned(_Alignof(struct virtio_pci_common_cfg));
static unsigned int mbar_calls[8];
static size_t mbar_call_count;
static unsigned int notify_trailing_reads;

static struct pcie_dev pcie = {.bdf = PCIE_BDF(0, 1, 0)};
static struct virtio_pci_config config = {.pcie = &pcie};
static struct virtio_pci_data data;
static struct device dev = {.config = &config, .data = &data};

uint32_t pcie_conf_read(pcie_bdf_t bdf, unsigned int reg)
{
	uint32_t val = 0xffffffffU;

	ARG_UNUSED(bdf);

	if (reg == (0x70U + sizeof(struct virtio_pci_notify_cap)) / sizeof(uint32_t)) {
		notify_trailing_reads++;
	}

	if ((reg + 1U) * sizeof(uint32_t) <= sizeof(config_space)) {
		memcpy(&val, &config_space[reg * sizeof(uint32_t)], sizeof(val));
	}

	return val;
}

void pcie_conf_write(pcie_bdf_t bdf, unsigned int reg, uint32_t data)
{
	ARG_UNUSED(bdf);

	if ((reg + 1U) * sizeof(uint32_t) <= sizeof(config_space)) {
		memcpy(&config_space[reg * sizeof(uint32_t)], &data, sizeof(data));
	}
}

bool pcie_get_mbar(pcie_bdf_t bdf, unsigned int bar_index, struct pcie_bar *mbar)
{
	ARG_UNUSED(bdf);

	if (mbar_call_count < ARRAY_SIZE(mbar_calls)) {
		mbar_calls[mbar_call_count++] = bar_index;
	}

	mbar->phys_addr = (uintptr_t)mmio;
	mbar->size = sizeof(mmio);

	return true;
}

static void write_cap(uint32_t byte_off, uint8_t cfg_type, uint8_t bar, uint32_t offset,
		      uint32_t length, uint8_t next, uint32_t multiplier)
{
	struct virtio_pci_notify_cap cap = {0};

	cap.cap.cap_vndr = PCI_CAP_ID_VNDR;
	cap.cap.cap_next = next;
	cap.cap.cap_len = (cfg_type == VIRTIO_PCI_CAP_NOTIFY_CFG)
				  ? sizeof(struct virtio_pci_notify_cap)
				  : sizeof(struct virtio_pci_cap);
	cap.cap.cfg_type = cfg_type;
	cap.cap.bar = bar;
	cap.cap.offset = sys_cpu_to_le32(offset);
	cap.cap.length = sys_cpu_to_le32(length);
	cap.notify_off_multiplier = sys_cpu_to_le32(multiplier);

	memcpy(&config_space[byte_off], &cap, cap.cap.cap_len);
}

static bool notify_mapped(void)
{
	for (size_t i = 0U; i < mbar_call_count; i++) {
		if (mbar_calls[i] == 3U) {
			return true;
		}
	}

	return false;
}

static void reset_fixture(uint32_t notify_len, uint32_t notify_offset, uint32_t multiplier)
{
	memset(config_space, 0, sizeof(config_space));
	memset(mmio, 0, sizeof(mmio));
	memset(&data, 0, sizeof(data));
	memset(mbar_calls, 0, sizeof(mbar_calls));
	mbar_call_count = 0U;
	notify_trailing_reads = 0U;

	/* Status register: capability list valid. */
	config_space[6] = BIT(4);
	/* Capability pointer at 0x40. */
	config_space[0x34] = 0x40;

	write_cap(0x40, VIRTIO_PCI_CAP_COMMON_CFG, 0, 0x000, 0x100, 0x50, 0);
	write_cap(0x50, VIRTIO_PCI_CAP_ISR_CFG, 0, 0x100, 0x10, 0x60, 0);
	write_cap(0x60, VIRTIO_PCI_CAP_DEVICE_CFG, 0, 0x200, 0x40, 0x70, 0);
	write_cap(0x70, VIRTIO_PCI_CAP_NOTIFY_CFG, 3, notify_offset, notify_len, 0, multiplier);

	struct virtio_pci_common_cfg *common = (struct virtio_pci_common_cfg *)&mmio[0];

	memset(common, 0, sizeof(*common));
	/* Advertise VIRTIO_F_VERSION_1 (bit 32) in feature word 1. */
	common->device_feature = sys_cpu_to_le32(1U);
}

static int init_fixture(uint32_t notify_len, uint32_t notify_offset, uint32_t multiplier)
{
	reset_fixture(notify_len, notify_offset, multiplier);

	return virtio_pci_init_common(&dev);
}

static void fill_notify_window(void)
{
	memset(&mmio[NOTIFY_OFFSET - GUARD_LEN], CANARY, GUARD_LEN + NOTIFY_REGION_LEN + GUARD_LEN);
}

static void assert_notify_untouched(void)
{
	for (size_t i = 0U; i < GUARD_LEN + NOTIFY_REGION_LEN + GUARD_LEN; i++) {
		zassert_equal(mmio[NOTIFY_OFFSET - GUARD_LEN + i], CANARY,
			      "unexpected write at byte %zu", NOTIFY_OFFSET - GUARD_LEN + i);
	}
}

static void assert_notify_written(size_t offset, uint16_t value)
{
	uint8_t expected[sizeof(uint16_t)];

	sys_put_le16(value, expected);

	for (size_t i = 0U; i < GUARD_LEN + NOTIFY_REGION_LEN + GUARD_LEN; i++) {
		size_t pos = NOTIFY_OFFSET - GUARD_LEN + i;

		if (i >= GUARD_LEN + offset && i < GUARD_LEN + offset + sizeof(expected)) {
			zassert_equal(mmio[pos], expected[i - GUARD_LEN - offset],
				      "unexpected byte at offset %zu", pos);
		} else {
			zassert_equal(mmio[pos], CANARY, "unexpected write at byte %zu", pos);
		}
	}
}

ZTEST(virtio_pci_notify_driver, test_init_rejects_short_notify_region)
{
	for (uint32_t len = 0U; len < sizeof(uint16_t); len++) {
		int ret = init_fixture(len, NOTIFY_OFFSET, 2U);

		zassert_equal(ret, -EINVAL, "initialization must fail with -EINVAL for length %u",
			      len);
		zassert_equal(mbar_call_count, 0U,
			      "no capability may be mapped for length %u", len);
	}
}

ZTEST(virtio_pci_notify_driver, test_init_rejects_short_notify_cap)
{
	for (size_t len = sizeof(struct virtio_pci_cap);
	     len < sizeof(struct virtio_pci_notify_cap); len++) {
		reset_fixture(NOTIFY_REGION_LEN, NOTIFY_OFFSET, 2U);
		config_space[0x70 + offsetof(struct virtio_pci_cap, cap_len)] = (uint8_t)len;

		zassert_equal(virtio_pci_init_common(&dev), -ENOTSUP,
			      "initialization must fail with -ENOTSUP for cap_len %zu", len);
		zassert_equal(mbar_call_count, 0U,
			      "no capability may be mapped for cap_len %zu", len);
	}
}

ZTEST(virtio_pci_notify_driver, test_init_accepts_longer_notify_cap)
{
	reset_fixture(NOTIFY_REGION_LEN, NOTIFY_OFFSET, 2U);
	config_space[0x70 + offsetof(struct virtio_pci_cap, cap_len)] =
		(uint8_t)(sizeof(struct virtio_pci_notify_cap) + sizeof(uint32_t));
	memset(&config_space[0x70 + sizeof(struct virtio_pci_notify_cap)], 0xffU,
	       sizeof(uint32_t));

	zassert_equal(virtio_pci_init_common(&dev), 0);
	zassert_equal(data.notify_len, NOTIFY_REGION_LEN);
	zassert_equal(data.notify_off_multiplier, 2U);
	zassert_equal(notify_trailing_reads, 0U);
}

ZTEST(virtio_pci_notify_driver, test_init_maps_valid_notify_region)
{
	int ret = init_fixture(NOTIFY_REGION_LEN, NOTIFY_OFFSET, 2U);

	zassert_equal(ret, 0);
	zassert_true(notify_mapped());
	zassert_equal(data.notify_len, NOTIFY_REGION_LEN);
	zassert_equal(data.notify_off_multiplier, 2U);
	zassert_equal(data.notify_cfg, (volatile uint8_t *)&mmio[NOTIFY_OFFSET]);
}

ZTEST(virtio_pci_notify_driver, test_init_rejects_notify_region_outside_bar)
{
	int ret;

	ret = init_fixture(NOTIFY_REGION_LEN, MMIO_SIZE - sizeof(uint16_t), 2U);
	zassert_equal(ret, -EINVAL);
	zassert_is_null(data.notify_cfg);

	ret = init_fixture(NOTIFY_REGION_LEN, MMIO_SIZE + sizeof(uint16_t), 2U);
	zassert_equal(ret, -EINVAL);
	zassert_is_null(data.notify_cfg);
}

ZTEST(virtio_pci_notify_driver, test_init_rejects_missing_device)
{
	int ret;

	pcie.bdf = PCIE_BDF_NONE;
	ret = init_fixture(NOTIFY_REGION_LEN, NOTIFY_OFFSET, 2U);
	pcie.bdf = PCIE_BDF(0, 1, 0);

	zassert_equal(ret, -ENODEV);
	zassert_is_null(data.notify_cfg);
}

ZTEST(virtio_pci_notify_driver, test_init_skips_non_vendor_capability)
{
	struct virtio_pci_cap fake = {0};

	reset_fixture(NOTIFY_REGION_LEN, NOTIFY_OFFSET, 2U);

	/*
	 * Insert a non-vendor capability whose bytes at the virtio
	 * capability offsets look like an ISR capability. The driver must
	 * ignore it and find the real ISR capability later in the list.
	 */
	config_space[0x40 + offsetof(struct virtio_pci_cap, cap_next)] = 0x88U;
	fake.cap_vndr = PCI_CAP_ID_MSIX;
	fake.cap_next = 0x50U;
	fake.cap_len = 0xffU;
	fake.cfg_type = VIRTIO_PCI_CAP_ISR_CFG;
	memcpy(&config_space[0x88], &fake, sizeof(fake));

	zassert_equal(virtio_pci_init_common(&dev), 0);
	zassert_equal(data.isr_status, (volatile uint8_t *)&mmio[0x100]);
}

ZTEST(virtio_pci_notify_driver, test_valid_invalid_valid_sequence)
{
	zassert_equal(init_fixture(NOTIFY_REGION_LEN, NOTIFY_OFFSET, 2U), 0);

	struct virtio_pci_common_cfg *common = (struct virtio_pci_common_cfg *)&mmio[0];

	fill_notify_window();
	common->queue_notify_off = sys_cpu_to_le16(1U);
	virtio_pci_notify_queue(&dev, 0x1234U);
	zassert_equal(common->queue_select, sys_cpu_to_le16(0x1234U));
	assert_notify_written(2U, 0x1234U);

	fill_notify_window();
	common->queue_notify_off = sys_cpu_to_le16(4U);
	virtio_pci_notify_queue(&dev, 0x2345U);
	zassert_equal(common->queue_select, sys_cpu_to_le16(0x2345U));
	assert_notify_untouched();

	fill_notify_window();
	common->queue_notify_off = sys_cpu_to_le16(3U);
	virtio_pci_notify_queue(&dev, 0x3456U);
	zassert_equal(common->queue_select, sys_cpu_to_le16(0x3456U));
	assert_notify_written(6U, 0x3456U);
}

ZTEST(virtio_pci_notify_driver, test_rejects_unaligned_notification)
{
	zassert_equal(init_fixture(NOTIFY_REGION_LEN, NOTIFY_OFFSET, 1U), 0);

	struct virtio_pci_common_cfg *common = (struct virtio_pci_common_cfg *)&mmio[0];

	fill_notify_window();
	common->queue_notify_off = sys_cpu_to_le16(3U);
	virtio_pci_notify_queue(&dev, 0x4567U);
	zassert_equal(common->queue_select, sys_cpu_to_le16(0x4567U));
	assert_notify_untouched();
}

ZTEST_SUITE(virtio_pci_notify_driver, NULL, NULL, NULL, NULL, NULL);

#endif /* !IS_ENABLED(CONFIG_MMU) */
