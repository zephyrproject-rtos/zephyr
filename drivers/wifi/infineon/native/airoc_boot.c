/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/* Firmware and NVRAM download, firmware start and first configuration. */

#include <string.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "airoc.h"

LOG_MODULE_DECLARE(airoc, CONFIG_WIFI_LOG_LEVEL);

static const uint8_t airoc_fw[] = {
#include "airoc_fw.inc"
};
static const uint8_t airoc_nvram[] = {
#include "airoc_nvram.inc"
};
static const uint8_t airoc_clm[] = {
#include "airoc_clm.inc"
};

/*
 * CYW55500 has a bootloader that checks the image and starts it. On CYW43439
 * the host holds the CPU in reset while it writes the image to RAM.
 */
#define AIROC_BOOTLOADER  IS_ENABLED(CONFIG_CYW55500)
#define AIROC_CHIP_ID     COND_CODE_1(CONFIG_CYW55500, (55500U), (43439U))
/* The image of CYW55500 starts with a 32 byte header placed just below the RAM. */
#define AIROC_FW_ADDR     COND_CODE_1(CONFIG_CYW55500, (0x3A1000U), (0U))
#define AIROC_RAM_END     COND_CODE_1(CONFIG_CYW55500, (0x480000U), (0x80000U))
#define AIROC_CHIPCOMMON  0x18000000U
#define AIROC_ARM_CORE    0x18003000U
#define AIROC_SOCRAM_CORE 0x18004000U

/* Core wrapper registers, 1 MB above the core */
#define AIROC_WRAP_IOCTL  0x100408U
#define AIROC_WRAP_RESET  0x100800U
#define AIROC_IOCTL_CLOCK BIT(0)
#define AIROC_IOCTL_FGC   BIT(1)
#define AIROC_SOCRAM_BANK 0x10U
#define AIROC_SOCRAM_PDA  0x44U

#define AIROC_CSR_HT_REQ   0x10U
#define AIROC_CSR_HT_AVAIL 0x80U

/* Bootloader handshake: host to device and device to host flags */
#define AIROC_H2D_FW_START   BIT(0)
#define AIROC_H2D_FW_DONE    BIT(1)
#define AIROC_H2D_NVRAM_DONE BIT(2)
#define AIROC_D2H_READY      BIT(1)
#define AIROC_D2H_PARSED     BIT(3)
#define AIROC_D2H_VALID      BIT(5)
#define AIROC_D2H_CHECKED    BIT(6)

/* True once all bits of mask are set, or on a bus error, which is left in *ret. */
static bool airoc_reg_set(const struct device *dev, uint32_t addr, uint8_t mask, int *ret)
{
	uint8_t val = 0;

	*ret = airoc_reg_read(dev, addr, &val);

	return *ret != 0 || (val & mask) == mask;
}

int airoc_reg_wait(const struct device *dev, uint32_t addr, uint8_t mask, uint32_t timeout_ms)
{
	int ret = 0;

	if (!WAIT_FOR(airoc_reg_set(dev, addr, mask, &ret), timeout_ms * USEC_PER_MSEC,
		      k_msleep(1))) {
		return -ETIMEDOUT;
	}

	return ret;
}

/* Hold a backplane core in reset. */
static int airoc_core_disable(const struct device *dev, uint32_t core)
{
	uint32_t val;
	int ret = airoc_bp_read32(dev, core + AIROC_WRAP_RESET, &val);

	if (ret != 0 || (val & 1U) != 0U) {
		return ret;
	}
	ret = airoc_bp_write32(dev, core + AIROC_WRAP_IOCTL, 0);
	if (ret == 0) {
		k_msleep(1);
		ret = airoc_bp_write32(dev, core + AIROC_WRAP_RESET, 1);
	}
	k_msleep(1);

	return ret;
}

/* Take a core through reset and leave it running. */
static int airoc_core_reset(const struct device *dev, uint32_t core)
{
	int ret = airoc_core_disable(dev, core);

	if (ret == 0) {
		ret = airoc_bp_write32(dev, core + AIROC_WRAP_IOCTL,
				       AIROC_IOCTL_FGC | AIROC_IOCTL_CLOCK);
	}
	if (ret == 0) {
		ret = airoc_bp_write32(dev, core + AIROC_WRAP_RESET, 0);
	}
	k_msleep(1);
	if (ret == 0) {
		ret = airoc_bp_write32(dev, core + AIROC_WRAP_IOCTL, AIROC_IOCTL_CLOCK);
	}
	k_msleep(1);

	return ret;
}

static int airoc_h2d(const struct device *dev, uint8_t flag, uint8_t wait)
{
	uint8_t val = 0;
	int ret = 0;

	if (flag != AIROC_H2D_FW_START) {
		ret = airoc_reg_read(dev, AIROC_F1_BLHS_H2D, &val);
	}
	if (ret == 0) {
		ret = airoc_reg_write(dev, AIROC_F1_BLHS_H2D, val | flag);
	}
	if (ret == 0 && wait != 0U) {
		ret = airoc_reg_wait(dev, AIROC_F1_BLHS_D2H, wait, 2000);
	}

	return ret;
}

static bool airoc_nv_space(uint8_t c)
{
	return c == ' ' || c == '\t' || c == '\r';
}

/* Next NVRAM entry from *pos: a line that is not blank and not a comment. */
static size_t airoc_nv_entry(size_t *pos, const uint8_t **entry)
{
	while (*pos < sizeof(airoc_nvram)) {
		size_t start = *pos;
		size_t end = start;

		while (end < sizeof(airoc_nvram) && airoc_nvram[end] != '\n') {
			end++;
		}
		*pos = end + 1U;
		while (start < end && airoc_nv_space(airoc_nvram[start])) {
			start++;
		}
		while (end > start && airoc_nv_space(airoc_nvram[end - 1U])) {
			end--;
		}
		if (end > start && airoc_nvram[start] != '#') {
			*entry = &airoc_nvram[start];
			return end - start;
		}
	}

	return 0;
}

/* Collect NVRAM bytes, zeros if p is NULL, in the idle receive buffer and write it when full. */
static int airoc_nv_put(const struct device *dev, uint32_t *addr, size_t *fill, const uint8_t *p,
			size_t len)
{
	struct airoc_data *data = dev->data;
	int ret = 0;

	while (len > 0U && ret == 0) {
		size_t n = MIN(len, AIROC_FRAME_MAX - *fill);

		if (p != NULL) {
			memcpy(&data->rx_buf[*fill], p, n);
			p += n;
		} else {
			memset(&data->rx_buf[*fill], 0, n);
		}
		*fill += n;
		len -= n;
		if (*fill == AIROC_FRAME_MAX) {
			ret = airoc_bp_write(dev, *addr, data->rx_buf, *fill);
			*addr += *fill;
			*fill = 0;
		}
	}

	return ret;
}

/*
 * The firmware finds the NVRAM at the end of its RAM: the entries, each
 * ended by a zero, one more zero, padding to whole words, then a word with
 * the length in words and its complement.
 */
static int airoc_nvram_write(const struct device *dev)
{
	struct airoc_data *data = dev->data;
	const uint8_t *entry;
	uint8_t token[4];
	size_t pos = 0;
	size_t len = 1;
	size_t fill = 0;
	size_t n;
	uint32_t addr, words;
	int ret = 0;

	while ((n = airoc_nv_entry(&pos, &entry)) > 0U) {
		len += n + 1U;
	}
	words = DIV_ROUND_UP(len, 4U);
	addr = AIROC_RAM_END - 4U - 4U * words;
	len = 4U * words;
	pos = 0;
	while (ret == 0 && (n = airoc_nv_entry(&pos, &entry)) > 0U) {
		ret = airoc_nv_put(dev, &addr, &fill, entry, n);
		if (ret == 0) {
			ret = airoc_nv_put(dev, &addr, &fill, NULL, 1);
		}
		len -= n + 1U;
	}
	if (ret == 0) {
		ret = airoc_nv_put(dev, &addr, &fill, NULL, len);
	}
	sys_put_le32((~words << 16) | (words & 0xFFFFU), token);
	if (ret == 0) {
		ret = airoc_nv_put(dev, &addr, &fill, token, sizeof(token));
	}
	if (ret == 0 && fill > 0U) {
		ret = airoc_bp_write(dev, addr, data->rx_buf, fill);
	}

	return ret;
}

static int airoc_download(const struct device *dev)
{
	size_t len = sizeof(airoc_fw);
	int ret;

	if (AIROC_BOOTLOADER) {
		ret = airoc_reg_write(dev, AIROC_F1_BLHS_H2D, 0);
		if (ret == 0) {
			ret = airoc_reg_wait(dev, AIROC_F1_BLHS_D2H, AIROC_D2H_READY, 2000);
		}
		if (ret == 0) {
			ret = airoc_h2d(dev, AIROC_H2D_FW_START, 0);
		}
	} else {
		ret = airoc_core_disable(dev, AIROC_ARM_CORE);
		if (ret == 0) {
			ret = airoc_core_reset(dev, AIROC_SOCRAM_CORE);
		}
		/* Bank 3 of the RAM is not powered down. */
		if (ret == 0) {
			ret = airoc_bp_write32(dev, AIROC_SOCRAM_CORE + AIROC_SOCRAM_BANK, 3);
		}
		if (ret == 0) {
			ret = airoc_bp_write32(dev, AIROC_SOCRAM_CORE + AIROC_SOCRAM_PDA, 0);
		}
	}
	/* The header of a bootloader image has the length to load in its second word. */
	if (AIROC_BOOTLOADER) {
		len = MIN(len, sys_get_le32(&airoc_fw[4]));
	}
	if (ret == 0) {
		ret = airoc_bp_write(dev, AIROC_FW_ADDR, airoc_fw, len);
	}
	if (ret == 0 && AIROC_BOOTLOADER) {
		ret = airoc_h2d(dev, AIROC_H2D_FW_DONE,
				AIROC_D2H_PARSED | AIROC_D2H_CHECKED | AIROC_D2H_VALID);
	}
	if (ret == 0) {
		ret = airoc_nvram_write(dev);
	}
	if (ret != 0) {
		return ret;
	}
	if (AIROC_BOOTLOADER) {
		return airoc_h2d(dev, AIROC_H2D_NVRAM_DONE, 0);
	}

	return airoc_core_reset(dev, AIROC_ARM_CORE);
}

/* The firmware needs the fast clock to run. */
static int airoc_clock_request(const struct device *dev)
{
	int ret = airoc_reg_write(dev, AIROC_F1_CLOCK_CSR, AIROC_CSR_HT_REQ);

	if (ret == 0) {
		ret = airoc_reg_wait(dev, AIROC_F1_CLOCK_CSR, AIROC_CSR_HT_AVAIL, 3000);
	}

	return ret;
}

int airoc_boot(const struct device *dev)
{
	const struct airoc_config *cfg = dev->config;
	uint32_t id = 0;
	int ret;

	if (sizeof(airoc_fw) == 0U) {
		LOG_ERR("built without firmware");
		return -ENOENT;
	}
	ret = airoc_bus_init(dev);
	if (ret == 0) {
		ret = airoc_bp_read32(dev,
				      AIROC_BOOTLOADER ? AIROC_BUS_CORE + AIROC_CORE_CHIP_ID
						       : AIROC_CHIPCOMMON,
				      &id);
	}
	if (ret == 0 && (id & 0xFFFFU) != AIROC_CHIP_ID) {
		LOG_ERR("chip %u found, built for %u", id & 0xFFFFU, AIROC_CHIP_ID);
		ret = -ENODEV;
	}
	if (ret == 0) {
		ret = airoc_download(dev);
	}
	if (ret == 0 && !AIROC_BOOTLOADER) {
		ret = airoc_clock_request(dev);
	}
	if (ret == 0) {
		ret = airoc_bus_start(dev);
	}
	if (ret == 0) {
		ret = airoc_reg_write(dev, AIROC_F1_WATERMARK, cfg->bus.api->watermark);
	}
	if (ret == 0) {
		ret = airoc_clock_request(dev);
	}
	if (ret == 0) {
		ret = airoc_bp_write32(dev, AIROC_BUS_CORE + AIROC_CORE_INT_HOST_MASK,
				       AIROC_CORE_INT_HOST);
	}
	if (ret == 0) {
		LOG_DBG("firmware runs");
	}

	return ret;
}

/* Configuration after boot, in the driver thread */

static int airoc_set(const struct device *dev, const char *iovar, const void *val, size_t len)
{
	return airoc_ctl_sync(dev, 0, iovar, true, (void *)val, len, NULL, 0);
}

#define AIROC_CLM_CHUNK 1024U
#define AIROC_CLM_BEGIN 0x1002U /* with the format version in bits 15:12 */
#define AIROC_CLM_END   0x1004U
#define AIROC_CLM_TYPE  2U

/* The regulatory tables go to the firmware in pieces. */
static int airoc_clm_load(const struct device *dev)
{
	uint32_t status = 0;
	int ret;

	for (size_t off = 0; off < sizeof(airoc_clm); off += AIROC_CLM_CHUNK) {
		size_t n = MIN(sizeof(airoc_clm) - off, AIROC_CLM_CHUNK);
		uint16_t flag = 0x1000U;
		uint8_t hdr[12] = {0};

		if (off == 0U) {
			flag |= AIROC_CLM_BEGIN;
		}
		if (off + n == sizeof(airoc_clm)) {
			flag |= AIROC_CLM_END;
		}
		sys_put_le16(flag, &hdr[0]);
		sys_put_le16(AIROC_CLM_TYPE, &hdr[2]);
		sys_put_le32(n, &hdr[4]);
		ret = airoc_ctl_sync(dev, 0, "clmload", true, hdr, sizeof(hdr), &airoc_clm[off], n);
		if (ret != 0) {
			return ret;
		}
	}
	ret = airoc_ctl_sync(dev, 0, "clmload_status", false, &status, sizeof(status), NULL, 0);

	return (ret == 0 && status != 0U) ? -EIO : ret;
}

int airoc_setup(const struct device *dev)
{
	struct airoc_data *data = dev->data;
	static const uint8_t events[] = {
		AIROC_E_SET_SSID, AIROC_E_AUTH,         AIROC_E_DEAUTH,  AIROC_E_DEAUTH_IND,
		AIROC_E_DISASSOC, AIROC_E_DISASSOC_IND, AIROC_E_LINK,    AIROC_E_PSK_SUP,
		AIROC_E_ESCAN_RESULT,
	};
	/* Country abbreviation, revision (-1: default) and code */
	struct {
		char abbrev[4];
		int32_t rev;
		char code[4];
	} country = {.rev = sys_cpu_to_le32(-1)};
	uint8_t mask[AIROC_E_MASK_LEN] = {0};
	uint32_t roam_off =
		sys_cpu_to_le32(IS_ENABLED(CONFIG_WIFI_AIROC_FW_ROAMING) ? 0U : 1U);
	uint32_t val = 0;
	int ret;

	ret = airoc_clm_load(dev);
	if (ret != 0) {
		return ret;
	}
	/* One frame per transfer. Not every firmware knows the setting. */
	(void)airoc_set(dev, "bus:txglom", &val, sizeof(val));
	/* The firmware puts received A-MPDU frames back in order. The CYW55500
	 * firmware leaves that to the host by default and passes frames up out of
	 * order, with reorder data in the BDC header that this driver skips.
	 */
	(void)airoc_set(dev, "ampdu_hostreorder", &val, sizeof(val));
	if (airoc_set(dev, "roam_off", &roam_off, sizeof(roam_off)) != 0) {
		LOG_WRN("roam_off refused");
	}
	strncpy(country.abbrev, CONFIG_WIFI_AIROC_COUNTRY, sizeof(country.abbrev) - 1U);
	strncpy(country.code, CONFIG_WIFI_AIROC_COUNTRY, sizeof(country.code) - 1U);
	ret = airoc_set(dev, "country", &country, sizeof(country));
	if (ret != 0) {
		LOG_WRN("country %s refused", country.code);
	}
	for (size_t i = 0; i < ARRAY_SIZE(events); i++) {
		mask[events[i] / 8U] |= BIT(events[i] % 8U);
	}
	if (IS_ENABLED(CONFIG_WIFI_AIROC_FW_ROAMING)) {
		mask[AIROC_E_ROAM / 8U] |= BIT(AIROC_E_ROAM % 8U);
	}
	ret = airoc_set(dev, "event_msgs", mask, sizeof(mask));
	if (ret == 0) {
		ret = airoc_ctl_sync(dev, 0, "cur_etheraddr", false, data->mac, sizeof(data->mac),
				     NULL, 0);
	}
	if (ret == 0) {
		ret = airoc_ctl_sync(dev, AIROC_C_UP, NULL, true, NULL, 0, NULL, 0);
	}
	/* No power save: the radio stays awake. */
	if (ret == 0) {
		ret = airoc_ctl_sync(dev, AIROC_C_SET_PM, NULL, true, &val, sizeof(val), NULL, 0);
	}
	/* The stack filters multicast frames itself. */
	val = sys_cpu_to_le32(1);
	if (ret == 0) {
		ret = airoc_set(dev, "allmulti", &val, sizeof(val));
	}

	return ret;
}
