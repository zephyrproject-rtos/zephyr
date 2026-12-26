/*
 * Copyright (c) 2026 Paul Wedeck
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ctu_ctucanfd

#include <zephyr/drivers/can.h>
#include <zephyr/drivers/pcie/pcie.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/drivers/can/transceiver.h>
#include <assert.h>

#include "can_ctucanfd.h"

LOG_MODULE_REGISTER(ctu_ctucanfd_pci, CONFIG_CAN_LOG_LEVEL);

struct can_ctucanfd_pci_config {
	const struct can_driver_config common;
	struct pcie_dev *pcie;
	void (*irq_config_func)(const struct device *dev);
};

struct can_ctucanfd_pci_filter {
	struct can_filter filter;
	can_rx_callback_t callback;
	void *user_data;
};

struct can_ctucanfd_send_callback {
	can_tx_callback_t callback;
	void *user_data;
};

struct can_ctucanfd_pci_data {
	struct can_driver_data common;
	uintptr_t base_addr;
	struct k_spinlock filter_lck;
	struct can_ctucanfd_pci_filter filters[CONFIG_CAN_CTUCANFD_PCI_MAX_FILTERS];
	struct k_sem tx_sem;
	ATOMIC_DEFINE(txt_available, CTUCAN_MAX_TXT);
	struct can_ctucanfd_send_callback callbacks[CTUCAN_MAX_TXT];
};

static void send_tx_command(const struct device *dev, uint8_t command, uint8_t txt)
{
	struct can_ctucanfd_pci_data *data = dev->data;

	sys_write32(BIT(txt + CTUCAN_TX_COMMAND_TXT_OFF) | command,
		    data->base_addr + CTUCAN_REG_TX_COMMAND_TXTB_INFO);
}

static void write_mode_settings(const struct device *dev, uint32_t set, uint32_t clr)
{
	struct can_ctucanfd_pci_data *data = dev->data;
	uint32_t old_val, new_val;

	old_val = sys_read32(data->base_addr + CTUCAN_REG_MODE_SETTINGS);
	new_val = (old_val & ~clr) | set;
	sys_write32(new_val, data->base_addr + CTUCAN_REG_MODE_SETTINGS);
}

static bool is_txs_done(uint8_t txs)
{
	return txs == CTUCAN_TXS_TOK || txs == CTUCAN_TXS_ERR || txs == CTUCAN_TXS_PER ||
	       txs == CTUCAN_TXS_ABT;
}

static void write_txt(const struct device *dev, uint8_t txt, const struct can_frame *frame)
{
	struct can_ctucanfd_pci_data *data = dev->data;
	uintptr_t txt_off = data->base_addr + (txt + 1) * CTUCAN_TXT_SIZE;
	uint8_t bytes = can_dlc_to_bytes(frame->dlc);
	uint32_t format_field = FIELD_PREP(CTUCAN_FRAME_FORMAT_DLC, frame->dlc);

	if (frame->flags & CAN_FRAME_RTR) {
		format_field |= CTUCAN_FRAME_FORMAT_RTR;
	}

	if (frame->flags & CAN_FRAME_IDE) {
		format_field |= CTUCAN_FRAME_FORMAT_IDE;
	}

	if (frame->flags & CAN_FRAME_FDF) {
		format_field |= CTUCAN_FRAME_FORMAT_FDF;
	}

	if (frame->flags & CAN_FRAME_BRS) {
		format_field |= CTUCAN_FRAME_FORMAT_BRS;
	}

	sys_write32(format_field, txt_off + CTUCAN_FRAME_FORMAT_W);

	if (frame->flags & CAN_FRAME_IDE) {
		sys_write32(FIELD_PREP(CTUCAN_FRAME_IDENTIFIER_EXT, frame->id),
			    txt_off + CTUCAN_FRAME_IDENTIFIER_W);
	} else {
		sys_write32(FIELD_PREP(CTUCAN_FRAME_IDENTIFIER_BASE, frame->id),
			    txt_off + CTUCAN_FRAME_IDENTIFIER_W);
	}

	if (!(frame->flags & CAN_FRAME_RTR)) {
		memcpy((void *)(txt_off + CTUCAN_FRAME_DATA_W), frame->data, bytes);
	}
}

static void finish_tx(const struct device *dev, uint8_t txt, int status)
{
	struct can_ctucanfd_pci_data *data = dev->data;
	struct can_ctucanfd_send_callback *scb = &data->callbacks[txt];

	if (atomic_test_bit(data->txt_available, txt)) {
		return;
	}

	if (scb->callback) {
		scb->callback(dev, status, scb->user_data);
	}
	scb->callback = NULL;
	scb->user_data = NULL;

	atomic_set_bit(data->txt_available, txt);
	k_sem_give(&data->tx_sem);
}

static void can_ctucanfd_pci_isr_txbhci(const struct device *dev)
{
	struct can_ctucanfd_pci_data *data = dev->data;
	uint32_t tx_status = sys_read32(data->base_addr + CTUCAN_REG_TX_STATUS);
	uint8_t txs;
	int status;

	for (uint8_t txt = 0; txt < CTUCAN_MAX_TXT; txt++) {
		txs = FIELD_GET(CTUCAN_TXS_MASK_IDX(txt), tx_status);

		if (is_txs_done(txs)) {
			send_tx_command(dev, CTUCAN_TX_COMMAND_TXCE, txt);

			if (txs == CTUCAN_TXS_TOK) {
				status = 0;
			} else {
				status = -EIO;
			}

			finish_tx(dev, txt, status);
		}
	}
}

static void trigger_rx_filter(const struct device *dev, struct can_frame *out_frame)
{
	struct can_ctucanfd_pci_data *data = dev->data;
	struct can_ctucanfd_pci_filter filter = {};

	K_SPINLOCK(&data->filter_lck) {
		for (size_t i = 0; i < ARRAY_SIZE(data->filters) && !filter.callback; i++) {
			if (can_frame_matches_filter(out_frame, &data->filters[i].filter)) {
				memcpy(&filter, &data->filters[i],
				       sizeof(struct can_ctucanfd_pci_filter));
			}
		}
	}

	LOG_DBG("received frame id=0x%x with%s matching filter", (int)out_frame->id,
		(!filter.callback ? "out" : ""));

	if (filter.callback) {
		filter.callback(dev, out_frame, filter.user_data);
	}
}

static void recv_frame(const struct device *dev)
{
	struct can_ctucanfd_pci_data *data = dev->data;
	uint32_t format_field, identifier_field;
	struct can_frame out_frame = {};
	uint8_t data_len;

	format_field = sys_read32(data->base_addr + CTUCAN_REG_RX_DATA);
	identifier_field = sys_read32(data->base_addr + CTUCAN_REG_RX_DATA);

	data_len = can_dlc_to_bytes(FIELD_GET(CTUCAN_FRAME_FORMAT_DLC, format_field));

	out_frame.dlc = FIELD_GET(CTUCAN_FRAME_FORMAT_DLC, format_field);

	if (FIELD_GET(CTUCAN_FRAME_FORMAT_IDE, format_field)) {
		out_frame.flags |= CAN_FRAME_IDE;
	}

	if (FIELD_GET(CTUCAN_FRAME_FORMAT_RTR, format_field)) {
		out_frame.flags |= CAN_FRAME_RTR;
		data_len = 0;
	}

	if (FIELD_GET(CTUCAN_FRAME_FORMAT_FDF, format_field)) {
		out_frame.flags |= CAN_FRAME_FDF;
	}

	if (FIELD_GET(CTUCAN_FRAME_FORMAT_BRS, format_field)) {
		out_frame.flags |= CAN_FRAME_BRS;
	}

	if (FIELD_GET(CTUCAN_FRAME_FORMAT_ESI_RSV, format_field)) {
		out_frame.flags |= CAN_FRAME_ESI;
		data_len = 0;
	}

	if (out_frame.flags & CAN_FRAME_IDE) {
		out_frame.id = FIELD_GET(CTUCAN_FRAME_IDENTIFIER_EXT, identifier_field);
	} else {
		out_frame.id = FIELD_GET(CTUCAN_FRAME_IDENTIFIER_BASE, identifier_field);
	}

	/* ignore timestamp fields */
	sys_read32(data->base_addr + CTUCAN_REG_RX_DATA);
	sys_read32(data->base_addr + CTUCAN_REG_RX_DATA);

	for (uint8_t pos = 0; pos < DIV_ROUND_UP(data_len, 4); pos++) {
		out_frame.data_32[pos] = sys_read32(data->base_addr + CTUCAN_REG_RX_DATA);
	}

	trigger_rx_filter(dev, &out_frame);
}

static void can_ctucanfd_pci_isr_rxi(const struct device *dev)
{
	struct can_ctucanfd_pci_data *data = dev->data;
	uint32_t rx_status;

	do {
		rx_status = sys_read32(data->base_addr + CTUCAN_REG_RX_STATUS_SETTINGS);
		if (FIELD_GET(CTUCAN_RX_STATUS_RXE, rx_status)) {
			return;
		}

		if (FIELD_GET(CTUCAN_RX_STATUS_RXMOF, rx_status)) {
			/* skip forward until we reach the start of a new frame */
			sys_read32(data->base_addr + CTUCAN_REG_RX_DATA);
		} else {
			recv_frame(dev);
		}

	} while (true);
}

static void can_ctucanfd_pci_isr(const struct device *dev)
{
	struct can_ctucanfd_pci_data *data = dev->data;
	uint32_t int_stat = sys_read32(data->base_addr + CTUCAN_REG_INT_STAT);

	sys_write32(int_stat, data->base_addr + CTUCAN_REG_INT_STAT);
	if (int_stat & CTUCAN_INT_TXBHCI) {
		can_ctucanfd_pci_isr_txbhci(dev);
	}

	if (int_stat & CTUCAN_INT_RXI) {
		can_ctucanfd_pci_isr_rxi(dev);
	}
}

int can_ctucanfd_pci_add_rx_filter(const struct device *dev, can_rx_callback_t callback,
				   void *user_data, const struct can_filter *filter)
{
	struct can_ctucanfd_pci_data *data = dev->data;
	int filter_id = -ENOSPC;

	if ((filter->flags & ~(CAN_FILTER_IDE)) != 0) {
		LOG_ERR("unsupported CAN filter flags 0x%02x", (int)filter->flags);
		return -ENOTSUP;
	}

	if (!callback) {
		return -EINVAL;
	}

	K_SPINLOCK(&data->filter_lck) {
		for (int i = 0; i < ARRAY_SIZE(data->filters); i++) {
			if (!data->filters[i].callback) {
				filter_id = i;
				break;
			}
		}

		if (filter_id >= 0) {
			data->filters[filter_id].filter = *filter;
			data->filters[filter_id].user_data = user_data;
			data->filters[filter_id].callback = callback;
		}
	}

	return filter_id;
}

void can_ctucanfd_pci_remove_rx_filter(const struct device *dev, int filter_id)
{
	struct can_ctucanfd_pci_data *data = dev->data;

	if (filter_id < 0 || filter_id >= ARRAY_SIZE(data->filters)) {
		LOG_ERR("filter ID %d out of bounds", filter_id);
		return;
	}

	K_SPINLOCK(&data->filter_lck) {
		data->filters[filter_id].callback = NULL;
		data->filters[filter_id].user_data = NULL;
		data->filters[filter_id].filter = (struct can_filter){0};
	}
}

static int can_ctucanfd_pci_get_max_filters(const struct device *dev, bool ide)
{
	struct can_ctucanfd_pci_data *data = dev->data;

	return ARRAY_SIZE(data->filters);
}

static int can_ctucanfd_pci_get_capabilities(const struct device *dev, can_mode_t *cap)
{
	ARG_UNUSED(dev);

	/* The hardware supports loopback and listen only too but qemu does not emulate it :(*/
	*cap = CAN_MODE_NORMAL;

#if defined(CONFIG_CAN_FD_MODE)
	*cap |= CAN_MODE_FD;
#endif

	return 0;
}

static int can_ctucanfd_pci_get_core_clock(const struct device *dev, uint32_t *rate)
{
	/* This is a common value for CAN FD controllers */
	*rate = 80000000;
	return 0;
}

static int can_ctucanfd_pci_set_mode(const struct device *dev, can_mode_t mode)
{
	struct can_ctucanfd_pci_data *data = dev->data;
	can_mode_t supported_modes;

	if (data->common.started) {
		return -EBUSY;
	}

	if (can_ctucanfd_pci_get_capabilities(dev, &supported_modes)) {
		return -EINVAL;
	}

	if ((mode & supported_modes) != mode) {
		return -EINVAL;
	}

	LOG_DBG("new mode 0x%x", (int)mode);
	data->common.mode = mode;
	return 0;
}

int can_ctucanfd_pci_start(const struct device *dev)
{
	struct can_ctucanfd_pci_data *data = dev->data;
	const struct can_ctucanfd_pci_config *config = dev->config;
	uint32_t mode_settings_set;
	int ret;

	if (data->common.started) {
		return -EALREADY;
	}

	if (config->common.phy != NULL) {
		ret = can_transceiver_enable(config->common.phy, data->common.mode);
		if (ret != 0) {
			LOG_ERR("Failed to enable CAN transceiver ret=%d", ret);
			return ret;
		}
	}

	CAN_STATS_RESET(dev);
	data->common.started = true;
	mode_settings_set = CTUCAN_SETTINGS_ENA;

	if (data->common.mode & CAN_MODE_FD) {
		mode_settings_set |= CTUCAN_MODE_FDE;
	}

	if (data->common.mode & CAN_MODE_LISTENONLY) {
		mode_settings_set |= CTUCAN_MODE_BMM;
	}

	if (data->common.mode & CAN_MODE_LOOPBACK) {
		mode_settings_set |= CTUCAN_MODE_STM | CTUCAN_SETTINGS_ILBP;
	}

	write_mode_settings(dev, mode_settings_set,
			    CTUCAN_MODE_BMM | CTUCAN_MODE_FDE | CTUCAN_MODE_STM |
				    CTUCAN_SETTINGS_ILBP);
	LOG_DBG("started");

	return 0;
}

int can_ctucanfd_pci_stop(const struct device *dev)
{
	struct can_ctucanfd_pci_data *data = dev->data;
	const struct can_ctucanfd_pci_config *config = dev->config;
	int ret;

	if (!data->common.started) {
		return -EALREADY;
	}

	data->common.started = false;
	write_mode_settings(dev, 0, CTUCAN_SETTINGS_ENA);
	LOG_DBG("stopped");

	for (uint8_t txt = 0; txt < CTUCAN_MAX_TXT; txt++) {
		finish_tx(dev, txt, -ENETDOWN);
	}

	if (config->common.phy != NULL) {
		ret = can_transceiver_disable(config->common.phy);
		if (ret < 0) {
			LOG_ERR("Failed to disable CAN transceiver ret=%d", ret);
			return ret;
		}
	}

	return 0;
}

static int can_ctucanfd_pci_get_state(const struct device *dev, enum can_state *state,
				      struct can_bus_err_cnt *err_cnt)
{
	struct can_ctucanfd_pci_data *data = dev->data;
	uint16_t ewl_erp_fault_state;
	uint32_t rec_tec;

	if (!data->common.started) {
		*state = CAN_STATE_STOPPED;
		return 0;
	}

	ewl_erp_fault_state = sys_read32(data->base_addr + CTUCAN_REG_EWL_ERP_FAULT_STATE);

	if (err_cnt) {
		rec_tec = sys_read32(data->base_addr + CTUCAN_REG_REC_TEC);
		err_cnt->tx_err_cnt = FIELD_GET(CTUCAN_TEC_MASK, rec_tec);
		err_cnt->rx_err_cnt = FIELD_GET(CTUCAN_REC_MASK, rec_tec);
	}

	if (ewl_erp_fault_state & CTUCAN_FAULT_STATE_BOF) {
		*state = CAN_STATE_BUS_OFF;
	} else if (ewl_erp_fault_state & CTUCAN_FAULT_STATE_ERP) {
		*state = CAN_STATE_ERROR_PASSIVE;
	} else {
		/* technically, ERROR_ACTIVE has its own bit but qemu does not set it :( */
		*state = CAN_STATE_ERROR_ACTIVE;
	}
	return 0;
}

static int can_ctucanfd_pci_send(const struct device *dev, const struct can_frame *msg,
				 k_timeout_t timeout, can_tx_callback_t callback,
				 void *callback_arg)
{
	struct can_ctucanfd_pci_data *data = dev->data;
	uint8_t txt;

	if (!data->common.started) {
		return -ENETDOWN;
	}

	if (((msg->flags & CAN_FRAME_FDF) && !(data->common.mode & CAN_MODE_FD)) ||
	    (!(msg->flags & CAN_FRAME_FDF) && (msg->flags & CAN_FRAME_BRS)) ||
	    (!(msg->flags & CAN_FRAME_FDF) && (msg->dlc > CAN_MAX_DLC)) ||
	    (((msg->flags & (CAN_FRAME_FDF | CAN_FRAME_RTR)) == (CAN_FRAME_FDF | CAN_FRAME_RTR))) ||
	    (msg->dlc > CANFD_MAX_DLC)) {
		return -EINVAL;
	}

	if (msg->flags & CAN_FRAME_ESI) {
		return -ENOTSUP;
	}

	if (k_sem_take(&data->tx_sem, timeout) != 0) {
		LOG_DBG("timeout");
		return -EAGAIN;
	}

	for (txt = 0; txt < CTUCAN_MAX_TXT; txt++) {
		if (atomic_test_and_clear_bit(data->txt_available, txt)) {
			break;
		}
	}

	assert(txt != CTUCAN_MAX_TXT);

	data->callbacks[txt].callback = callback;
	data->callbacks[txt].user_data = callback_arg;

	write_txt(dev, txt, msg);
	send_tx_command(dev, CTUCAN_TX_COMMAND_TXCR, txt);

	return 0;
}

static bool check_timing(const struct can_timing *timing, const struct can_timing *min,
			 const struct can_timing *max)
{
	return IN_RANGE(timing->sjw, min->sjw, max->sjw) &&
	       IN_RANGE(timing->prop_seg, min->prop_seg, max->prop_seg) &&
	       IN_RANGE(timing->phase_seg1, min->phase_seg1, max->phase_seg1) &&
	       IN_RANGE(timing->phase_seg2, min->phase_seg2, max->phase_seg2) &&
	       IN_RANGE(timing->prescaler, min->prescaler, max->prescaler);
}

static void write_timing(const struct device *dev, const struct can_timing *timing,
			 bool data_timing)
{
	struct can_ctucanfd_pci_data *data = dev->data;

	LOG_DBG("writing %stiming: sjw=%d prop_seg=%d seg1=%d seg2=%d prescaler=%d",
		(data_timing ? "data " : ""), (int)timing->sjw, (int)timing->prop_seg,
		(int)timing->phase_seg1, (int)timing->phase_seg2, (int)timing->prescaler);

	uint32_t val = ((uint32_t)timing->sjw) << 27 | ((uint32_t)timing->prop_seg) << 19 |
		       ((uint32_t)timing->phase_seg1) << 7 | ((uint32_t)timing->phase_seg2) << 13 |
		       ((uint32_t)timing->prescaler);

	sys_write32(val, data->base_addr + (data_timing ? CTUCAN_REG_BTR_FD : CTUCAN_REG_BTR));
}

static int can_ctucanfd_pci_set_timing(const struct device *dev, const struct can_timing *timing)
{
	struct can_ctucanfd_pci_data *data = dev->data;

	if (!timing) {
		return -EINVAL;
	}

	if (!check_timing(timing, &CTUCAN_TIMING_MIN, &CTUCAN_TIMING_MAX)) {
		return -EINVAL;
	}

	if (data->common.started) {
		return -EBUSY;
	}

	write_timing(dev, timing, false);
	return 0;
}

#ifdef CONFIG_CAN_FD_MODE

static int can_ctucanfd_pci_set_timing_data(const struct device *dev,
					    const struct can_timing *data_timing)
{
	struct can_ctucanfd_pci_data *data = dev->data;

	if (!data_timing) {
		return -EINVAL;
	}

	if (!check_timing(data_timing, &CTUCAN_TIMING_DATA_MIN, &CTUCAN_TIMING_DATA_MAX)) {
		return -EINVAL;
	}

	if (data->common.started) {
		return -EBUSY;
	}

	write_timing(dev, data_timing, true);
	return 0;
}

#endif /*CONFIG_CAN_FD_MODE*/

static int can_ctucanfd_pci_reset(const struct device *dev)
{
	struct can_ctucanfd_pci_data *data = dev->data;

	write_mode_settings(dev, CTUCAN_MODE_RST, 0);

	if ((sys_read32(data->base_addr + CTUCAN_REG_MODE_SETTINGS) & 0xff) !=
	    CTUCAN_MODE_LOWER_INIT) {
		LOG_ERR("reset failed");
		return -EINVAL;
	}

	return 0;
}

static int setup_bitrate(const struct device *dev)
{
	const struct can_ctucanfd_pci_config *config = dev->config;

	struct can_timing timing;
	int ret;

	ret = can_calc_timing(dev, &timing, config->common.bitrate, config->common.sample_point);
	if (ret < 0) {
		LOG_ERR("Failed to find timing parameters");
		return ret;
	}

	ret = can_set_timing(dev, &timing);
	if (ret < 0) {
		return ret;
	}

#ifdef CONFIG_CAN_FD_MODE
	ret = can_calc_timing_data(dev, &timing, config->common.bitrate_data,
				   config->common.sample_point_data);
	if (ret < 0) {
		LOG_ERR("Failed to find data timing parameters");
		return ret;
	}

	ret = can_set_timing_data(dev, &timing);
	if (ret < 0) {
		return ret;
	}
#endif /* CONFIG_CAN_FD_MODE */

	return 0;
}

static uint8_t calc_txt_cnt(const struct device *dev)
{
	struct can_ctucanfd_pci_data *data = dev->data;
	uint8_t txt_idx;
	uint32_t tx_status = sys_read32(data->base_addr + CTUCAN_REG_TX_STATUS);

	for (txt_idx = CTUCAN_MAX_TXT - 1;
	     txt_idx > CTUCAN_MIN_TXT - 1 &&
	     FIELD_GET(CTUCAN_TXS_MASK_IDX(txt_idx), tx_status) == CTUCAN_TXS_NOT_EXIST;
	     txt_idx--) {
	}

	return txt_idx + 1;
}

static int can_ctucanfd_pci_init(const struct device *dev)
{
	const struct can_ctucanfd_pci_config *config = dev->config;
	struct can_ctucanfd_pci_data *data = dev->data;
	struct pcie_bar mbar;
	uint16_t devid;
	uint8_t txt_cnt;
	int ret;

	if (config->common.phy != NULL) {
		if (!device_is_ready(config->common.phy)) {
			LOG_ERR_DEVICE_NOT_READY(config->common.phy);
			return -ENODEV;
		}
	}

	sys_slist_init(&data->common.state_change_callbacks);

	if (config->pcie->bdf == PCIE_BDF_NONE) {
		LOG_ERR("failed to find PCIe device");
		return -ENODEV;
	}

	pcie_set_cmd(config->pcie->bdf, PCIE_CONF_CMDSTAT_MEM, true);

	if (!pcie_probe_mbar(config->pcie->bdf, 1, &mbar)) {
		LOG_ERR("failed to find bar");
		return -ENODEV;
	}

	device_map(&data->base_addr, mbar.phys_addr, mbar.size, K_MEM_CACHE_NONE);

	devid = FIELD_GET(CTUCAN_DEVICE_ID_MASK, sys_read32(data->base_addr));
	if (devid != CTUCAN_DEVICE_ID) {
		LOG_ERR("invalid device id %" PRIx16, devid);
		return -EINVAL;
	}

	ret = can_ctucanfd_pci_reset(dev);
	if (ret < 0) {
		return ret;
	}

	ret = setup_bitrate(dev);
	if (ret < 0) {
		return ret;
	}

	/* initialize TXT state tracking*/
	txt_cnt = calc_txt_cnt(dev);
	k_sem_init(&data->tx_sem, txt_cnt, txt_cnt);
	for (uint8_t i = 0; i < txt_cnt; i++) {
		atomic_set_bit(data->txt_available, i);
	}

	/* set all eight TXTs to priority 1 */
	sys_write32(0x11111111, data->base_addr + CTUCAN_REG_TX_PRIORITY);

	sys_write32(CTUCAN_INT_RXI | CTUCAN_INT_TXBHCI, data->base_addr + CTUCAN_REG_INT_ENA_SET);
	config->irq_config_func(dev);

	return 0;
}

DEVICE_API(can, can_ctucanfd_pci_driver_api) = {
	.get_capabilities = can_ctucanfd_pci_get_capabilities,
	.start = can_ctucanfd_pci_start,
	.stop = can_ctucanfd_pci_stop,
	.set_mode = can_ctucanfd_pci_set_mode,
	.set_timing = can_ctucanfd_pci_set_timing,
	.send = can_ctucanfd_pci_send,
	.add_rx_filter = can_ctucanfd_pci_add_rx_filter,
	.remove_rx_filter = can_ctucanfd_pci_remove_rx_filter,
	.get_state = can_ctucanfd_pci_get_state,
	.get_core_clock = can_ctucanfd_pci_get_core_clock,
	.get_max_filters = can_ctucanfd_pci_get_max_filters,
	.timing_min = CTUCAN_TIMING_MIN,
	.timing_max = CTUCAN_TIMING_MAX,
#ifdef CONFIG_CAN_FD_MODE
	.set_timing_data = can_ctucanfd_pci_set_timing_data,
	.timing_data_min = CTUCAN_TIMING_DATA_MIN,
	.timing_data_max = CTUCAN_TIMING_DATA_MAX,
#endif /* CONFIG_CAN_FD_MODE */
};

#define CAN_CTUCANFD_PCI_INIT(inst)                                                                \
	static void can_ctucanfd_pci_irq_config_func_##inst(const struct device *dev);             \
	DEVICE_PCIE_INST_DECLARE(inst);                                                            \
                                                                                                   \
	static const struct can_ctucanfd_pci_config can_ctucanfd_pci_config_##inst = {             \
		.common = CAN_DT_DRIVER_CONFIG_INST_GET(inst, 0, 8000000),                         \
		DEVICE_PCIE_INST_INIT(inst, pcie),                                                 \
		.irq_config_func = can_ctucanfd_pci_irq_config_func_##inst};                       \
                                                                                                   \
	static struct can_ctucanfd_pci_data can_ctucanfd_pci_data_##inst;                          \
                                                                                                   \
	CAN_DEVICE_DT_INST_DEFINE(inst, can_ctucanfd_pci_init, NULL,                               \
				  &can_ctucanfd_pci_data_##inst, &can_ctucanfd_pci_config_##inst,  \
				  POST_KERNEL, CONFIG_CAN_INIT_PRIORITY,                           \
				  &can_ctucanfd_pci_driver_api);                                   \
                                                                                                   \
	static void can_ctucanfd_pci_irq_config_func_##inst(const struct device *dev)              \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(inst), DT_INST_IRQ(inst, priority), can_ctucanfd_pci_isr, \
			    DEVICE_DT_INST_GET(inst),                                              \
			    COND_CASE_1(DT_INST_IRQ_HAS_CELL(inst, flags),                         \
					(DT_INST_IRQ(inst, flags)), (0)));                         \
		irq_enable(DT_INST_IRQN(inst));                                                    \
	}

DT_INST_FOREACH_STATUS_OKAY(CAN_CTUCANFD_PCI_INIT)
