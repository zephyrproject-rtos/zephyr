/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/sys/sys_io.h>

/* Exercise the controller without a devicetree instance or a worker thread. */
static uint32_t read_reg(mem_addr_t addr);
static void write_reg(uint32_t value, mem_addr_t addr);

#define CONFIG_UDC_DWC3_TRB_NUM           4
#define CONFIG_UDC_DWC3_EVENT_BUFFER_SIZE 256
#define sys_read32                        read_reg
#define sys_write32                       write_reg
#include "udc_dwc3.c"
#undef sys_write32
#undef sys_read32

#define EP_IN 0x81U
#define MPS   64U

static struct {
	uint32_t event_bytes;
	uint32_t enabled;
	uint32_t ep0_mps;
	uint32_t fail_cmd;
	uint32_t failure;
	uint32_t response;
	uint32_t reset_attempts;
	uint32_t suspend_events;
	uint32_t completions;
	int status;
} mock;

static uint32_t read_reg(mem_addr_t addr)
{
	if (addr == DWC3_DALEPENA) {
		return mock.enabled;
	}

	if (addr == DWC3_GEVNTCOUNT) {
		return mock.event_bytes;
	}

	return addr == DWC3_DEPCMD(3) ? mock.response : 0U;
}

static void write_reg(uint32_t value, mem_addr_t addr)
{
	if (addr == DWC3_DALEPENA) {
		mock.enabled = value;
	} else if (addr == DWC3_GEVNTCOUNT) {
		mock.event_bytes -= value & DWC3_EVENT_BYTES;
	} else if (addr == DWC3_DEPCMDPAR0(0) || addr == DWC3_DEPCMDPAR0(1)) {
		mock.ep0_mps = FIELD_GET(DWC3_CFG_MPS, value);
	} else if (addr == DWC3_DEPCMD(3)) {
		mock.response = FIELD_GET(DWC3_CMD_OP, value) == mock.fail_cmd
					? mock.failure
					: FIELD_PREP(DWC3_CMD_RESOURCE, 1U);
	}
}

static int event_cb(const struct device *dev, const struct udc_event *event)
{
	if (event->type == UDC_EVT_RESET) {
		zassert_equal(mock.event_bytes, sizeof(uint32_t));
		return ++mock.reset_attempts < 3U ? -ENOMSG : 0;
	}

	if (event->type == UDC_EVT_SUSPEND || event->type == UDC_EVT_RESUME) {
		mock.suspend_events++;
	}

	if (event->type == UDC_EVT_EP_REQUEST) {
		mock.completions++;
		mock.status = udc_get_buf_info(event->buf)->err;
		net_buf_unref(event->buf);
	}

	return 0;
}

static struct udc_dwc3_data priv;
static struct udc_data data = {.priv = &priv, .event_cb = event_cb};
static struct udc_ep_config cfg;
static struct dwc3_ep eps[4];
static uint32_t events[2];
static struct usb_dwc3_trb ctrl_trbs[2];
static uint8_t setup_buf[8];
static struct dwc3_props props;
static const struct udc_dwc3_config config = {
	.eps = eps,
	.num_bidir_eps = 2U,
	.props = &props,
	.evt_buf = events,
	.ep0_trb = ctrl_trbs,
	.setup_buf = setup_buf,
};
static const struct device dev = {.config = &config, .data = &data, .api = &udc_dwc3_api};

static void before(void *fixture)
{
	static struct udc_ep_config ctrl[2];
	static struct usb_dwc3_trb entries[DWC3_TRB_NUM];
	static struct net_buf *owner[DWC3_TRB_NUM];

	memset(&mock, 0, sizeof(mock));
	memset(&props, 0, sizeof(props));
	mock.failure = FIELD_PREP(DWC3_CMD_RESULT, DWC3_CMD_NO_RESOURCE);
	cfg = (struct udc_ep_config){
		.addr = EP_IN,
		.caps = {.in = true, .bulk = true, .mps = MPS},
	};
	eps[3] = (struct dwc3_ep){
		.number = 3U,
		.cfg = &cfg,
		.ring = {.trbs = entries, .bufs = owner},
	};
	priv = (struct udc_dwc3_data){
		.ip = DWC3_IP,
		.revision = DWC3_RELEASE(0x310aU),
		.state = DWC3_RUNNING,
		.num_phys_eps = ARRAY_SIZE(eps),
		.control.phase = EP0_SETUP_PHASE,
		.connected = true,
	};
	k_mutex_init(&data.mutex);
	k_event_init(&priv.drv_evt);
	atomic_clear(&data.status);
	for (int i = 0; i < 2; i++) {
		ctrl[i] = (struct udc_ep_config){
			.addr = i ? USB_CONTROL_EP_IN : USB_CONTROL_EP_OUT,
		};
		zassert_ok(udc_register_ep(&dev, &ctrl[i]));
		eps[i] = (struct dwc3_ep){.number = i, .cfg = &ctrl[i]};
	}


	zassert_ok(udc_register_ep(&dev, &cfg));
	atomic_set_bit(&data.status, UDC_STATUS_INITIALIZED);
	atomic_set_bit(&data.status, UDC_STATUS_ENABLED);
}

static int enable_in(void)
{
	return udc_ep_enable(&dev, EP_IN, USB_EP_TYPE_BULK, MPS, 0U);
}

ZTEST(dwc3, test_shared_suspend_state)
{
	udc_set_suspended(&dev, true);
	dwc3_notify_suspend(&dev);
	zassert_equal(mock.suspend_events, 0);
	dwc3_handle_wakeup(&dev, 0);
	zassert_false(udc_is_suspended(&dev));
	dwc3_notify_suspend(&dev);
	zassert_true(udc_is_suspended(&dev));
	zassert_equal(mock.suspend_events, 2);
}

ZTEST(dwc3, test_speed_limit)
{
	props.maximum_speed = DWC3_SPEED_SUPER;
	dwc3_init_device_params(&dev);
	zassert_equal(priv.maximum_speed, IS_ENABLED(CONFIG_UDC_DRIVER_HIGH_SPEED_SUPPORT_ENABLED)
					  ? DWC3_SPEED_HIGH : DWC3_SPEED_FULL);

	props.maximum_speed = DWC3_SPEED_FULL;
	dwc3_init_device_params(&dev);
	zassert_equal(priv.maximum_speed, DWC3_SPEED_FULL);
}

ZTEST(dwc3, test_ep0_initial_mps)
{
	struct udc_ep_config ctrl = {.mps = USB_CONTROL_EP_MPS};
	struct dwc3_ep ep = {.cfg = &ctrl};

	for (ep.number = 0U; ep.number < 2U; ep.number++) {
		zassert_ok(dwc3_ep_configure(&dev, &ep, DWC3_CFG_INITIAL));
		zassert_equal(mock.ep0_mps, 512U);
		zassert_equal(ctrl.mps, 64U);
		zassert_ok(dwc3_ep_configure(&dev, &ep, DWC3_CFG_MODIFY));
		zassert_equal(mock.ep0_mps, 64U);
	}
}

ZTEST(dwc3, test_reset_retried_before_next_event)
{
	events[0] = DWC3_EVT_OTHER | FIELD_PREP(DWC3_EVT_DEVICE_CODE, DWC3_BUS_CONNECTED);
	eps[0].flags = DWC3_EP_TRANSFER_STARTED;
	events[1] = FIELD_PREP(DWC3_EVT_EP_CODE, DWC3_EP_DONE);
	mock.event_bytes = sizeof(events);
	udc_dwc3_isr_handler(&dev);
	dwc3_thread_handler((void *)&dev);
	zassert_equal(mock.reset_attempts, 3);
	zassert_false(priv.reset_pending);
	zassert_equal(priv.consumed_bytes, sizeof(events));
	zassert_true(data.setup_pending);
	data.setup_pending = false;
	data.setup_valid = false;
}

ZTEST(dwc3, test_unknown_core)
{
	bool restore;

	zassert_equal(dwc3_driver_preinit(&dev, &restore), -ENODEV);
}

ZTEST(dwc3, test_irq_requires_pending_events)
{
	udc_dwc3_isr_handler(&dev);
	zassert_equal(k_event_wait(&priv.drv_evt, BIT(DWC3_DRV_EVT_IRQ), false, K_NO_WAIT), 0U);
	mock.event_bytes = sizeof(uint32_t);
	udc_dwc3_isr_handler(&dev);
	zassert_equal(k_event_wait(&priv.drv_evt, BIT(DWC3_DRV_EVT_IRQ), false, K_NO_WAIT),
		      BIT(DWC3_DRV_EVT_IRQ));
}

ZTEST(dwc3, test_rejected_start_rolls_back_enable)
{
	mock.fail_cmd = DWC3_CMD_START;
	zassert_equal(enable_in(), -EINVAL);
	zassert_false(cfg.stat.enabled);
	zassert_equal(mock.enabled, 0U);
	zassert_equal(priv.num_active_eps, 0U);

	mock.fail_cmd = 0U;
	zassert_ok(enable_in());
	zassert_equal(mock.enabled, BIT(3));
	zassert_equal(priv.num_active_eps, 1U);
}

ZTEST(dwc3, test_timed_out_start_blocks_reuse)
{
	mock.fail_cmd = DWC3_CMD_START;
	mock.failure = DWC3_CMD_ACTIVE;
	zassert_equal(enable_in(), -ETIMEDOUT);
	zassert_equal(mock.enabled, 0U);
	mock.fail_cmd = 0U;
	zassert_equal(enable_in(), -EIO);
	dwc3_stop_all_data_eps(&dev, DWC3_STOP_HALTED);
	zassert_ok(enable_in());
}

ZTEST(dwc3, test_failed_end_retains_buffer_until_halt)
{
	struct net_buf *buf;

	zassert_ok(enable_in());
	buf = udc_ep_buf_alloc(&dev, EP_IN, MPS);
	zassert_not_null(buf);
	net_buf_add(buf, MPS);
	udc_buf_put(&cfg, buf);
	dwc3_ep_start_or_update_xfer(&dev, &eps[3]);

	mock.fail_cmd = DWC3_CMD_END;
	zassert_equal(udc_ep_disable(&dev, EP_IN), -EINVAL);
	zassert_true(cfg.stat.enabled);
	zassert_equal(priv.num_active_eps, 1U);
	zassert_equal(mock.enabled, BIT(3));
	zassert_equal(mock.completions, 0U);

	dwc3_stop_all_data_eps(&dev, DWC3_STOP_HALTED);
	dwc3_stop_all_data_eps(&dev, DWC3_STOP_HALTED);
	zassert_equal(mock.completions, 1U);
	zassert_equal(mock.status, -ECONNABORTED);
	zassert_false(cfg.stat.enabled);
	zassert_equal(priv.num_active_eps, 0U);
	mock.fail_cmd = 0U;
	zassert_ok(enable_in());
}

ZTEST(dwc3, test_disable_retries_failed_clear_stall)
{
	zassert_ok(enable_in());
	zassert_ok(udc_ep_set_halt(&dev, EP_IN));
	mock.fail_cmd = DWC3_CMD_UNHALT;
	zassert_equal(udc_ep_disable(&dev, EP_IN), -EINVAL);
	zassert_true(cfg.stat.enabled);
	zassert_true(cfg.stat.halted);
	zassert_equal(mock.enabled, BIT(3));

	mock.fail_cmd = 0U;
	zassert_ok(udc_ep_disable(&dev, EP_IN));
	zassert_false(cfg.stat.halted);
	zassert_equal(mock.enabled, 0U);
	zassert_equal(priv.num_active_eps, 0U);
}

ZTEST(dwc3, test_deferred_clear_stall_before_reenable)
{
	zassert_ok(enable_in());
	zassert_ok(udc_ep_set_halt(&dev, EP_IN));
	priv.control.phase = EP0_DATA_PHASE;
	mock.fail_cmd = DWC3_CMD_UNHALT;
	zassert_ok(udc_ep_disable(&dev, EP_IN));
	zassert_false(cfg.stat.enabled);

	priv.control.phase = EP0_SETUP_PHASE;
	zassert_equal(dwc3_ep_finish_delayed_stop(&dev, &eps[3]), -EINVAL);
	zassert_true(cfg.stat.halted);
	zassert_equal(enable_in(), -EINVAL);
	mock.fail_cmd = 0U;
	zassert_ok(enable_in());
	zassert_false(cfg.stat.halted);
}

ZTEST(dwc3, test_zlp_across_ring_wrap)
{
	struct dwc3_ring *ring = &eps[3].ring;
	struct net_buf *buf;

	zassert_ok(enable_in());
	buf = udc_ep_buf_alloc(&dev, EP_IN, MPS);
	zassert_not_null(buf);
	net_buf_add(buf, MPS);
	udc_ep_buf_set_zlp(buf);
	udc_buf_put(&cfg, buf);
	ring->head = DWC3_RING_CAPACITY - 1U;
	zassert_equal(dwc3_ring_prepare_trbs(&dev, &eps[3]), 2U);

	ring->trbs[ring->head].count = 0U;
	ring->trbs[ring->head].control &= ~DWC3_TRB_OWNED;
	zassert_false(dwc3_ring_complete_request(&dev, &eps[3], 0U, 0));
	zassert_equal(mock.completions, 0U);
	ring->trbs[0].control &= ~DWC3_TRB_OWNED;
	zassert_true(dwc3_ring_complete_request(&dev, &eps[3], 0U, 0));
	zassert_equal(mock.completions, 1U);
	zassert_ok(mock.status);
	zassert_equal(ring->used, 0U);
}

ZTEST(dwc3, test_short_out_skips_padding)
{
	struct dwc3_ep out = {.number = 2U, .cfg = &cfg, .ring = eps[3].ring};
	struct net_buf *buf = udc_ep_buf_alloc(&dev, 0x01U, MPS);
	uint32_t event = FIELD_PREP(DWC3_EVT_EP_STATUS, DWC3_XFER_SHORT);

	zassert_not_null(buf);
	net_buf_reserve(buf, net_buf_tailroom(buf) - (MPS - 1U));
	cfg.addr = 0x01U;
	cfg.mps = MPS;
	dwc3_ring_reset(&out.ring);
	udc_buf_put(&cfg, buf);
	zassert_equal(dwc3_ring_prepare_trbs(&dev, &out), 2U);

	out.ring.trbs[0].control &= ~DWC3_TRB_OWNED;
	out.ring.trbs[0].count = 1U;
	zassert_false(dwc3_ring_complete_request(&dev, &out, 0U, 0));
	zassert_true(dwc3_ring_complete_request(&dev, &out, event, 0));
	zassert_ok(mock.status);
	zassert_equal(mock.completions, 1U);
	zassert_equal(out.ring.used, 0U);
}

ZTEST_SUITE(dwc3, NULL, NULL, before, NULL, NULL);
