/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG
 * SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT infineon_ioss_pinctrl

#include <errno.h>
#include <stdbool.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#define IFX_IOSS_HSIOM_BASE		DT_INST_REG_ADDR_BY_NAME(0, hsiom)
#define IFX_IOSS_GPIO_BASE		DT_INST_REG_ADDR_BY_NAME(0, gpio)

#define IFX_IOSS_HAS_SMIF0		DT_INST_REG_HAS_NAME(0, smif0_gpio)
#define IFX_IOSS_HAS_SMIF1		DT_INST_REG_HAS_NAME(0, smif1_gpio)
#define IFX_IOSS_SMIF0_HSIOM_BASE                                              \
	DT_INST_REG_ADDR_BY_NAME_OR(0, smif0_hsiom, 0)
#define IFX_IOSS_SMIF0_GPIO_BASE                                               \
	DT_INST_REG_ADDR_BY_NAME_OR(0, smif0_gpio, 0)
#define IFX_IOSS_SMIF1_HSIOM_BASE                                              \
	DT_INST_REG_ADDR_BY_NAME_OR(0, smif1_hsiom, 0)
#define IFX_IOSS_SMIF1_GPIO_BASE                                               \
	DT_INST_REG_ADDR_BY_NAME_OR(0, smif1_gpio, 0)

#define IFX_IOSS_HSIOM_PRT_SIZE		0x10U
#define IFX_IOSS_HSIOM_PORT_SEL(pin)	(((pin) / 4U) * 4U)
#define IFX_IOSS_HSIOM_SEL_SHIFT(pin)	(((pin) % 4U) * 8U)
#define IFX_IOSS_HSIOM_SEL_MSK		GENMASK(4, 0)
#define IFX_IOSS_HSIOM_NONSEC		0x1000U

#define IFX_IOSS_GPIO_PRT_SIZE		0x80U
#define IFX_IOSS_GPIO_PRT_OUT_CLR	0x04U
#define IFX_IOSS_GPIO_PRT_OUT_SET	0x08U
#define IFX_IOSS_GPIO_PRT_CFG		0x44U
#define IFX_IOSS_GPIO_PRT_CFG_OUT	0x4CU
#define IFX_IOSS_GPIO_PRT_CFG_SLEW_EXT	0x64U
#define IFX_IOSS_GPIO_PRT_CFG_DRIVE_EXT	0x68U
#define IFX_IOSS_GPIO_PRT_CFG_OUT3	0x70U
#define IFX_IOSS_GPIO_PRT_CFG_RES	0x74U

#define IFX_IOSS_GPIO_CFG_SHIFT(pin)	((pin) * 4U)
#define IFX_IOSS_GPIO_CFG_MSK		GENMASK(3, 0)

#define IFX_IOSS_GPIO_SLOW(pin)		BIT(pin)
#define IFX_IOSS_GPIO_DRIVE_SHIFT(pin)	(16U + ((pin) * 2U))
#define IFX_IOSS_GPIO_DRIVE_MSK		GENMASK(1, 0)

#if defined(CONFIG_PINCTRL_INFINEON_IOSS_MXS40S)
#define IFX_IOSS_GPIO_DRIVE_SEL_FULL	0U
#define IFX_IOSS_GPIO_DRIVE_SEL_HALF	1U
#define IFX_IOSS_GPIO_DRIVE_SEL_QUARTER	2U
#define IFX_IOSS_GPIO_DRIVE_SEL_EIGHTH	3U
#else
#define IFX_IOSS_GPIO_DRIVE_SEL_FULL	0U
#define IFX_IOSS_GPIO_DRIVE_SEL_HALF	2U
#define IFX_IOSS_GPIO_DRIVE_SEL_QUARTER	3U
#endif /* CONFIG_PINCTRL_INFINEON_IOSS_MXS40S */

#define IFX_IOSS_GPIO_SLEW_EXT(pin)		BIT((pin) * 4U)
#define IFX_IOSS_GPIO_DRIVE_EXT(pin)		(((pin) / 4U) * 4U)
#define IFX_IOSS_GPIO_DRIVE_EXT_SHIFT(pin)	(((pin) % 4U) * 8U)
#define IFX_IOSS_GPIO_DRIVE_EXT_MSK		GENMASK(2, 0)
#define IFX_IOSS_GPIO_DRIVE_EXT_FULL		7U
#define IFX_IOSS_GPIO_DRIVE_EXT_MAX		4U
#define IFX_IOSS_GPIO_CFG_OUT3_MSK		GENMASK(3, 0)
#define IFX_IOSS_GPIO_CFG_OUT3_EXT		8U
#define IFX_IOSS_GPIO_CFG_RES_MSK		GENMASK(3, 0)

#define IFX_IOSS_SMIF0_PORT0		22U
#define IFX_IOSS_SMIF1_PORT0		25U
#define IFX_IOSS_SMIF_PORTS		3U

#define IFX_IOSS_PORT_BIT(node_id, prop, idx)                                  \
	BIT(DT_PROP_BY_IDX(node_id, prop, idx))
#define IFX_IOSS_PORTS(prop)                                                   \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(0, prop),                            \
		    ((DT_INST_FOREACH_PROP_ELEM_SEP(0, prop,                   \
						    IFX_IOSS_PORT_BIT, (|)))), \
		    (0U))

#if defined(CONFIG_PINCTRL_INFINEON_IOSS_MXS40S) || defined(CONFIG_PINCTRL_INFINEON_IOSS_MXS22)
#define IFX_IOSS_DRIVE_EXT_PORTS	UINT32_MAX
#define IFX_IOSS_SLEW_EXT_PORTS		UINT32_MAX
#define IFX_IOSS_DS_CTRL_PORTS		0U
#else
#define IFX_IOSS_DRIVE_EXT_PORTS	IFX_IOSS_PORTS(infineon_drive_ext_ports)
#define IFX_IOSS_SLEW_EXT_PORTS		IFX_IOSS_PORTS(infineon_slew_ext_ports)
#define IFX_IOSS_DS_CTRL_PORTS		IFX_IOSS_PORTS(infineon_ds_ctrl_ports)
#endif /* CONFIG_PINCTRL_INFINEON_IOSS_MXS40S || CONFIG_PINCTRL_INFINEON_IOSS_MXS22 */

struct ifx_ioss_port {
	mem_addr_t hsiom;
	mem_addr_t gpio;
	bool smif;
};

static struct k_spinlock ifx_ioss_lock;

static inline bool ifx_ioss_in_smif(uint32_t port, uint32_t first)
{
	return (port >= first) && (port < (first + IFX_IOSS_SMIF_PORTS));
}

static inline void ifx_ioss_port_get(uint32_t port, struct ifx_ioss_port *prt)
{
	mem_addr_t hsiom = IFX_IOSS_HSIOM_BASE;
	mem_addr_t gpio = IFX_IOSS_GPIO_BASE;
	bool smif = false;

	if (IFX_IOSS_HAS_SMIF0 &&
	    ifx_ioss_in_smif(port, IFX_IOSS_SMIF0_PORT0)) {
		hsiom = IFX_IOSS_SMIF0_HSIOM_BASE;
		gpio = IFX_IOSS_SMIF0_GPIO_BASE;
		port -= IFX_IOSS_SMIF0_PORT0;
		smif = true;
	} else if (IFX_IOSS_HAS_SMIF1 &&
		   ifx_ioss_in_smif(port, IFX_IOSS_SMIF1_PORT0)) {
		hsiom = IFX_IOSS_SMIF1_HSIOM_BASE;
		gpio = IFX_IOSS_SMIF1_GPIO_BASE;
		port -= IFX_IOSS_SMIF1_PORT0;
		smif = true;
	}

	prt->hsiom = hsiom + (port * IFX_IOSS_HSIOM_PRT_SIZE);
	prt->gpio = gpio + (port * IFX_IOSS_GPIO_PRT_SIZE);
	prt->smif = smif;
}

static inline bool ifx_ioss_port_in(uint32_t ports, uint32_t port)
{
	return (port < 32U) && ((ports & BIT(port)) != 0U);
}

static inline int ifx_ioss_drive_sel(uint32_t port, uint32_t drive, uint32_t *sel)
{
	if (ifx_ioss_port_in(IFX_IOSS_DS_CTRL_PORTS, port)) {
		return -ENOTSUP;
	}

	if (IS_ENABLED(CONFIG_PINCTRL_INFINEON_IOSS_MXS22)) {
		*sel = IFX_IOSS_GPIO_DRIVE_EXT_FULL - drive;
		return 0;
	}

	if (!IS_ENABLED(CONFIG_PINCTRL_INFINEON_IOSS_MXS40S) &&
	    ifx_ioss_port_in(IFX_IOSS_DRIVE_EXT_PORTS, port)) {
		if (drive > IFX_IOSS_GPIO_DRIVE_EXT_MAX) {
			return -ENOTSUP;
		}

		*sel = drive;
		return 0;
	}

	switch (drive) {
	case IFX_IOSS_DRIVE_FULL:
		*sel = IFX_IOSS_GPIO_DRIVE_SEL_FULL;
		return 0;
	case IFX_IOSS_DRIVE_HALF:
		*sel = IFX_IOSS_GPIO_DRIVE_SEL_HALF;
		return 0;
	case IFX_IOSS_DRIVE_ONE_FOURTH:
		*sel = IFX_IOSS_GPIO_DRIVE_SEL_QUARTER;
		return 0;
#if defined(CONFIG_PINCTRL_INFINEON_IOSS_MXS40S)
	case IFX_IOSS_DRIVE_ONE_EIGHTH:
		*sel = IFX_IOSS_GPIO_DRIVE_SEL_EIGHTH;
		return 0;
#endif /* CONFIG_PINCTRL_INFINEON_IOSS_MXS40S */
	default:
		return -ENOTSUP;
	}
}

static inline void ifx_ioss_rmw(mem_addr_t reg, uint32_t clr, uint32_t set)
{
	uint32_t val = sys_read32(reg);

	val &= ~clr;
	val |= set;
	sys_write32(val, reg);
}

static void ifx_ioss_configure_slew(mem_addr_t gpio, uint32_t port,
				    uint32_t pin_num, uint32_t pincfg)
{
	bool slow = (pincfg & IFX_IOSS_PINCFG_SLEW_SLOW) != 0U;

	if (ifx_ioss_port_in(IFX_IOSS_SLEW_EXT_PORTS, port)) {
		ifx_ioss_rmw(gpio + IFX_IOSS_GPIO_PRT_CFG_SLEW_EXT,
			     IFX_IOSS_GPIO_SLEW_EXT(pin_num),
			     slow ? IFX_IOSS_GPIO_SLEW_EXT(pin_num) : 0U);
	} else {
		ifx_ioss_rmw(gpio + IFX_IOSS_GPIO_PRT_CFG_OUT,
			     IFX_IOSS_GPIO_SLOW(pin_num),
			     slow ? IFX_IOSS_GPIO_SLOW(pin_num) : 0U);
	}
}

static void ifx_ioss_configure_drive(mem_addr_t gpio, uint32_t port,
				     uint32_t pin_num, uint32_t drive)
{
	uint32_t shift;

	if (ifx_ioss_port_in(IFX_IOSS_DRIVE_EXT_PORTS, port)) {
		shift = IFX_IOSS_GPIO_DRIVE_EXT_SHIFT(pin_num);
		ifx_ioss_rmw(gpio + IFX_IOSS_GPIO_PRT_CFG_DRIVE_EXT +
			     IFX_IOSS_GPIO_DRIVE_EXT(pin_num),
			     IFX_IOSS_GPIO_DRIVE_EXT_MSK << shift,
			     drive << shift);
	} else {
		shift = IFX_IOSS_GPIO_DRIVE_SHIFT(pin_num);
		ifx_ioss_rmw(gpio + IFX_IOSS_GPIO_PRT_CFG_OUT,
			     IFX_IOSS_GPIO_DRIVE_MSK << shift, drive << shift);
	}
}

static void ifx_ioss_configure_out(mem_addr_t gpio, uint32_t port,
				   uint32_t pin_num, uint32_t pincfg,
				   uint32_t drive)
{
	if ((pincfg & IFX_IOSS_PINCFG_SLEW_EN) != 0U) {
		ifx_ioss_configure_slew(gpio, port, pin_num, pincfg);
	}

	if ((pincfg & IFX_IOSS_PINCFG_DRIVE_EN) != 0U) {
		ifx_ioss_configure_drive(gpio, port, pin_num, drive);
	}
}

static void ifx_ioss_configure_out3(mem_addr_t gpio, uint32_t pin_num,
				    uint32_t pincfg)
{
	uint32_t shift = IFX_IOSS_GPIO_CFG_SHIFT(pin_num);
	uint32_t out3 = 0U;
	uint32_t res = 0U;

	if ((pincfg & IFX_IOSS_PINCFG_CFGOUT3) != 0U) {
		out3 = IFX_IOSS_GPIO_CFG_OUT3_EXT;
		res = IFX_IOSS_PINCFG_PULLUP_RES(pincfg);
	}

	ifx_ioss_rmw(gpio + IFX_IOSS_GPIO_PRT_CFG_OUT3,
		     IFX_IOSS_GPIO_CFG_OUT3_MSK << shift, out3 << shift);
	ifx_ioss_rmw(gpio + IFX_IOSS_GPIO_PRT_CFG_RES,
		     IFX_IOSS_GPIO_CFG_RES_MSK << shift, res << shift);
}

static int ifx_ioss_configure_pin(const pinctrl_soc_pin_t *pin)
{
	uint32_t port = IFX_IOSS_PINMUX_PORT(pin->pinmux);
	uint32_t pin_num = IFX_IOSS_PINMUX_PIN(pin->pinmux);
	uint32_t hsiom = IFX_IOSS_PINMUX_HSIOM(pin->pinmux);
	uint32_t cfg = pin->pincfg & IFX_IOSS_GPIO_CFG_MSK;
	uint32_t cfg_shift = IFX_IOSS_GPIO_CFG_SHIFT(pin_num);
	uint32_t sel_shift = IFX_IOSS_HSIOM_SEL_SHIFT(pin_num);
	struct ifx_ioss_port prt;
	k_spinlock_key_t key;
	uint32_t drive = 0U;
	int ret;

	ifx_ioss_port_get(port, &prt);

	if (prt.smif && ((pin->pincfg & IFX_IOSS_PINCFG_CFGOUT3) != 0U)) {
		return -ENOTSUP;
	}

	if ((pin->pincfg & IFX_IOSS_PINCFG_DRIVE_EN) != 0U) {
		ret = ifx_ioss_drive_sel(port, IFX_IOSS_PINCFG_DRIVE(pin->pincfg),
					 &drive);
		if (ret != 0) {
			return ret;
		}
	}

	key = k_spin_lock(&ifx_ioss_lock);

	if (IS_ENABLED(CONFIG_TRUSTED_EXECUTION_SECURE)) {
		sys_clear_bit(prt.hsiom + IFX_IOSS_HSIOM_NONSEC, pin_num);
	}

	ifx_ioss_rmw(prt.hsiom + IFX_IOSS_HSIOM_PORT_SEL(pin_num),
		     IFX_IOSS_HSIOM_SEL_MSK << sel_shift,
		     (hsiom & IFX_IOSS_HSIOM_SEL_MSK) << sel_shift);

	if (IFX_IOSS_PINCFG_DM(pin->pincfg) == IFX_IOSS_DM_PULLDOWN) {
		sys_write32(BIT(pin_num), prt.gpio + IFX_IOSS_GPIO_PRT_OUT_CLR);
	} else {
		sys_write32(BIT(pin_num), prt.gpio + IFX_IOSS_GPIO_PRT_OUT_SET);
	}

	ifx_ioss_configure_out(prt.gpio, port, pin_num, pin->pincfg, drive);

	if (IS_ENABLED(CONFIG_PINCTRL_INFINEON_IOSS_MXS22) && !prt.smif &&
	    (IFX_IOSS_PINCFG_DM(pin->pincfg) == IFX_IOSS_DM_HIGHZ)) {
		ifx_ioss_configure_out3(prt.gpio, pin_num, pin->pincfg);
	}

	ifx_ioss_rmw(prt.gpio + IFX_IOSS_GPIO_PRT_CFG,
		     IFX_IOSS_GPIO_CFG_MSK << cfg_shift, cfg << cfg_shift);

	k_spin_unlock(&ifx_ioss_lock, key);

	return 0;
}

int pinctrl_configure_pins(const pinctrl_soc_pin_t *pins, uint8_t pin_cnt,
			   uintptr_t reg)
{
	int ret;

	ARG_UNUSED(reg);

	for (uint8_t i = 0U; i < pin_cnt; i++) {
		ret = ifx_ioss_configure_pin(&pins[i]);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}
