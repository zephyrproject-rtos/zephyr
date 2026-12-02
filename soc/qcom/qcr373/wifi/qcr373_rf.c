/* SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors */
/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <string.h>

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/sys_io.h>

#include <wl_api.h>

#include "qcr373_wifi.h"

LOG_MODULE_REGISTER(qcr373_wifi_rf, CONFIG_WIFI_LOG_LEVEL);

#define QCR373_GLB        DT_REG_ADDR(DT_NODELABEL(qcr373_clocks))
#define QCR373_WIFI_RESET  BIT(4)
#define QCR373_WL_GLB     0x24000000U
#define QCR373_WL_CLK_CTRL 0x0U
#define QCR373_WL_CLK_DIV  0x4U
#define QCR373_WL_CFG0    0x40U
#define QCR373_WL_BCLK_DIV GENMASK(23, 16)
#define QCR373_WL_CPU_DIV GENMASK(7, 0)
#define QCR373_WL_CLK_EN  GENMASK(2, 0)
#define QCR373_WL_PLL_SEL GENMASK(9, 8)
#define QCR373_WL_XTAL_SEL BIT(10)
#define QCR373_WL_ROOT_PLL BIT(11)
#define QCR373_WL_DIV_ACT BIT(18)
#define QCR373_WL_DIV_DONE BIT(20)
#define QCR373_WIFI_CLK   GENMASK(13, 11)
#define QCR373_WIFI_GATE  BIT(4)
#define QCR373_SEC_GATE   BIT(4)
#define QCR373_CGEN_CFG1  0x584U
#define QCR373_CGEN_CFG2  0x588U
#define QCR373_SWRST_CFG0 0x540U
#define QCR373_MAC_PARITY  GENMASK(21, 16)
#define QCR373_EFUSE_CTRL  0x800U
#define QCR373_EFUSE_READY BIT(1)
#define QCR373_EFUSE_BUSY  BIT(2)
#define QCR373_EFUSE_RCAL_ICX 0xd8U
#define QCR373_EFUSE_RCAL_IPTAT 0x74U
#define QCR373_EFUSE_CAPCODE 0x1f8U
#define QCR373_AON_XTAL_CORE0 0x2008f8ccU
#define QCR373_XTAL_CAP_IN GENMASK(23, 16)
#define QCR373_XTAL_CAP_OUT GENMASK(31, 24)
#define QCR373_RF_POWER    10

BUILD_ASSERT(sizeof(CONFIG_QCR373_WIFI_DEFAULT_COUNTRY) == 3,
	     "QCR373 Wi-Fi requires a two-character country code");

static const uintptr_t efuse = DT_REG_ADDR(DT_NODELABEL(efuse));

extern char __qcr373_wifi_ram_start[];
extern char __qcr373_wifi_ram_end[];

static int qcr373_wifi_early_init(void)
{
	const uintptr_t sec_gate = QCR373_GLB + QCR373_CGEN_CFG1;

	sys_write32(sys_read32(sec_gate) | QCR373_SEC_GATE, sec_gate);

	return 0;
}

SYS_INIT(qcr373_wifi_early_init, PRE_KERNEL_1, 0);

static int qcr373_wifi_clock_enable(void)
{
	const uintptr_t gate = QCR373_GLB + QCR373_CGEN_CFG2;
	const uintptr_t wl_gate = QCR373_WL_GLB + QCR373_WL_CFG0;
	const uintptr_t reset = QCR373_GLB + QCR373_SWRST_CFG0;
	const uintptr_t clock_ctrl = QCR373_WL_GLB + QCR373_WL_CLK_CTRL;
	const uintptr_t clock_div = QCR373_WL_GLB + QCR373_WL_CLK_DIV;
	uint32_t val;

	sys_write32(sys_read32(gate) | QCR373_WIFI_GATE, gate);
	val = sys_read32(reset) & ~QCR373_WIFI_RESET;
	sys_write32(val, reset);
	sys_write32(val | QCR373_WIFI_RESET, reset);
	sys_write32(sys_read32(reset) & ~QCR373_WIFI_RESET, reset);

	/* Use Wi-Fi PLL / 2 with a bus divider of 2. */
	val = sys_read32(clock_div) & ~(QCR373_WL_CPU_DIV | QCR373_WL_BCLK_DIV);
	sys_write32(val | FIELD_PREP(QCR373_WL_BCLK_DIV, 1), clock_div);
	sys_write32(sys_read32(clock_ctrl) | QCR373_WL_DIV_ACT, clock_ctrl);
	if (!WAIT_FOR(sys_read32(clock_ctrl) & QCR373_WL_DIV_DONE, 1000, k_busy_wait(1))) {
		return -ETIMEDOUT;
	}
	val = sys_read32(clock_ctrl) & ~QCR373_WL_PLL_SEL;
	sys_write32(val | QCR373_WL_CLK_EN | QCR373_WL_XTAL_SEL | QCR373_WL_ROOT_PLL,
		    clock_ctrl);
	sys_write32(sys_read32(wl_gate) | QCR373_WIFI_CLK, wl_gate);
	return 0;
}

int qcr373_wifi_get_mac(uint8_t mac[6])
{
	static const uint16_t slots[] = {0x118, 0x110, 0x14};
	struct net_eth_addr address;

	for (size_t i = 0; i < ARRAY_SIZE(slots); i++) {
		uint32_t low = sys_read32(efuse + slots[i]);
		uint32_t high = sys_read32(efuse + slots[i] + sizeof(uint32_t));
		unsigned int parity = 48U - POPCOUNT(low) - POPCOUNT(high & UINT16_MAX);

		if (parity != FIELD_GET(QCR373_MAC_PARITY, high)) {
			continue;
		}

		sys_put_be16((uint16_t)high, address.addr);
		sys_put_be32(low, &address.addr[2]);
		if (net_eth_is_addr_valid(&address)) {
			memcpy(mac, address.addr, sizeof(address.addr));
			return 0;
		}
	}

	return -ENODATA;
}

static void qcr373_capcode_get(uint8_t *in, uint8_t *out)
{
	uint32_t val = sys_read32(QCR373_AON_XTAL_CORE0);

	*in = FIELD_GET(QCR373_XTAL_CAP_IN, val);
	*out = FIELD_GET(QCR373_XTAL_CAP_OUT, val);
}

static void qcr373_capcode_set(uint8_t in, uint8_t out)
{
	uint32_t val = sys_read32(QCR373_AON_XTAL_CORE0);

	val &= ~(QCR373_XTAL_CAP_IN | QCR373_XTAL_CAP_OUT);
	val |= FIELD_PREP(QCR373_XTAL_CAP_IN, in) | FIELD_PREP(QCR373_XTAL_CAP_OUT, out);
	sys_write32(val, QCR373_AON_XTAL_CORE0);
}

static uint8_t qcr373_rf_efuse_trim(uint32_t word, unsigned int shift, unsigned int width,
				  uint8_t fallback)
{
	uint32_t trim = (word >> shift) & BIT_MASK(width);
	bool enabled = word & BIT(shift + width);
	bool parity = word & BIT(shift + width + 1);

	return enabled && (POPCOUNT(trim) & 1) == parity ? trim : fallback;
}

static struct wl_cfg_t *rf_config;

struct wl_cfg_t *rfparam_cfg_get(void)
{
	return rf_config;
}

int qcr373_rf_init(void)
{
	static uint8_t rf_memory[8192] __aligned(64);
	const char country[] = CONFIG_QCR373_WIFI_DEFAULT_COUNTRY;
	struct wl_cfg_t *config;
	uint8_t mac[6];
	uint32_t capcode;
	int ret;

	if (!WAIT_FOR((sys_read32(efuse + QCR373_EFUSE_CTRL) &
		       (QCR373_EFUSE_READY | QCR373_EFUSE_BUSY)) == QCR373_EFUSE_READY,
		      1000, k_busy_wait(1))) {
		LOG_ERR("eFuse autoload timed out");
		return -ETIMEDOUT;
	}
	if (qcr373_wifi_get_mac(mac) != 0) {
		LOG_ERR("Factory Wi-Fi MAC address unavailable");
		return -ENODATA;
	}
	ret = qcr373_wifi_clock_enable();
	if (ret != 0) {
		LOG_ERR("Wi-Fi clock divider did not start");
		return ret;
	}

	/* Wi-Fi RAM is accessible after the wireless clocks are enabled. */
	memset(__qcr373_wifi_ram_start, 0, __qcr373_wifi_ram_end - __qcr373_wifi_ram_start);

	if (wl_rmem_size_get() > sizeof(rf_memory)) {
		return -ENOMEM;
	}

	config = wl_cfg_get(rf_memory);
	if (config == NULL) {
		return -EIO;
	}

	config->mode = WL_API_MODE_WLAN;
	config->en_full_cal = 1;
	config->capcode_get = qcr373_capcode_get;
	config->capcode_set = qcr373_capcode_set;
	config->param.xtalfreq_hz = DT_PROP(DT_NODELABEL(xtal), clock_frequency);
	config->param.country_code = sys_get_le16(country);
	qcr373_capcode_get(&config->param.xtalcapcode_in, &config->param.xtalcapcode_out);
	capcode = sys_read32(efuse + QCR373_EFUSE_CAPCODE);
	for (unsigned int shift = 2; shift <= 22; shift += 10) {
		config->param.xtalcapcode_in =
			qcr373_rf_efuse_trim(capcode, shift, 8, config->param.xtalcapcode_in);
	}
	config->param.xtalcapcode_out = config->param.xtalcapcode_in;
	config->param.ef.icx_code =
		qcr373_rf_efuse_trim(sys_read32(efuse + QCR373_EFUSE_RCAL_ICX), 2, 6, 0x80);
	config->param.ef.iptat_code =
		qcr373_rf_efuse_trim(sys_read32(efuse + QCR373_EFUSE_RCAL_IPTAT), 4, 5, 0x80);
	config->param.ef.Temperature_MP = 35;
	memset(&config->param.pwrtarget, QCR373_RF_POWER, sizeof(config->param.pwrtarget));

	ret = wl_init();
	if (ret != WL_API_STATUS_OK) {
		LOG_ERR("PHYRF initialization failed (%d)", ret);
		return -EIO;
	}
	rf_config = config;
	return 0;
}
