/*
 * Copyright 2023-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* -------------------------------------------------------------------------- */
/*                                  Includes                                  */
/* -------------------------------------------------------------------------- */

#include <zephyr/init.h>
#include <zephyr/drivers/bluetooth.h>
#include <zephyr/drivers/bluetooth/hci_lockstep.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/device.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/bluetooth/hci_types.h>
#include <soc.h>
#include <zephyr/pm/policy.h>
#include <zephyr/nvmem.h>

#include <fwk_platform_ble.h>
#include <fwk_platform.h>

#if defined(CONFIG_NXP_SNPS_BLE_CTRL)
#include "ble_controller.h"
#elif defined(CONFIG_NXP_MCXW7X_BLE_CTRL)
#include "controller_api.h"
#endif

/* -------------------------------------------------------------------------- */
/*                                  Definitions                               */
/* -------------------------------------------------------------------------- */

#define DT_DRV_COMPAT nxp_hci_ble

struct hci_data {
	uint8_t packetType;
	uint8_t *data;
	uint16_t len;
};

#define LOG_LEVEL CONFIG_BT_HCI_DRIVER_LOG_LEVEL
LOG_MODULE_REGISTER(bt_driver);

/* Vendor specific commands */
#define HCI_CMD_STORE_BT_CAL_DATA_OCF                   0x61U
#define HCI_CMD_STORE_BT_CAL_DATA_PARAM_LENGTH          32U
#define HCI_CMD_STORE_BT_CAL_DATA_ANNEX100_OCF          0xFFU
#define HCI_CMD_STORE_BT_CAL_DATA_PARAM_ANNEX100_LENGTH 16U
#define HCI_CMD_SET_BT_SLEEP_MODE_OCF                   0x23U
#define HCI_CMD_SET_BT_SLEEP_MODE_PARAM_LENGTH          3U
#define HCI_CMD_BT_HOST_SLEEP_CONFIG_OCF                0x59U
#define HCI_CMD_BT_HOST_SLEEP_CONFIG_PARAM_LENGTH       2U
#define HCI_CMD_BT_HOST_SET_MAC_ADDR_PARAM_LENGTH       8U
#define HCI_BT_MAC_ADDR_CRC_SEED                        0xFFFFFFFFU
#define HCI_SET_MAC_ADDR_CMD                            0x0022U
#define BT_USER_BD                                      254
#define BD_ADDR_OUI                                     0x37U, 0x60U, 0x00U
#define BD_ADDR_OUI_PART_SIZE                           3U
#define BD_ADDR_UUID_PART_SIZE                          3U

#if !defined(CONFIG_HCI_NXP_ENABLE_AUTO_SLEEP)
#define nxp_bt_set_host_sleep_config()       0
#define nxp_bt_enable_controller_autosleep() 0
#endif

#if !defined(CONFIG_BT_HCI_SET_PUBLIC_ADDR)
#define bt_nxp_set_mac_address(public_addr) 0
#endif

#if DT_NODE_HAS_STATUS(DT_NODELABEL(standby), okay) && defined(CONFIG_PM) &&                       \
	defined(CONFIG_HCI_NXP_ENABLE_AUTO_SLEEP)
#define HCI_NXP_LOCK_STANDBY_BEFORE_SEND
#endif

#if defined(CONFIG_HCI_NXP_SET_CAL_DATA)
#if defined(CONFIG_HCI_NXP_SET_CAL_DATA_ANNEX100)
/* For share antenna case or diversty case(ble only case) */
#define BT_CAL_DATA_ANNEX_FRONT_END_LOSS 0x03U
#else
/* For dual ant case */
#define BT_CAL_DATA_ANNEX_FRONT_END_LOSS 0x02U
#endif /* CONFIG_HCI_NXP_SET_CAL_DATA_ANNEX100 */
#else
#define bt_nxp_set_calibration_data() 0
#endif /* CONFIG_HCI_NXP_SET_CAL_DATA */

#if defined(CONFIG_HCI_NXP_SET_CAL_DATA_ANNEX100)
#if defined(CONFIG_HCI_NXP_ANT_DIVERSITY_ANT1) || defined(CONFIG_HCI_NXP_ANT_DIVERSITY_ANT2)
/* For share antenna case or ant2 with external FEM(ble only case) */
#define BT_CAL_DATA_ANNEX_100_EPA_FEM_MASK_LOW_BYTE 0x02U
#define BT_CAL_DATA_ANNEX_100_LNA_FEM_MASK_LOW_BYTE 0x02U
#elif defined(CONFIG_HCI_NXP_ANT_DIVERSITY_ANT3)
/* diversity case(enable ant3) */
#define BT_CAL_DATA_ANNEX_100_EPA_FEM_MASK_LOW_BYTE 0x0AU
#define BT_CAL_DATA_ANNEX_100_LNA_FEM_MASK_LOW_BYTE 0x0AU
#elif defined(CONFIG_HCI_NXP_ANT_DIVERSITY_ANT4)
/* diversity case(enable ant4) */
#define BT_CAL_DATA_ANNEX_100_EPA_FEM_MASK_LOW_BYTE 0x06U
#define BT_CAL_DATA_ANNEX_100_LNA_FEM_MASK_LOW_BYTE 0x06U
#else
#error "Missing calibration data for annex100"
#endif /* HCI_NXP_ANT_DIVERSITY_ANTx */
#else
#define bt_nxp_set_calibration_data_annex100() 0
#endif /* CONFIG_HCI_NXP_SET_CAL_DATA_ANNEX100 */

/* -------------------------------------------------------------------------- */
/*                               Private memory                               */
/* -------------------------------------------------------------------------- */
#if defined(CONFIG_HCI_NXP_SET_CAL_DATA)
/* clang-format off */
static const uint8_t hci_cal_data_params[] = {
	0x00U,                            /*  Sequence Number : 0x00 */
	0x00U,                            /*  Action : 0x00 */
	0x01U,                            /*  Type : Not use CheckSum */
	0x1CU,                            /*  File Length : 0x1C */
	0x37U,                            /*  BT Annex Type : BT CFG */
	0x71U,                            /*  Checksum : 0x71 */
	0x1CU,                            /*  Annex Length LSB: 0x001C */
	0x00U,                            /*  Annex Length MSB: 0x001C */
	0xFFU,                            /*  Pointer For Next Annex[0] : 0xFFFFFFFF */
	0xFFU,                            /*  Pointer For Next Annex[1] : 0xFFFFFFFF */
	0xFFU,                            /*  Pointer For Next Annex[2] : 0xFFFFFFFF */
	0xFFU,                            /*  Pointer For Next Annex[3] : 0xFFFFFFFF */
	0x01U,                            /*  Annex Version : 0x01 */
	0x7CU,                            /*  External Xtal Calibration Value : 0x7C */
	0x04U,                            /*  Initial TX Power : 0x04 */
	BT_CAL_DATA_ANNEX_FRONT_END_LOSS, /*  Front End Loss : 0x02 or 0x03 */
	/*
	 * BT Options :
	 * BIT[0]] Force Class 2 operation = 0
	 * BIT[1]] Disable Pwr Control for class 2= 0
	 * BIT[2]] MiscFlag(to indicagte external XTAL) = 0
	 * BIT[3] Used Internal Sleep Clock = 1
	 * BIT[4] BT AOA location support = 0
	 * BIT[5] Force Class 1 mode = 1
	 * BIT[7:6] Reserved
	 */
	0x28U,
	0x00U, /*  AOANumberOfAntennas: 0x00 */
	0x00U, /*  RSSI Golden Low : 0 */
	0x00U, /*  RSSI Golden High : 0 */
	0xC0U, /*  UART Baud Rate[0] : 0x002DC6C0(3000000) */
	0xC6U, /*  UART Baud Rate[1] : 0x002DC6C0(3000000) */
	0x2DU, /*  UART Baud Rate[2] : 0x002DC6C0(3000000) */
	0x00U, /*  UART Baud Rate[3] : 0x002DC6C0(3000000) */
	0x00U, /*  BdAddress[0] : 0x000000000000 */
	0x00U, /*  BdAddress[1] : 0x000000000000 */
	0x00U, /*  BdAddress[2] : 0x000000000000 */
	0x00U, /*  BdAddress[3] : 0x000000000000 */
	0x00U, /*  BdAddress[4] : 0x000000000000 */
	0x00U, /*  BdAddress[5] : 0x000000000000 */
	/*
	 * Encr_Key_Len[3:0]: MinEncrKeyLen = 0x0
	 * Encr_Key_Len[7:4]: MaxEncrKeyLen = 0xF
	 */
	0xF0U,
	0x00U, /*  RegionCode : 0x00 */
};
/* clang-format on */

#if defined(CONFIG_HCI_NXP_SET_CAL_DATA_ANNEX100)
/*
 * a.The following parameters are used in three cases,
 *    1.For share antenna case or ant2 with external FEM(ble only case).
 *    2.diversity case(enable ant3)
 *    3.diversity case(enable ant4)
 */
static const uint8_t hci_cal_data_annex100_params[] = {
	0x64U, /*  Annex Type : 0x64 */
	0x00U, /*  CheckSum: Annex100 ignores checksum */
	0x10U, /*  Length-In-Byte : 0x0010 */
	0x00U, /*  Length-In-Byte : 0x0010 */
	0xFFU, /* Pointer for next annex structure : 0xFFFFFFFF */
	0xFFU, /* Pointer for next annex structure : 0xFFFFFFFF */
	0xFFU, /* Pointer for next annex structure : 0xFFFFFFFF */
	0xFFU, /* Pointer for next annex structure : 0xFFFFFFFF */
	0x01U, /* Ext_PA Gain : Bit[7:1]   Ext_PA Present : Bit[0] */
	0x00U, /* Ext_Ant Gain : Bit[4:1]   Ext_Ant Present : Bit[0] */
	BT_CAL_DATA_ANNEX_100_EPA_FEM_MASK_LOW_BYTE, /* BT_HW_INFO_EPA_FEM_Mask */
	0x00U,                                       /* BT_HW_INFO_EPA_FEM_Mask */
	0x01U, /* Ext_LNA Present : Bit[0]   Ext_LNA Gain : Bit[7:1] */
	0x00U, /* multipurpose mask */
	BT_CAL_DATA_ANNEX_100_LNA_FEM_MASK_LOW_BYTE, /* BT / LE ext LNA FEM BITMASK */
	0x00U,                                       /* BT / LE ext LNA FEM BITMASK */
};
#endif /* CONFIG_HCI_NXP_SET_CAL_DATA_ANNEX100 */
#endif /* CONFIG_HCI_NXP_SET_CAL_DATA */

/* -------------------------------------------------------------------------- */
/*                             Private functions                              */
/* -------------------------------------------------------------------------- */

struct bt_nxp_data {
	/* bt_hci_driver_data must be first */
	struct bt_hci_driver_data common;
	struct bt_hci_lockstep lockstep;
};

int nxp_nbu_set_tx_power(int8_t level_dbm, uint8_t handle_type)
{
	int status = 0;
#if defined(CONFIG_NXP_SNPS_BLE_CTRL)
	if (handle_type == BT_HCI_VS_LL_HANDLE_TYPE_CONN) {
		if (kBLEC_Success != BLEController_SetConnectionInitialTxPowerDbm(level_dbm)) {
			status = -EIO;
		}
	} else {
		if (kBLEC_Success != BLEController_SetTxPowerDbm(level_dbm)) {
			status = -EIO;
		}
	}
#elif defined(CONFIG_NXP_MCXW7X_BLE_CTRL)
	if (handle_type == BT_HCI_VS_LL_HANDLE_TYPE_CONN) {
		if (Controller_SetTxPowerLevelDbm(level_dbm, gConnTxChannel_c) !=
		    KOSA_StatusSuccess) {
			status = -EIO;
		}
	} else {
		if (Controller_SetTxPowerLevelDbm(level_dbm, gAdvTxChannel_c) !=
		    KOSA_StatusSuccess) {
			status = -EIO;
		}
	}
#else
	status = -ENOENT;
#endif
	return status;
}

#if defined(CONFIG_HCI_NXP_ENABLE_AUTO_SLEEP) || defined(CONFIG_HCI_NXP_SET_CAL_DATA) ||           \
	defined(CONFIG_BT_HCI_SET_PUBLIC_ADDR)
/* The caller frames each command in a buffer of its own size, so that a build
 * reserves stack only for the commands it sends.
 */
static int nxp_bt_send_vs_command(uint16_t opcode, struct net_buf_simple *cmd)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));
	struct bt_nxp_data *data = dev->data;

	return bt_hci_lockstep_cmd_send_sync(&data->lockstep, opcode, cmd, NULL);
}
#endif

#if defined(CONFIG_HCI_NXP_ENABLE_AUTO_SLEEP)
static int nxp_bt_enable_controller_autosleep(void)
{
	uint16_t opcode = BT_OP(BT_OGF_VS, HCI_CMD_SET_BT_SLEEP_MODE_OCF);
	const uint8_t params[HCI_CMD_SET_BT_SLEEP_MODE_PARAM_LENGTH] = {
		0x02U, /* Auto sleep enable */
		0x00U, /* Idle timeout LSB */
		0x00U  /* Idle timeout MSB */
	};

	BT_HCI_PKT_CMD_DEFINE(cmd, sizeof(params));

	(void)net_buf_simple_add_mem(&cmd, params, sizeof(params));

	/* Send the command */
	return nxp_bt_send_vs_command(opcode, &cmd);
}

static int nxp_bt_set_host_sleep_config(void)
{
	uint16_t opcode = BT_OP(BT_OGF_VS, HCI_CMD_BT_HOST_SLEEP_CONFIG_OCF);
	const uint8_t params[HCI_CMD_BT_HOST_SLEEP_CONFIG_PARAM_LENGTH] = {
		0xFFU, /* BT_HIU_WAKEUP_INBAND */
		0xFFU, /* BT_HIU_WAKE_GAP_WAIT_FOR_IRQ */
	};

	BT_HCI_PKT_CMD_DEFINE(cmd, sizeof(params));

	(void)net_buf_simple_add_mem(&cmd, params, sizeof(params));

	/* Send the command */
	return nxp_bt_send_vs_command(opcode, &cmd);
}
#endif /* CONFIG_HCI_NXP_ENABLE_AUTO_SLEEP */

#if defined(CONFIG_HCI_NXP_SET_CAL_DATA)
static int bt_nxp_set_calibration_data(void)
{
	uint16_t opcode = BT_OP(BT_OGF_VS, HCI_CMD_STORE_BT_CAL_DATA_OCF);

	BT_HCI_PKT_CMD_DEFINE(cmd, sizeof(hci_cal_data_params));

	(void)net_buf_simple_add_mem(&cmd, hci_cal_data_params, sizeof(hci_cal_data_params));

	/* Send the command */
	return nxp_bt_send_vs_command(opcode, &cmd);
}

#if defined(CONFIG_HCI_NXP_SET_CAL_DATA_ANNEX100)
static int bt_nxp_set_calibration_data_annex100(void)
{
	uint16_t opcode = BT_OP(BT_OGF_VS, HCI_CMD_STORE_BT_CAL_DATA_ANNEX100_OCF);

	BT_HCI_PKT_CMD_DEFINE(cmd, sizeof(hci_cal_data_annex100_params));

	(void)net_buf_simple_add_mem(&cmd, hci_cal_data_annex100_params,
				     sizeof(hci_cal_data_annex100_params));

	/* Send the command */
	return nxp_bt_send_vs_command(opcode, &cmd);
}
#endif /* CONFIG_HCI_NXP_SET_CAL_DATA_ANNEX100 */

#endif /* CONFIG_HCI_NXP_SET_CAL_DATA */

#if defined(CONFIG_BT_HCI_SET_PUBLIC_ADDR)
#if DT_INST_NODE_HAS_PROP(0, nvmem_cells)
#define BD_ADDR_NVMEM_CELL(node_id, prop, idx) NVMEM_CELL_GET_BY_IDX(node_id, idx),

/* Candidate BD address cells (MSB first), in order of precedence */
static const struct nvmem_cell bd_addr_cells[] = {
	DT_FOREACH_PROP_ELEM(DT_DRV_INST(0), nvmem_cells, BD_ADDR_NVMEM_CELL)};

/**
 * @brief Get the BD address provisioned in non-volatile memory
 *
 * Cells are tried in the order given by the nvmem-cells property. A cell is skipped
 * if it cannot be read or if it is blank (all 0x00 or all 0xff).
 *
 * @param addr Buffer for the address, least significant byte first
 * @return 0 if a provisioned address was found, negative errno otherwise
 */
static int bt_nxp_get_provisioned_addr(uint8_t addr[BT_ADDR_SIZE])
{
	uint8_t raw[BT_ADDR_SIZE];

	ARRAY_FOR_EACH(bd_addr_cells, i) {
		const struct nvmem_cell *cell = &bd_addr_cells[i];
		bool blank_00 = true;
		bool blank_ff = true;
		int ret;

		if (cell->size != BT_ADDR_SIZE) {
			LOG_WRN("BD address cell %zu has unexpected size %zu", i, cell->size);
			continue;
		}

		ret = nvmem_cell_read(cell, raw, 0, sizeof(raw));
		if (ret < 0) {
			LOG_DBG("BD address cell %zu not readable: %d", i, ret);
			continue;
		}

		ARRAY_FOR_EACH(raw, j) {
			blank_00 &= (raw[j] == 0x00U);
			blank_ff &= (raw[j] == 0xFFU);
		}

		if (blank_00 || blank_ff) {
			LOG_DBG("BD address cell %zu not provisioned", i);
			continue;
		}

		/* Stored MSB first, HCI expects LSB first */
		sys_memcpy_swap(addr, raw, sizeof(raw));
		return 0;
	}

	return -ENOENT;
}
#endif /* DT_INST_NODE_HAS_PROP(0, nvmem_cells) */

static int bt_nxp_set_mac_address(const bt_addr_t *public_addr)
{
	uint8_t bd_addr[BT_ADDR_SIZE] = {0};
	uint16_t opcode = BT_OP(BT_OGF_VS, HCI_SET_MAC_ADDR_CMD);
	uint8_t addr_oui[BD_ADDR_OUI_PART_SIZE] = {BD_ADDR_OUI};
	uint8_t uid[16] = {0};
	uint8_t uid_len;
	uint32_t unique_val_crc = 0;
	uint8_t params[HCI_CMD_BT_HOST_SET_MAC_ADDR_PARAM_LENGTH] = {BT_USER_BD, 0x06U};

	BT_HCI_PKT_CMD_DEFINE(cmd, sizeof(params));

	/* If no public address is provided by the user, use a unique address made
	 * from the device's UID (unique ID)
	 */
	if (bt_addr_eq(public_addr, BT_ADDR_ANY) || bt_addr_eq(public_addr, BT_ADDR_NONE)) {
#if DT_INST_NODE_HAS_PROP(0, nvmem_cells)
		if (bt_nxp_get_provisioned_addr(bd_addr) == 0) {
			LOG_INF("Using BD address provisioned in NVM");
			goto send;
		}
#endif
		PLATFORM_GetMCUUid(uid, &uid_len);

		if (uid_len > 0) {
			/* Calculate a 32-bit IEEE CRC over the entire unique ID (uid)
			 * Initial CRC value is 0xFFFFFFFFU for maximum randomization
			 */
			unique_val_crc = crc32_ieee_update(HCI_BT_MAC_ADDR_CRC_SEED, uid, uid_len);
			/* Copy the lower 3 bytes (24 bits) of the CRC result */
			memcpy((void *)bd_addr, (const void *)&unique_val_crc,
			       BD_ADDR_UUID_PART_SIZE);
		} else {
			LOG_ERR("UUID is empty, cannot generate address.");
			return -EFAULT;
		}

		/* Set 3 MSB of MAC address from OUI */
		memcpy((void *)(bd_addr + BD_ADDR_UUID_PART_SIZE), (void *)addr_oui,
		       BD_ADDR_OUI_PART_SIZE);
	} else {
		bt_addr_copy((bt_addr_t *)bd_addr, public_addr);
	}

#if DT_INST_NODE_HAS_PROP(0, nvmem_cells)
send:
#endif
	memcpy(&params[2], (const void *)bd_addr, BD_ADDR_UUID_PART_SIZE + BD_ADDR_OUI_PART_SIZE);

	(void)net_buf_simple_add_mem(&cmd, params, sizeof(params));

	/* Send the command */
	return nxp_bt_send_vs_command(opcode, &cmd);
}
#endif /* CONFIG_BT_HCI_SET_PUBLIC_ADDR */

static bool is_hci_event_discardable(const uint8_t *evt_data, size_t len,
				     bool *truncated)
{
	bool ret = false;
	uint8_t evt_type = evt_data[0];

	*truncated = false;

	switch (evt_type) {
	case BT_HCI_EVT_LE_META_EVENT: {
		if (len <= sizeof(struct bt_hci_evt_hdr)) {
			*truncated = true;
			return false;
		}

		uint8_t subevt_type = evt_data[sizeof(struct bt_hci_evt_hdr)];

		switch (subevt_type) {
		case BT_HCI_EVT_LE_ADVERTISING_REPORT:
			ret = true;
			break;
#if defined(CONFIG_BT_EXT_ADV)
		case BT_HCI_EVT_LE_EXT_ADVERTISING_REPORT: {
			const size_t ext_adv_off = BT_HCI_EVT_HDR_SIZE +
				sizeof(struct bt_hci_evt_le_meta_event);
			const struct bt_hci_evt_le_ext_advertising_report *adv;
			uint16_t adv_evt_type;
			const size_t min_len = ext_adv_off + sizeof(*adv) +
				sizeof(adv->adv_info[0].evt_type);

			if (len < min_len) {
				*truncated = true;
				return false;
			}

			adv = (const void *)&evt_data[ext_adv_off];
			adv_evt_type =
				sys_le16_to_cpu(adv->adv_info[0].evt_type);

			return (adv->num_reports == 1) &&
			       ((adv_evt_type & BT_HCI_LE_ADV_EVT_TYPE_LEGACY) != 0);
		}
#endif
		default:
			break;
		}
	} break;

	default:
		break;
	}

	return ret;
}

static struct net_buf *bt_evt_recv(uint8_t *data, size_t len)
{
	struct net_buf *buf;
	uint8_t payload_len;
	uint8_t evt_hdr;
	bool discardable_evt;
	bool truncated;
	size_t space_in_buffer;

	/* Data Check */
	if (len < BT_HCI_EVT_HDR_SIZE) {
		LOG_ERR("Event header is missing");
		return NULL;
	}
	payload_len = data[1];
	evt_hdr = data[0];

	if ((len - BT_HCI_EVT_HDR_SIZE) != payload_len) {
		LOG_ERR("Event payload length is incorrect");
		return NULL;
	}

	discardable_evt = is_hci_event_discardable(data, len, &truncated);
	if (truncated) {
		LOG_ERR("Truncated HCI event fields (evt=0x%02x, len=%zu)",
			evt_hdr, len);
		return NULL;
	}

	/* Allocate a buffer for the HCI Event */
	buf = bt_buf_get_evt(evt_hdr, discardable_evt, (discardable_evt ? K_NO_WAIT : K_FOREVER));

	if (buf) {
		space_in_buffer = net_buf_tailroom(buf);
		if (len > space_in_buffer) {
			LOG_ERR("Buffer size error,INFO : evt_hdr=%d, data_len=%zu, buf_size=%zu",
				evt_hdr, len, space_in_buffer);
			net_buf_unref(buf);
			return NULL;
		}
		/* Copy the data to the buffer */
		net_buf_add_mem(buf, data, len);
	} else {
		if (discardable_evt) {
			LOG_DBG("Discardable buffer pool full, ignoring event");
		} else {
			LOG_ERR("No available event buffers!");
		}
		return NULL;
	}

	return buf;
}

static struct net_buf *bt_acl_recv(uint8_t *data, size_t len)
{
	struct net_buf *buf;
	uint16_t payload_len;

	/* Data Check */
	if (len < BT_HCI_ACL_HDR_SIZE) {
		LOG_ERR("ACL header is missing");
		return NULL;
	}
	memcpy((void *)&payload_len, (void *)&data[2], 2);
	if ((len - BT_HCI_ACL_HDR_SIZE) != payload_len) {
		LOG_ERR("ACL payload length is incorrect");
		return NULL;
	}
	/* Allocate a buffer for the received data */
	buf = bt_buf_get_rx(BT_BUF_ACL_IN, K_NO_WAIT);

	if (buf) {
		if (len > net_buf_tailroom(buf)) {
			LOG_ERR("Buffer doesn't have enough space to store the data");
			net_buf_unref(buf);
			return NULL;
		}
		/* Copy the data to the buffer */
		net_buf_add_mem(buf, data, len);
	} else {
		LOG_ERR("ACL buffer is empty");
		return NULL;
	}

	return buf;
}

static void process_rx(uint8_t packetType, uint8_t *data, uint16_t len)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));
	struct bt_nxp_data *drv_data = dev->data;
	struct net_buf *buf;

	switch (packetType) {
	case BT_HCI_H4_EVT:
		/* create a buffer and fill it out with event data  */
		buf = bt_evt_recv(data, len);
		break;
	case BT_HCI_H4_ACL:
		/* create a buffer and fill it out with ACL data  */
		buf = bt_acl_recv(data, len);
		break;
	default:
		buf = NULL;
		LOG_ERR("Unknown HCI type");
	}

	if (buf == NULL) {
		return;
	}

	/* Responses to the driver's own commands, sent while opening */
	if (bt_hci_lockstep_feed(&drv_data->lockstep, buf->data, buf->len)) {
		net_buf_unref(buf);
		return;
	}

	/* Provide the buffer to the host */
	bt_hci_recv(dev, buf);
}

#if defined(CONFIG_HCI_NXP_RX_THREAD)

K_MSGQ_DEFINE_STATIC_TYPE(rx_msgq, struct hci_data, CONFIG_HCI_NXP_RX_MSG_QUEUE_SIZE);

/* Semaphore used by bt_nxp_rx_drain() to wait until bt_rx_thread has
 * acknowledged the drain sentinel.
 */
static K_SEM_DEFINE(rx_drain_sem, 0, 1);

static void bt_rx_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct hci_data hci_rx_frame;

	while (true) {
		if (k_msgq_get(&rx_msgq, &hci_rx_frame, K_FOREVER) < 0) {
			LOG_ERR("Failed to get RX data from message queue");
			continue;
		}
		/* A sentinel frame (data == NULL) is posted by bt_nxp_rx_drain()
		 * to mark the boundary between pre-close and post-open frames.
		 * Acknowledge it and skip process_rx() so that close() knows all
		 * earlier frames have been fully processed.
		 */
		if (hci_rx_frame.data == NULL) {
			k_sem_give(&rx_drain_sem);
			continue;
		}
		process_rx(hci_rx_frame.packetType, hci_rx_frame.data, hci_rx_frame.len);
		k_free(hci_rx_frame.data);
	}
}

K_KERNEL_THREAD_DEFINE(nxp_hci_rx_thread, CONFIG_BT_DRV_RX_STACK_SIZE, bt_rx_thread, NULL, NULL,
		       NULL, K_PRIO_COOP(CONFIG_BT_DRIVER_RX_HIGH_PRIO), 0, 0);

/* Drain all frames that bt_rx_thread may be holding or that are buffered
 * in rx_msgq, then wait until the thread acknowledges the drain barrier.
 *
 * When bt_rx_thread is blocked in k_msgq_get(K_FOREVER), k_msgq_put()
 * copies the frame directly into the thread's stack buffer without
 * incrementing msgq->used_msgs (kernel/msg_q.c).  A K_NO_WAIT drain
 * loop therefore misses any frame the thread already holds.  To close
 * this gap: drain the queue buffer first, then post a sentinel frame
 * (data == NULL) with K_FOREVER.  Because the queue is FIFO, when
 * bt_rx_thread dequeues the sentinel it has already processed every
 * frame that arrived before close.  Waiting on rx_drain_sem guarantees
 * that no pre-close packet can escape into the next session.
 */
static void bt_nxp_rx_drain(void)
{
	struct hci_data hci_rx_frame;
	struct hci_data sentinel = {0}; /* data == NULL marks the drain barrier */

	/* Free any frames sitting in the queue buffer. */
	while (k_msgq_get(&rx_msgq, &hci_rx_frame, K_NO_WAIT) == 0) {
		k_free(hci_rx_frame.data);
	}

	/* Post the sentinel and wait for bt_rx_thread to acknowledge it. */
	(void)k_msgq_put(&rx_msgq, &sentinel, K_FOREVER);
	k_sem_take(&rx_drain_sem, K_FOREVER);
}

static void hci_rx_cb(uint8_t packetType, uint8_t *data, uint16_t len)
{
	struct hci_data hci_rx_frame;
	int ret;

	hci_rx_frame.packetType = packetType;
	hci_rx_frame.data = k_malloc(len);

	if (!hci_rx_frame.data) {
		LOG_ERR("Failed to allocate RX buffer");
		return;
	}

	memcpy(hci_rx_frame.data, data, len);
	hci_rx_frame.len = len;

	ret = k_msgq_put(&rx_msgq, &hci_rx_frame, K_NO_WAIT);
	if (ret < 0) {
		LOG_ERR("Failed to push RX data to message queue: %d", ret);
		k_free(hci_rx_frame.data);
	}
}

#else  /* CONFIG_HCI_NXP_RX_THREAD */

static void hci_rx_cb(uint8_t packetType, uint8_t *data, uint16_t len)
{
	process_rx(packetType, data, len);
}
#endif /* CONFIG_HCI_NXP_RX_THREAD */

/**
 * @brief Send a vendor-specific command complete event back to host
 *
 * @param opcode The command opcode
 * @param status The status to return (0 = success)
 */
static void bt_nxp_send_vs_cmd_complete(const struct device *dev, uint16_t opcode, uint8_t status)
{
	struct net_buf *buf;
	uint8_t *pckt;

	buf = bt_buf_get_evt(BT_HCI_EVT_CMD_COMPLETE, false, K_NO_WAIT);
	if (buf == NULL) {
		LOG_ERR("Failed to allocate buffer for complete event");
		return;
	}

	/*
	 * Command Complete Event:
	 * [0] Event Code
	 * [1] Param Length
	 * [2] Ncmd
	 * [3 - 4] Opcode
	 * [5] Status
	 */
	pckt = net_buf_add(buf, BT_HCI_EVT_HDR_SIZE + sizeof(struct bt_hci_evt_cmd_complete) + 1U);
	pckt[0U] = BT_HCI_EVT_CMD_COMPLETE;
	pckt[1U] = sizeof(struct bt_hci_evt_cmd_complete) + 1U;
	pckt[2U] = 1U;
	sys_put_le16(opcode, &pckt[3U]);
	pckt[5U] = status;

	bt_hci_recv(dev, buf);
}

static int bt_nxp_process_tx_power_cmd(const uint8_t *params, uint8_t params_len)
{
	int8_t level_dbm;
	uint8_t handle_type;
	uint16_t handle;
	int8_t status = 0;

	do {
		/* Zephyr's VS TX power command format:
		 * - handle_type: 1 byte (0=adv, 1=conn)
		 * - handle: 2 bytes
		 * - tx_power: 1 byte
		 */
		if ((params == NULL) ||
		    (params_len < sizeof(struct bt_hci_cp_vs_write_tx_power_level))) {
			status = -EINVAL;
			break;
		}

		handle_type = params[0U];
		handle = sys_get_le16(&params[1U]);
		level_dbm = (int8_t)params[3U];

		LOG_DBG("TX Power: level=%d dBm, type=%d, handle=0x%04x", level_dbm, handle_type,
			handle);

		if (nxp_nbu_set_tx_power(level_dbm, handle_type) != 0U) {
			status = -EIO;
			break;
		}
	} while (false);

	return status;
}

/**
 * @brief Check and process vendor-specific commands
 *
 * @param buf HCI buffer
 * @return true if correctly handled
 */
static bool bt_nxp_process_vs_command(const struct device *dev, struct net_buf *buf)
{
	bool handled = false;
	uint16_t opcode;
	uint8_t param_len;
	const uint8_t *params;
	int ret;

	if (buf->len < BT_HCI_CMD_HDR_SIZE + 1U) {
		return false;
	}

	if (buf->data[0] != BT_HCI_H4_CMD) {
		return false;
	}

	opcode = sys_get_le16(buf->data + 1U);
	/* Is it a vendor command? */
	if (BT_OGF(opcode) != BT_OGF_VS) {
		return false;
	}

	param_len = buf->data[3U];

	/* Validate that buffer contains all claimed parameters */
	if (buf->len < (BT_HCI_CMD_HDR_SIZE + param_len + 1U)) {
		LOG_WRN("VS command buffer too short: len=%u, expected=%u", buf->len,
			BT_HCI_CMD_HDR_SIZE + param_len + 1U);
		return false;
	}

	params = &buf->data[4];

	/* Handle commands */
	switch (opcode) {
	case BT_HCI_OP_VS_WRITE_TX_POWER_LEVEL:
		LOG_DBG("Processing VS TX Power command");
		ret = bt_nxp_process_tx_power_cmd(params, param_len);
		/* Send command complete back to host */
		bt_nxp_send_vs_cmd_complete(dev, opcode, (ret == 0) ? 0x0U : 0x1U);
		handled = true;
		break;

	default:
		/* Unknown VS command */
		break;
	}

	return handled;
}

static int bt_nxp_send_raw(const struct device *dev, const uint8_t *pkt, size_t len)
{
	ARG_UNUSED(dev);

#if defined(HCI_NXP_LOCK_STANDBY_BEFORE_SEND)
	/* Sending an HCI message requires to wake up the controller core if it's asleep.
	 * Platform controllers may send responses using non wakeable interrupts which can
	 * be lost during standby usage.
	 * Blocking standby usage until the HCI message is sent.
	 */
	pm_policy_state_lock_get(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
#endif
	PLATFORM_SendHciMessage((uint8_t *)pkt, len);
#if defined(HCI_NXP_LOCK_STANDBY_BEFORE_SEND)
	pm_policy_state_lock_put(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
#endif

	return 0;
}

static int bt_nxp_send(const struct device *dev, struct net_buf *buf)
{
	int ret;

	if (bt_nxp_process_vs_command(dev, buf)) {
		LOG_DBG("VS command handled");
		net_buf_unref(buf);
		return 0;
	}

	ret = bt_nxp_send_raw(dev, buf->data, buf->len);
	if (ret != 0) {
		return ret;
	}

	net_buf_unref(buf);

	return 0;
}

static int bt_nxp_vnd_init(const struct device *dev)
{
	struct bt_nxp_data *data = dev->data;
	int ret = 0;

	do {
		if (IS_ENABLED(CONFIG_HCI_NXP_SET_CAL_DATA)) {
			ret = bt_nxp_set_calibration_data();
			if (ret < 0) {
				LOG_ERR("Failed to set calibration data");
				break;
			}
			if (IS_ENABLED(CONFIG_HCI_NXP_SET_CAL_DATA_ANNEX100)) {
				/* After send annex55 to CPU2, CPU2 need reset,
				 * a delay of at least 20ms is required to continue sending annex100
				 */
				k_sleep(Z_TIMEOUT_MS(20));

				/* The reset controller allows one command again without
				 * announcing it.
				 */
				bt_hci_lockstep_reset(&data->lockstep);

				ret = bt_nxp_set_calibration_data_annex100();
				if (ret < 0) {
					LOG_ERR("Failed to set calibration data");
					break;
				}
			}
		}

		if (IS_ENABLED(CONFIG_HCI_NXP_ENABLE_AUTO_SLEEP)) {
			ret = nxp_bt_set_host_sleep_config();
			if (ret < 0) {
				LOG_ERR("Failed to set host sleep config");
				break;
			}

			ret = nxp_bt_enable_controller_autosleep();
			if (ret < 0) {
				LOG_ERR("Failed to configure controller autosleep");
				break;
			}
		}

		if (IS_ENABLED(CONFIG_BT_HCI_SET_PUBLIC_ADDR)) {
			ret = bt_nxp_set_mac_address(bt_hci_get_public_addr(dev));
			if (ret < 0) {
				LOG_ERR("Failed to set MAC address");
				break;
			}
		}
	} while (false);

	return ret;
}

static int bt_nxp_close(const struct device *dev)
{
	int err;

	err = PLATFORM_SetHciRxCallback(NULL);
	if (err != 0) {
		return err;
	}

#if defined(CONFIG_HCI_NXP_RX_THREAD)
	bt_nxp_rx_drain();
#endif /* CONFIG_HCI_NXP_RX_THREAD */

	return 0;
}

static int bt_nxp_open(const struct device *dev)
{
	struct bt_nxp_data *data = dev->data;
	int ret = 0;

	do {
		ret = PLATFORM_InitBle();
		if (ret < 0) {
			LOG_ERR("Failed to initialize BLE controller");
			break;
		}

		/* Every open() starts a new session with the controller: what it
		 * allowed before does not count.
		 */
		bt_hci_lockstep_reset(&data->lockstep);

		ret = PLATFORM_SetHciRxCallback(hci_rx_cb);
		if (ret < 0) {
			LOG_ERR("BLE HCI RX callback registration failed");
			break;
		}

		ret = PLATFORM_StartHci();
		if (ret == 0) {
			ret = bt_nxp_vnd_init(dev);
		} else {
			LOG_ERR("HCI open failed");
		}

		if (ret < 0) {
			/* A failed open() is not followed by close() */
			(void)bt_nxp_close(dev);
		}
	} while (false);

	return ret;
}

static DEVICE_API(bt_hci, drv) = {
	.open = bt_nxp_open,
	.close = bt_nxp_close,
	.send = bt_nxp_send,
};

static int bt_nxp_init(const struct device *dev)
{
	struct bt_nxp_data *data = dev->data;
	int status;
	int ret = 0;

	bt_hci_lockstep_init(&data->lockstep, dev, bt_nxp_send_raw);

	do {
		status = PLATFORM_InitBle();
		if (status < 0) {
			LOG_ERR("BLE Controller initialization failed");
			ret = status;
			break;
		}
	} while (0);

	return ret;
}

#define HCI_DEVICE_INIT(inst)                                                                      \
	static struct bt_nxp_data hci_data_##inst;                                                 \
	static const struct bt_hci_driver_config hci_config_##inst =                               \
		BT_DT_HCI_DRIVER_CONFIG_INST_GET(inst);                                            \
	DEVICE_DT_INST_DEFINE(inst, bt_nxp_init, NULL, &hci_data_##inst, &hci_config_##inst,       \
			      POST_KERNEL, CONFIG_BT_HCI_INIT_PRIORITY, &drv)

/* Only one instance supported right now */
HCI_DEVICE_INIT(0)
