/*
 * SPDX-FileCopyrightText: 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_ETHERNET_DSA_DSA_KSZ9477_H_
#define ZEPHYR_DRIVERS_ETHERNET_DSA_DSA_KSZ9477_H_

#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/sys/util.h>

/*
 * Registers of the Microchip KSZ9477 switch family. A register of more than one byte has
 * its most significant byte at the lowest address.
 */

/* Global Chip ID 0 to 3, read as one value */
#define KSZ9477_REG_CHIP_ID      0x0000U
#define KSZ9477_CHIP_ID_MASK     GENMASK(23, 8)
#define KSZ9477_CHIP_ID_KSZ8567  0x8567U

/* Output Clock Control */
#define KSZ9477_REG_OUTPUT_CLOCK_CTRL 0x0103U
#define KSZ9477_SYNCLKO_ENABLE        BIT(1)

/* Switch Operation */
#define KSZ9477_REG_SWITCH_OPERATION 0x0300U
#define KSZ9477_SOFT_HARDWARE_RESET  BIT(1)
#define KSZ9477_START_SWITCH         BIT(0)

/* Switch Lookup Engine Control 0 */
#define KSZ9477_REG_LUE_CTRL0         0x0310U
#define KSZ9477_RESERVED_MCAST_ENABLE BIT(2)

/* Switch Lookup Engine Control 1 */
#define KSZ9477_REG_LUE_CTRL1       0x0311U
#define KSZ9477_FLUSH_ADDRESS_TABLE BIT(5)

/* Switch Lookup Engine Control 2 */
#define KSZ9477_REG_LUE_CTRL2         0x0312U
#define KSZ9477_FLUSH_OPTION_MASK    GENMASK(3, 2)
#define KSZ9477_FLUSH_OPTION_DYNAMIC 1U

/* Static Address and Reserved Multicast Table Control. An access clears the start bit. */
#define KSZ9477_REG_STATIC_TABLE_CTRL     0x041cU
#define KSZ9477_RESERVED_TABLE_INDEX_MASK GENMASK(21, 16)
#define KSZ9477_STATIC_TABLE_START        BIT(7)
#define KSZ9477_RESERVED_TABLE_SELECT     BIT(1)

/* The entry of the reserved multicast table: a bit for each port its frames go to */
#define KSZ9477_REG_STATIC_ENTRY2 0x0424U

/* The registers of a port, numbered from 0, start at 0x1000 for the first port */
#define KSZ9477_PORT_REG(port, offset) (((((uint32_t)(port)) + 1U) << 12) | (offset))

/* Port Operation Control 0 */
#define KSZ9477_PORT_OPERATION_CTRL0 0x0020U
#define KSZ9477_TAIL_TAG_ENABLE      BIT(2)

/* Registers of the PHY of a port, two bytes for each register of clause 22 */
#define KSZ9477_PORT_PHY_REG(regad) (0x0100U + ((uint32_t)(regad) << 1))
#define KSZ9477_PHY_REGAD_MAX       0x1fU
/* The registers from this one on are written in pairs of two, see the errata */
#define KSZ9477_PHY_REGAD_PAIRS     0x10U

/* XMII Port Control 0 */
#define KSZ9477_PORT_XMII_CTRL0  0x0300U
#define KSZ9477_XMII_FULL_DUPLEX BIT(6)
#define KSZ9477_XMII_SPEED_100   BIT(4)

/* XMII Port Control 1 */
#define KSZ9477_PORT_XMII_CTRL1          0x0301U
#define KSZ9477_XMII_SPEED_NOT_1000      BIT(6)
#define KSZ9477_XMII_RGMII_DELAY_INGRESS BIT(4)
#define KSZ9477_XMII_RGMII_DELAY_EGRESS  BIT(3)
#define KSZ9477_XMII_MII_MAC_MODE        BIT(2)
#define KSZ9477_XMII_TYPE_MASK           GENMASK(1, 0)
#define KSZ9477_XMII_TYPE_RGMII          0U
#define KSZ9477_XMII_TYPE_RMII           1U
#define KSZ9477_XMII_TYPE_MII            3U

/* Port Control 1, with a bit for each port that frames received on this port may leave from */
#define KSZ9477_PORT_CTRL1 0x0a04U

/* Port MSTP State, of the spanning tree the Port MSTP Pointer selects, the first by default */
#define KSZ9477_PORT_MSTP_STATE   0x0b04U
#define KSZ9477_PORT_TX_ENABLE    BIT(2)
#define KSZ9477_PORT_RX_ENABLE    BIT(1)
#define KSZ9477_PORT_LEARNING_DIS BIT(0)

/**
 * @brief Read a register of the PHY of a port
 *
 * @param dev Switch device
 * @param port Port number, from 0
 * @param regad Register of clause 22
 * @param data Value read
 *
 * @retval 0 Success
 * @retval -ENODEV The switch is not ready
 * @retval -ENXIO The port has no PHY
 * @retval -errno Error of the bus of the switch
 */
int ksz9477_phy_read(const struct device *dev, uint8_t port, uint8_t regad, uint16_t *data);

/**
 * @brief Write a register of the PHY of a port
 *
 * @param dev Switch device
 * @param port Port number, from 0
 * @param regad Register of clause 22
 * @param data Value to write
 *
 * @retval 0 Success
 * @retval -ENODEV The switch is not ready
 * @retval -ENXIO The port has no PHY
 * @retval -errno Error of the bus of the switch
 */
int ksz9477_phy_write(const struct device *dev, uint8_t port, uint8_t regad, uint16_t data);

#endif /* ZEPHYR_DRIVERS_ETHERNET_DSA_DSA_KSZ9477_H_ */
