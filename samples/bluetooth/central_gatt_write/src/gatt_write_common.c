/*
 * Copyright (c) 2022 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/sys/atomic.h>

#include "gatt_write.h"

/* Count down number of write commands after all PHY and connection updates */
#define COUNT_THROUGHPUT 1000U

/* Nordic proprietary 4M PHY, bit 3 of the PHY fields */
#define TEST_PHY_4M BIT(3)

/* Count down number of metrics intervals before performing a PHY update */
#define PHY_UPDATE_COUNTDOWN 5U
static uint32_t phy_update_countdown;

/* Current index of the parameters array to initiate PHY Update */
static uint8_t phy_param_idx;

/* Count down number of metrics intervals before performing a param update */
#define PARAM_UPDATE_COUNTDOWN     PHY_UPDATE_COUNTDOWN
static uint32_t param_update_countdown;

/* Current index of the parameters array to initiate Connection Update */
static uint8_t param_update_idx;

/* Number of iterations of Connection Updates, used when CONFIG_USE_CONN_UPDATE_ITERATION_ONCE is
 * enabled.
 */
#define PARAM_UPDATE_ITERATION_MAX \
	COND_CODE_1(CONFIG_USE_CONN_UPDATE_ITERATION_ONCE, (CONFIG_USE_CONN_UPDATE_ITERATION_COUNT), \
		    (1U))
static uint32_t param_update_iteration;

/* Total number of Connection Updates performed
 *
 * Used for logging purposes only
 */
static uint32_t param_update_count;

/* Calculate the Supervision Timeout to a Rounded up 10 ms unit
 *
 * Conform to required BT Specification defined minimum Supervision Timeout of 100 ms
 */
#define CONN_TIMEOUT(_timeout) \
	BT_GAP_US_TO_CONN_TIMEOUT(DIV_ROUND_UP(MAX(100U * USEC_PER_MSEC, (_timeout)), \
					       10U * USEC_PER_MSEC) * 10U * USEC_PER_MSEC)

/* Relaxed number of Connection Interval to set the Supervision Timeout.
 * Shall be >= 2U.
 *
 * Refer to BT Spec v6.1, Vol 6, Part B, Section 4.5.2 Supervision timeout
 *
 * `(1 + connPeripheralLatency) × connSubrateFactor × connInterval × 2`
 */
#define CONN_INTERVAL_MULTIPLIER (6U)

#if defined(CONFIG_BT_PERIPHERAL) && defined(CONFIG_BT_SHORTER_CONNECTION_INTERVALS)
/* Shorter Connection Intervals steps, performed before each iteration of Connection Updates */
enum sci_step {
	/* Use the smallest frame space supported by both the peers */
	SCI_STEP_FRAME_SPACE_MIN,
	SCI_STEP_PHY_FASTEST,
	/* Use the shortest connection interval supported on the PHYs in use */
	SCI_STEP_CONN_RATE_MIN,
	/* Use a connection interval that is not a multiple of 1.25 ms */
	SCI_STEP_CONN_RATE_1MS,
	SCI_STEP_PHY_DEFAULT,
	/* Restore the default frame space before the Connection Updates */
	SCI_STEP_FRAME_SPACE_DEFAULT,
	SCI_STEP_COUNT,
};

/* Current Shorter Connection Intervals step */
static uint8_t sci_step_idx;

#define SCI_INTERVAL_1MS_US (1000U)

/* Shortest connection intervals that fit a Tx-Rx exchange of empty PDUs with the smallest frame
 * space on 1M and 2M PHY, as measured for the Zephyr Controller on nRF52x and nRF54Lx SoCs.
 */
#if defined(CONFIG_BT_CTLR_TIFS_PLLEN)
#define SCI_INTERVAL_1M_US (250U)
#define SCI_INTERVAL_2M_US (250U)
#define SCI_INTERVAL_4M_US (125U)
#elif defined(CONFIG_SOC_COMPATIBLE_NRF54LX)
#define SCI_INTERVAL_1M_US (375U)
#define SCI_INTERVAL_2M_US (250U)
#define SCI_INTERVAL_4M_US (250U)
#else
#define SCI_INTERVAL_1M_US (500U)
#define SCI_INTERVAL_2M_US (375U)
#define SCI_INTERVAL_4M_US (375U)
#endif

static uint32_t sci_phy_interval_us(uint8_t phy)
{
	switch (phy) {
	case BT_GAP_LE_PHY_1M:
		return SCI_INTERVAL_1M_US;
	case BT_GAP_LE_PHY_2M:
		return SCI_INTERVAL_2M_US;
	case BT_GAP_LE_PHY_CODED:
		/* Use the legacy minimum connection interval */
		return BT_HCI_LE_SCI_INTERVAL_UNIT_US * 60U;
	case TEST_PHY_4M:
		return SCI_INTERVAL_4M_US;
	default:
		/* Other PHYs, like the faster proprietary PHYs, use the Controller minimum */
		return 0U;
	}
}

/* Shortest connection interval that fits a Tx-Rx exchange on the PHYs in use */
static uint32_t sci_interval_min_get(struct bt_conn *conn)
{
	uint16_t min_interval_us;
	uint32_t interval_us;
	int err;

	err = bt_conn_le_read_min_conn_interval(&min_interval_us);
	if (err != 0) {
		printk("Read minimum connection interval failed (err %d)\n", err);
		return 0U;
	}

	interval_us = min_interval_us;

#if defined(CONFIG_BT_USER_PHY_UPDATE)
	struct bt_conn_info info;

	err = bt_conn_get_info(conn, &info);
	if ((err == 0) && (info.le.phy != NULL)) {
		interval_us = MAX(interval_us, sci_phy_interval_us(info.le.phy->tx_phy));
		interval_us = MAX(interval_us, sci_phy_interval_us(info.le.phy->rx_phy));
	}

	printk("Minimum connection interval %u us, %u us on PHYs %u in use\n", min_interval_us,
	       interval_us, info.le.phy->tx_phy);
#else /* !CONFIG_BT_USER_PHY_UPDATE */
	/* PHYs in use are not known, use the 1M PHY floor that fits the 1M and 2M PHYs */
	ARG_UNUSED(conn);

#if defined(CONFIG_BT_CTLR_PHY_4M)
	interval_us = MAX(interval_us, sci_phy_interval_us(TEST_PHY_4M));
#else /* !CONFIG_BT_CTLR_PHY_4M */
	interval_us = MAX(interval_us, sci_phy_interval_us(BT_GAP_LE_PHY_1M));
#endif /* !CONFIG_BT_CTLR_PHY_4M */

	printk("Minimum connection interval %u us, %u us on PHYs in use\n", min_interval_us,
	       interval_us);
#endif /* !CONFIG_BT_USER_PHY_UPDATE */

	return interval_us;
}

/* Default frame space, the inter frame space tIFS */
#define SCI_FRAME_SPACE_DEFAULT_US (150U)

static void frame_space_update(struct bt_conn *conn, uint16_t frame_space_min,
			       uint16_t frame_space_max)
{
	const struct bt_conn_le_frame_space_update_param param = {
		.phys = BT_HCI_LE_FRAME_SPACE_UPDATE_PHY_1M_MASK |
			BT_HCI_LE_FRAME_SPACE_UPDATE_PHY_2M_MASK,
		.spacing_types = BT_CONN_LE_FRAME_SPACE_TYPES_MASK_ACL_IFS,
		.frame_space_min = frame_space_min,
		.frame_space_max = frame_space_max,
	};
	int err;

	printk("Frame space update requested %u - %u us\n", frame_space_min, frame_space_max);

	err = bt_conn_le_frame_space_update(conn, &param);
	if (err != 0) {
		printk("Frame space update failed (err %d)\n", err);
	}
}

static void conn_rate_request(struct bt_conn *conn, uint32_t interval_us)
{
	const uint16_t interval_125us = interval_us / BT_HCI_LE_SCI_INTERVAL_UNIT_US;
	const struct bt_conn_le_conn_rate_param param = {
		.interval_min_125us = interval_125us,
		.interval_max_125us = interval_125us,
		.subrate_min = 1U,
		.subrate_max = 1U,
		.max_latency = 0U,
		.continuation_number = 0U,
		.supervision_timeout_10ms = CONN_TIMEOUT(720000U),
		.min_ce_len_125us = BT_HCI_LE_SCI_CE_LEN_MIN_125US,
		.max_ce_len_125us = interval_125us,
	};
	int err;

	printk("Connection rate requested %u us\n", interval_us);

	err = bt_conn_le_conn_rate_request(conn, &param);
	if (err != 0) {
		printk("Connection rate request failed (err %d)\n", err);
	}
}

static void sci_step_perform(struct bt_conn *conn, enum sci_step step)
{
	uint32_t interval_us;

	switch (step) {
	case SCI_STEP_FRAME_SPACE_MIN:
		frame_space_update(conn, 0U, BT_CONN_LE_FRAME_SPACE_MAX);
		break;

	case SCI_STEP_PHY_FASTEST:
		{
			struct bt_hci_cp_le_set_phy *cp;
			struct net_buf *buf;
			uint16_t handle;
			int err;

			printk("Connection PHY update request, fastest %lu\n", TEST_PHY_4M);

			err = bt_hci_get_conn_handle(conn, &handle);
			if (err != 0) {
				printk("Failed to get conn handle (%d).\n", err);

				break;
			}

			buf = bt_hci_cmd_alloc(K_FOREVER);
			if (buf == NULL) {
				printk("Failed to alloc HCI buffer.\n");

				break;
			}

			cp = net_buf_add(buf, sizeof(*cp));
			cp->handle = sys_cpu_to_le16(handle);
			cp->all_phys = 0U;
			cp->tx_phys = TEST_PHY_4M;
			cp->rx_phys = TEST_PHY_4M;
			cp->phy_opts = sys_cpu_to_le16(BT_HCI_LE_PHY_CODED_ANY);

			err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_PHY, buf, NULL);
			if (err != 0) {
				printk("Failed to update PHY (%d).\n", err);

				break;
			}
		}
		break;

	case SCI_STEP_CONN_RATE_MIN:
		interval_us = sci_interval_min_get(conn);
		if (interval_us != 0U) {
			conn_rate_request(conn, interval_us);
		}
		break;

	case SCI_STEP_CONN_RATE_1MS:
		conn_rate_request(conn, SCI_INTERVAL_1MS_US);
		break;

	case SCI_STEP_PHY_DEFAULT:
		{
			struct bt_hci_cp_le_set_phy *cp;
			struct net_buf *buf;
			uint16_t handle;
			int err;

			printk("Connection PHY update request, fastest %lu\n",
			       BT_HCI_LE_PHY_PREFER_2M);

			err = bt_hci_get_conn_handle(conn, &handle);
			if (err != 0) {
				printk("Failed to get conn handle (%d).\n", err);

				break;
			}

			buf = bt_hci_cmd_alloc(K_FOREVER);
			if (buf == NULL) {
				printk("Failed to alloc HCI buffer.\n");

				break;
			}

			cp = net_buf_add(buf, sizeof(*cp));
			cp->handle = sys_cpu_to_le16(handle);
			cp->all_phys = 0U;
			cp->tx_phys = BT_HCI_LE_PHY_PREFER_2M;
			cp->rx_phys = BT_HCI_LE_PHY_PREFER_2M;
			cp->phy_opts = sys_cpu_to_le16(BT_HCI_LE_PHY_CODED_ANY);

			err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_PHY, buf, NULL);
			if (err != 0) {
				printk("Failed to update PHY (%d).\n", err);

				break;
			}
		}
		break;

	case SCI_STEP_FRAME_SPACE_DEFAULT:
		frame_space_update(conn, SCI_FRAME_SPACE_DEFAULT_US, SCI_FRAME_SPACE_DEFAULT_US);
		break;

	default:
		break;
	}
}
#endif /* CONFIG_BT_PERIPHERAL && CONFIG_BT_SHORTER_CONNECTION_INTERVALS */

static void phy_update_iterate(struct bt_conn *conn)
{
	const struct bt_conn_le_phy_param phy_param[] = {
		/* List of 1M Tx with Rx on other PHYs */
		{
			.options = BT_CONN_LE_PHY_OPT_NONE,
			.pref_tx_phy = BT_GAP_LE_PHY_1M,
			.pref_rx_phy = BT_GAP_LE_PHY_1M,
		}, {
			.options = BT_CONN_LE_PHY_OPT_NONE,
			.pref_tx_phy = BT_GAP_LE_PHY_1M,
			.pref_rx_phy = BT_GAP_LE_PHY_2M,
		}, {
			.options = BT_CONN_LE_PHY_OPT_NONE,
			.pref_tx_phy = BT_GAP_LE_PHY_1M,
			.pref_rx_phy = BT_GAP_LE_PHY_CODED,
		},

		/* List of 2M Tx with Rx on other PHYs */
		{
			.options = BT_CONN_LE_PHY_OPT_NONE,
			.pref_tx_phy = BT_GAP_LE_PHY_2M,
			.pref_rx_phy = BT_GAP_LE_PHY_1M,
		}, {
			.options = BT_CONN_LE_PHY_OPT_NONE,
			.pref_tx_phy = BT_GAP_LE_PHY_2M,
			.pref_rx_phy = BT_GAP_LE_PHY_2M,
		}, {
			.options = BT_CONN_LE_PHY_OPT_NONE,
			.pref_tx_phy = BT_GAP_LE_PHY_2M,
			.pref_rx_phy = BT_GAP_LE_PHY_CODED,
		},

		/* List of Coded PHY S8 Tx with Rx on other PHYs */
		{
			.options = BT_CONN_LE_PHY_OPT_CODED_S8,
			.pref_tx_phy = BT_GAP_LE_PHY_CODED,
			.pref_rx_phy = BT_GAP_LE_PHY_1M,
		}, {
			.options = BT_CONN_LE_PHY_OPT_CODED_S8,
			.pref_tx_phy = BT_GAP_LE_PHY_CODED,
			.pref_rx_phy = BT_GAP_LE_PHY_2M,
		}, {
			.options = BT_CONN_LE_PHY_OPT_CODED_S8,
			.pref_tx_phy = BT_GAP_LE_PHY_CODED,
			.pref_rx_phy = BT_GAP_LE_PHY_CODED,
		},

		/* List of Coded PHY S2 Tx with Rx on other PHYs */
		{
			.options = BT_CONN_LE_PHY_OPT_CODED_S2,
			.pref_tx_phy = BT_GAP_LE_PHY_CODED,
			.pref_rx_phy = BT_GAP_LE_PHY_1M,
		}, {
			.options = BT_CONN_LE_PHY_OPT_CODED_S2,
			.pref_tx_phy = BT_GAP_LE_PHY_CODED,
			.pref_rx_phy = BT_GAP_LE_PHY_2M,
		}, {
			.options = BT_CONN_LE_PHY_OPT_CODED_S2,
			.pref_tx_phy = BT_GAP_LE_PHY_CODED,
			.pref_rx_phy = BT_GAP_LE_PHY_CODED,
		},

		/* Finally stop at 2M Tx with Rx on 2M */
		{
			.options = BT_CONN_LE_PHY_OPT_NONE,
			.pref_tx_phy = BT_GAP_LE_PHY_2M,
			.pref_rx_phy = BT_GAP_LE_PHY_2M,
		},
	};
	int err;

	if (phy_update_countdown--) {
		return;
	}

	phy_update_countdown = PHY_UPDATE_COUNTDOWN;

	if (phy_param_idx >= ARRAY_SIZE(phy_param)) {
		if (IS_ENABLED(CONFIG_USE_PHY_UPDATE_ITERATION_ONCE)) {
			/* No more PHY updates, stay at the last index */
			return;
		}

		/* Test PHY Update not enabled, lets continue with connection update iterations
		 * forever.
		 */
		phy_param_idx = 0U;
	}

	struct bt_conn_info conn_info;

	err = bt_conn_get_info(conn, &conn_info);
	if (err) {
		printk("Failed to get connection info (%d).\n", err);
		return;
	}

	struct bt_conn_le_phy_param conn_phy_param;

	if (conn_info.role == BT_CONN_ROLE_CENTRAL) {
		conn_phy_param.options = phy_param[phy_param_idx].options;
		conn_phy_param.pref_tx_phy = phy_param[phy_param_idx].pref_tx_phy;
		conn_phy_param.pref_rx_phy = phy_param[phy_param_idx].pref_rx_phy;
	} else {
		conn_phy_param.options = phy_param[phy_param_idx].options;
		conn_phy_param.pref_tx_phy = phy_param[phy_param_idx].pref_rx_phy;
		conn_phy_param.pref_rx_phy = phy_param[phy_param_idx].pref_tx_phy;
	}

	printk("%s: PHY Update requested %u %u (%u)\n", __func__,
	       conn_phy_param.pref_tx_phy,
	       conn_phy_param.pref_rx_phy,
	       conn_phy_param.options);

	err = bt_conn_le_phy_update(conn, &conn_phy_param);
	if (err) {
		printk("Failed to update PHY (%d).\n", err);
	}

	phy_param_idx++;
}

/* Interval between storing the measured write rate */
#define METRICS_INTERVAL 1U /* seconds */

static struct bt_gatt_exchange_params mtu_exchange_params;
static uint32_t write_count;
static uint32_t write_len;
static uint32_t write_rate;

/* Globals, reused by central_gatt_write and peripheral_gatt_write samples */
/* Connection context used by the Write Cmd calls */
struct bt_conn *conn_connected;
/* Stores the latest calculated write rate, bits per second */
uint32_t last_write_rate;
/* Number of Write Commands used to record the latest write rate.
 * Has to be large enough to be transmitting packets for METRICS_INTERVAL duration.
 * Assign 0 to continue calculating latest write rate, forever or until disconnection.
 */
uint32_t *write_countdown;
/* Function pointer used to restart scanning on ACL disconnect */
void (*start_scan_func)(void);
/* Function pointer used to restart advertising on ACL disconnect */
int (*restart_adv_func)(void);

/* Number of notifications received by the central (subscriber) */
static atomic_t notify_rx_count;

/* Absolute notify_rx_count value that completes the current simplex
 * measurement window, or 0 to receive forever. Kept as a single atomic so a
 * new window is published in one update, not as a countdown plus baseline.
 */
static atomic_t notify_rx_target;

void notify_rx_window_start(uint32_t count)
{
	atomic_val_t target = 0;

	if (count != 0U) {
		target = atomic_get(&notify_rx_count) + (atomic_val_t)count;
	}

	(void)atomic_set(&notify_rx_target, target);
}

bool notify_rx_window_done(void)
{
	atomic_val_t target = atomic_get(&notify_rx_target);

	return (target != 0) && (atomic_get(&notify_rx_count) >= target);
}

#if (CONFIG_USE_DATA_PAUSE_MS > 0)
/* Uptime in milliseconds at which the data transmission pause ends */
static atomic_t data_pause_end;
/* Data transmission is paused, exchanging only empty PDUs */
static atomic_t data_pause_active;
/* Restart the metrics on the first data after the pause */
static atomic_t data_pause_metrics_reset;
#endif /* CONFIG_USE_DATA_PAUSE_MS > 0 */

static void data_pause_start(const char *reason)
{
#if (CONFIG_USE_DATA_PAUSE_MS > 0)
	atomic_set(&data_pause_end, (atomic_val_t)(k_uptime_get_32() + CONFIG_USE_DATA_PAUSE_MS));
	atomic_set(&data_pause_active, 1);

	printk("Data paused for %u ms, empty PDUs only, after %s\n", CONFIG_USE_DATA_PAUSE_MS,
	       reason);
#else /* CONFIG_USE_DATA_PAUSE_MS == 0 */
	ARG_UNUSED(reason);
#endif /* CONFIG_USE_DATA_PAUSE_MS == 0 */
}

/* Remaining time of the data transmission pause, K_NO_WAIT when data can be transmitted */
k_timeout_t data_pause_get(void)
{
#if (CONFIG_USE_DATA_PAUSE_MS > 0)
	int32_t remaining;

	if (atomic_get(&data_pause_active) == 0) {
		return K_NO_WAIT;
	}

	remaining = (int32_t)((uint32_t)atomic_get(&data_pause_end) - k_uptime_get_32());
	if (remaining > 0) {
		return K_MSEC(remaining);
	}

	if (atomic_cas(&data_pause_active, 1, 0)) {
		atomic_set(&data_pause_metrics_reset, 1);

		printk("Data resumed\n");
	}
#endif /* CONFIG_USE_DATA_PAUSE_MS > 0 */

	return K_NO_WAIT;
}

static void record_and_step(struct bt_conn *conn, uint16_t len)
{
	static uint32_t cycle_stamp;
	uint64_t delta;

#if (CONFIG_USE_DATA_PAUSE_MS > 0)
	/* Ignore data completing after the pause started */
	if (atomic_get(&data_pause_active) != 0) {
		return;
	}

	/* Restart the metrics interval so that the pause is not measured, and the next
	 * iteration is performed after high throughput is achieved again.
	 */
	if (atomic_cas(&data_pause_metrics_reset, 1, 0)) {
		write_count = 0U;
		write_len = 0U;
		write_rate = 0U;
		cycle_stamp = k_cycle_get_32();

		/* Measure at least one complete metrics interval of high throughput before the
		 * next PHY or connection parameter iteration, and keep them in different metrics
		 * intervals.
		 */
		phy_update_countdown = MAX(phy_update_countdown, 1U);
		param_update_countdown = MAX(param_update_countdown, 1U);
		if (IS_ENABLED(CONFIG_BT_USER_PHY_UPDATE) &&
		    (param_update_countdown == phy_update_countdown)) {
			param_update_countdown++;
		}

		return;
	}
#endif /* CONFIG_USE_DATA_PAUSE_MS > 0 */

	delta = k_cycle_get_32() - cycle_stamp;
	delta = k_cyc_to_ns_floor64(delta);

	if (delta == 0) {
		/* Skip division by zero */
		return;
	}

	/* if last data rx-ed was greater than 1 second in the past,
	 * reset the metrics.
	 */
	if (delta > (METRICS_INTERVAL * NSEC_PER_SEC)) {
		printk("%s: count= %u, len= %u, rate= %u bps.\n", __func__,
		       write_count, write_len, write_rate);

		if (last_write_rate != UINT32_MAX) {
			last_write_rate = write_rate;
		}

		write_count = 0U;
		write_len = 0U;
		write_rate = 0U;
		cycle_stamp = k_cycle_get_32();

		if (IS_ENABLED(CONFIG_BT_USER_PHY_UPDATE)) {
			phy_update_iterate(conn);
		}

#if defined(CONFIG_BT_PERIPHERAL)
		/* NOTE: Though minimum connection timeout permitted is 100 ms, to avoid supervision
		 *       timeout when observer role is enabled in the sample, keep the timeout for
		 *       smaller connection interval be large enough due to repeated overlaps by the
		 *       scan window.
		 */
		const struct bt_le_conn_param update_params[] = {{
#if defined(CONFIG_BT_CTLR_CONN_INTERVAL_LOW_LATENCY)
				.interval_min = 0x0002,
				.interval_max = 0x0002,
				.latency = 0,
				.timeout = 84,
			}, {
				.interval_min = 0x0001,
				.interval_max = 0x0001,
				.latency = 0,
				.timeout = 84,
			}, {
				.interval_min = 0x0029,
				.interval_max = 0x0029,
				.latency = 0,
				.timeout = 31,
			}, {
				.interval_min = 0x0028,
				.interval_max = 0x0028,
				.latency = 0,
				.timeout = 30,
			}, {
				.interval_min = 0x0001,
				.interval_max = 0x0001,
				.latency = 0,
				.timeout = 84,
			}, {
				.interval_min = 0x0002,
				.interval_max = 0x0002,
				.latency = 0,
				.timeout = 84,
			}, {
#endif /* CONFIG_BT_CTLR_CONN_INTERVAL_LOW_LATENCY */

				.interval_min = BT_GAP_US_TO_CONN_INTERVAL(51250U),
				.interval_max = BT_GAP_US_TO_CONN_INTERVAL(51250U),
				.latency = 0,
				.timeout = CONN_TIMEOUT(51250U * CONN_INTERVAL_MULTIPLIER),
			}, {
				.interval_min = BT_GAP_US_TO_CONN_INTERVAL(50000U),
				.interval_max = BT_GAP_US_TO_CONN_INTERVAL(50000U),
				.latency = 0,
				.timeout = CONN_TIMEOUT(50000U * CONN_INTERVAL_MULTIPLIER),
			}, {
				.interval_min = BT_GAP_US_TO_CONN_INTERVAL(8750U),
				.interval_max = BT_GAP_US_TO_CONN_INTERVAL(8750U),
				.latency = 0,
				.timeout = CONN_TIMEOUT(720000U),
			}, {
				.interval_min = BT_GAP_US_TO_CONN_INTERVAL(7500U),
				.interval_max = BT_GAP_US_TO_CONN_INTERVAL(7500U),
				.latency = 0,
				.timeout = CONN_TIMEOUT(720000U),
			}, {
				.interval_min = BT_GAP_US_TO_CONN_INTERVAL(50000U),
				.interval_max = BT_GAP_US_TO_CONN_INTERVAL(50000U),
				.latency = 0,
				.timeout = CONN_TIMEOUT(50000U * CONN_INTERVAL_MULTIPLIER),
			}, {
				.interval_min = BT_GAP_US_TO_CONN_INTERVAL(51250U),
				.interval_max = BT_GAP_US_TO_CONN_INTERVAL(51250U),
				.latency = 0,
				.timeout = CONN_TIMEOUT(51250U * CONN_INTERVAL_MULTIPLIER),
			}, {
				.interval_min = BT_GAP_US_TO_CONN_INTERVAL(7500U),
				.interval_max = BT_GAP_US_TO_CONN_INTERVAL(7500U),
				.latency = 0,
				.timeout = CONN_TIMEOUT(720000U),
			}, {
				.interval_min = BT_GAP_US_TO_CONN_INTERVAL(8750U),
				.interval_max = BT_GAP_US_TO_CONN_INTERVAL(8750U),
				.latency = 0,
				.timeout = CONN_TIMEOUT(720000U),
			}, {
				.interval_min = BT_GAP_US_TO_CONN_INTERVAL(50000U),
				.interval_max = BT_GAP_US_TO_CONN_INTERVAL(50000U),
				.latency = 0,
				.timeout = CONN_TIMEOUT(50000U * CONN_INTERVAL_MULTIPLIER),
			},
		};
		int err;

		if ((param_update_countdown--) != 0U) {
			return;
		}

		param_update_countdown = PARAM_UPDATE_COUNTDOWN;

		if (param_update_idx >= ARRAY_SIZE(update_params)) {
			if (IS_ENABLED(CONFIG_USE_CONN_UPDATE_ITERATION_ONCE) &&
			    (--param_update_iteration == 0U)) {
				/* No more conn updates, stay at the last index */
				param_update_iteration = 1U;

				/* As this function is re-used by the peripheral; on target, users
				 * can enable simultaneous (background) scanning but by default do
				 * not have the scanning enabled.
				 * If both Central plus Peripheral role is built together then
				 * Peripheral is scanning (on 1M and Coded PHY windows) while there
				 * is simultaneous Write Commands.
				 *
				 * We stop scanning if we are stopping after one iteration of
				 * Connection Updates.
				 */
				if (IS_ENABLED(CONFIG_BT_OBSERVER) &&
				    !IS_ENABLED(CONFIG_USE_PHY_UPDATE_ITERATION_ONCE)) {
					/* Stop scanning. We will keep calling on every complete
					 * countdown. This is ok, for implementation simplicity,
					 * i.e. not adding addition design.
					 */
					err = bt_le_scan_stop();
					if (err != 0) {
						printk("Failed to stop scanning (%d).\n", err);
					}

					printk("Scanning stopped.\n");

					*write_countdown = COUNT_THROUGHPUT;
					if (IS_ENABLED(CONFIG_USE_NOTIFY) &&
					    !IS_ENABLED(CONFIG_USE_FULL_DUPLEX)) {
						/* The simplex central completes on its
						 * RX target, not on the countdown.
						 */
						notify_rx_window_start(COUNT_THROUGHPUT);
					}
				}

				return;
			}

			/* Test Connection Update not enabled, lets continue with connection update
			 * iterations forever.
			 */
			param_update_idx = 0U;

#if defined(CONFIG_BT_SHORTER_CONNECTION_INTERVALS)
			sci_step_idx = 0U;
#endif /* CONFIG_BT_SHORTER_CONNECTION_INTERVALS */
		}

#if defined(CONFIG_BT_SHORTER_CONNECTION_INTERVALS)
		if (sci_step_idx < SCI_STEP_COUNT) {
			sci_step_perform(conn, sci_step_idx);
			sci_step_idx++;

			return;
		}
#endif /* CONFIG_BT_SHORTER_CONNECTION_INTERVALS */

		param_update_count++;

		printk("Parameter Update Count: %u. %u: 0x%x 0x%x %u %u\n", param_update_count,
		       param_update_idx,
		       update_params[param_update_idx].interval_min,
		       update_params[param_update_idx].interval_max,
		       update_params[param_update_idx].latency,
		       update_params[param_update_idx].timeout);
		err = bt_conn_le_param_update(conn, &update_params[param_update_idx]);
		if (err != 0) {
			printk("Parameter update failed (err %d)\n", err);
		}

		param_update_idx++;
#endif /* CONFIG_BT_PERIPHERAL */

	} else {
		write_count++;
		write_len += len;
		write_rate = ((uint64_t)write_len << 3) * (METRICS_INTERVAL * NSEC_PER_SEC) /
			     delta;
	}
}

static void write_cmd_cb(struct bt_conn *conn, void *user_data)
{
	/* The 16-bit data length is stored in user_data */
	record_and_step(conn, POINTER_TO_UINT(user_data) & 0xFFFF);
}

#if defined(CONFIG_USE_NOTIFY)
/* Vendor specific Throughput Measurement service and Notify characteristic */
#define NOTIFY_SVC_UUID_BYTES \
	0xCC, 0x7B, 0xCB, 0x32, 0x07, 0x08, 0x17, 0xAF, \
	0xD3, 0x43, 0x1E, 0x5D, 0x20, 0x0D, 0xEC, 0x1A
#define NOTIFY_CHRC_UUID_BYTES \
	0x1E, 0x25, 0x21, 0x59, 0x67, 0x84, 0x78, 0x9E, \
	0x30, 0x4D, 0xE9, 0x91, 0x81, 0x13, 0xB0, 0xF7

static struct bt_uuid_128 notify_svc_uuid = BT_UUID_INIT_128(NOTIFY_SVC_UUID_BYTES);
static struct bt_uuid_128 notify_chrc_uuid = BT_UUID_INIT_128(NOTIFY_CHRC_UUID_BYTES);

/* Notify flow, per connection:
 *
 * 1. Subscriber (simplex: central; full-duplex: both peers): after the MTU
 *    exchange, discover the peer's Notify characteristic and subscribe to it.
 * 2. Notifier (simplex: peripheral; full-duplex: both peers): transmit only
 *    once the peer has written our CCC on this connection and, in
 *    full-duplex, our own subscription is in place.
 *
 * Both sample threads call notify_poll() on every iteration; it retries a
 * failed discovery or subscription and reports whether to notify_data().
 */

/* Set when the peer writes our CCC on the current connection */
static atomic_t peer_subscribed;

/* State of our subscription to the peer on the current connection */
enum local_sub_state {
	LOCAL_SUB_PENDING,
	LOCAL_SUB_DONE,
	LOCAL_SUB_RETRY,
};
static atomic_t local_sub_state;

static void notify_conn_reset(void)
{
	(void)atomic_set(&peer_subscribed, 0);
	(void)atomic_set(&local_sub_state, LOCAL_SUB_PENDING);
}

/* Subscriber side */

static struct bt_gatt_discover_params notify_discover_params;
static struct bt_gatt_subscribe_params notify_subscribe_params;

static uint8_t notify_recv_cb(struct bt_conn *conn,
			      struct bt_gatt_subscribe_params *params,
			      const void *data, uint16_t length)
{
	ARG_UNUSED(params);

	if (data == NULL) {
		struct bt_conn_info info;

		/* The host removed the subscription, e.g. the peer rejected
		 * the CCC write. Subscribe again while still connected; on
		 * disconnect the state is reset instead.
		 */
		if ((bt_conn_get_info(conn, &info) == 0) &&
		    (info.state == BT_CONN_STATE_CONNECTED)) {
			printk("%s: Subscription removed, retrying.\n", __func__);
			(void)atomic_set(&local_sub_state, LOCAL_SUB_RETRY);
		}

		return BT_GATT_ITER_STOP;
	}

	(void)atomic_inc(&notify_rx_count);

	if (!IS_ENABLED(CONFIG_USE_FULL_DUPLEX)) {
		/* Simplex: the subscriber has no TX path, so account the
		 * received notifications for the throughput measurement. In
		 * full-duplex each peer measures its own TX (notify_sent_cb) to
		 * mirror the Write path and avoid double counting TX + RX.
		 */
		record_and_step(conn, length);
	}

	return BT_GATT_ITER_CONTINUE;
}

static void notify_subscribed_cb(struct bt_conn *conn, uint8_t err,
				 struct bt_gatt_subscribe_params *params)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(params);

	if (err != BT_ATT_ERR_SUCCESS) {
		/* The host then removes the subscription, and notify_recv_cb()
		 * schedules the retry.
		 */
		printk("%s: CCC write rejected (0x%02x).\n", __func__, err);
		return;
	}

	printk("%s: Subscribed for notifications.\n", __func__);
	(void)atomic_set(&local_sub_state, LOCAL_SUB_DONE);
}

static uint8_t notify_discover_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				  struct bt_gatt_discover_params *params)
{
	uint16_t value_handle;
	int err;

	if (attr == NULL) {
		/* Not found, or the discovery itself failed */
		printk("%s: Notify characteristic not found.\n", __func__);
		(void)atomic_set(&local_sub_state, LOCAL_SUB_RETRY);
		return BT_GATT_ITER_STOP;
	}

	value_handle = bt_gatt_attr_value_handle(attr);

	notify_subscribe_params.notify = notify_recv_cb;
	notify_subscribe_params.subscribe = notify_subscribed_cb;
	notify_subscribe_params.value = BT_GATT_CCC_NOTIFY;
	notify_subscribe_params.value_handle = value_handle;
	/* CCC descriptor immediately follows the value handle */
	notify_subscribe_params.ccc_handle = value_handle + 1U;
	/* Volatile: the host releases the subscription params on disconnect,
	 * so the static struct is safe to reuse on the next connection.
	 */
	atomic_set_bit(notify_subscribe_params.flags, BT_GATT_SUBSCRIBE_FLAG_VOLATILE);

	/* On success the CCC write is only queued; notify_subscribed_cb()
	 * reports whether the peer accepted it.
	 */
	err = bt_gatt_subscribe(conn, &notify_subscribe_params);
	if (err == -EALREADY) {
		(void)atomic_set(&local_sub_state, LOCAL_SUB_DONE);
	} else if (err != 0) {
		/* For example -ENOMEM: allocation here does not wait */
		printk("%s: Subscribe failed (%d).\n", __func__, err);
		(void)atomic_set(&local_sub_state, LOCAL_SUB_RETRY);
	}

	return BT_GATT_ITER_STOP;
}

static void notify_subscribe(struct bt_conn *conn)
{
	int err;

	notify_discover_params.uuid = &notify_chrc_uuid.uuid;
	notify_discover_params.func = notify_discover_cb;
	notify_discover_params.start_handle = 0x0001;
	notify_discover_params.end_handle = 0xffff;
	notify_discover_params.type = BT_GATT_DISCOVER_CHARACTERISTIC;

	err = bt_gatt_discover(conn, &notify_discover_params);
	if (err != 0) {
		printk("%s: Discover failed (%d).\n", __func__, err);
		(void)atomic_set(&local_sub_state, LOCAL_SUB_RETRY);
	}
}

/* Subscribe only on the role(s) that act as the GATT client. */
static void subscribe_if_needed(struct bt_conn *conn)
{
	struct bt_conn_info conn_info;

	if (bt_conn_get_info(conn, &conn_info) != 0) {
		return;
	}

	/* Full-duplex: both peers subscribe. Simplex: only the central. */
	if (IS_ENABLED(CONFIG_USE_FULL_DUPLEX) ||
	    conn_info.role == BT_CONN_ROLE_CENTRAL) {
		notify_subscribe(conn);
	}
}

/* Notifier side */

static ssize_t notify_ccc_write(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				uint16_t value)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);

	/* Called for a CCC write on the current connection only, not for a CCC
	 * value restored for a bonded peer. The peer installs its subscription
	 * before writing the CCC, so it is then ready to receive.
	 */
	(void)atomic_set(&peer_subscribed, (value == BT_GATT_CCC_NOTIFY) ? 1 : 0);
	printk("%s: notify %s\n", __func__,
	       (value == BT_GATT_CCC_NOTIFY) ? "enabled" : "disabled");

	return sizeof(value);
}

BT_GATT_SERVICE_DEFINE(notify_svc,
	BT_GATT_PRIMARY_SERVICE(&notify_svc_uuid),
	BT_GATT_CHARACTERISTIC(&notify_chrc_uuid.uuid, BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC_WITH_WRITE_CB(NULL, notify_ccc_write,
				  BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
);

/* attrs[1] is the Notify characteristic declaration; bt_gatt_notify_cb()
 * accepts it and notifies the following value attribute.
 */
#define NOTIFY_ATTR (&notify_svc.attrs[1])

static void notify_sent_cb(struct bt_conn *conn, void *user_data)
{
	record_and_step(conn, POINTER_TO_UINT(user_data) & 0xFFFF);
}

/* Called from the sample's thread */

bool notify_poll(struct bt_conn *conn)
{
	/* Retry a failed subscription here, where ATT buffer allocation can
	 * wait, unlike in the ATT response callbacks.
	 */
	if (atomic_cas(&local_sub_state, LOCAL_SUB_RETRY, LOCAL_SUB_PENDING)) {
		notify_subscribe(conn);
	}

	/* Full-duplex: hold off until our own subscription is in place, so our
	 * notifications cannot use up the ATT buffers the subscription needs.
	 */
	if (IS_ENABLED(CONFIG_USE_FULL_DUPLEX) &&
	    (atomic_get(&local_sub_state) != LOCAL_SUB_DONE)) {
		return false;
	}

	/* peer_subscribed is set just before the host stores the new CCC
	 * value, so check both.
	 */
	return atomic_get(&peer_subscribed) &&
	       bt_gatt_is_subscribed(conn, NOTIFY_ATTR, BT_GATT_CCC_NOTIFY);
}

int notify_data(struct bt_conn *conn)
{
	static uint8_t data[BT_ATT_MAX_ATTRIBUTE_LEN];
	struct bt_gatt_notify_params params = {0};
	uint16_t len;
	int err;

	len = bt_gatt_get_mtu(conn) - 3U;
	if (len > sizeof(data)) {
		len = sizeof(data);
	}

	params.attr = NOTIFY_ATTR;
	params.data = data;
	params.len = len;
	params.func = notify_sent_cb;
	params.user_data = UINT_TO_POINTER(len);

	err = bt_gatt_notify_cb(conn, &params);
	if (err != 0 && err != -ENOMEM) {
		printk("%s: Notify failed (%d).\n", __func__, err);
	}

	return err;
}
#else
static void notify_conn_reset(void)
{
}

static void subscribe_if_needed(struct bt_conn *conn)
{
	ARG_UNUSED(conn);
}
#endif /* CONFIG_USE_NOTIFY */

static void mtu_exchange_cb(struct bt_conn *conn, uint8_t err,
			    struct bt_gatt_exchange_params *params)
{
	printk("%s: MTU exchange %s (%u)\n", __func__,
	       err == 0U ? "successful" : "failed",
	       bt_gatt_get_mtu(conn));

	/* Defer discovery until the MTU exchange frees the single ATT request
	 * slot (CONFIG_BT_ATT_TX_COUNT=1).
	 */
	subscribe_if_needed(conn);
}

static int mtu_exchange(struct bt_conn *conn)
{
	int err;

	printk("%s: Current MTU = %u\n", __func__, bt_gatt_get_mtu(conn));

	mtu_exchange_params.func = mtu_exchange_cb;

	printk("%s: Exchange MTU...\n", __func__);
	err = bt_gatt_exchange_mtu(conn, &mtu_exchange_params);
	if (err) {
		printk("%s: MTU exchange failed (err %d)", __func__, err);
	}

	return err;
}

static void connected(struct bt_conn *conn, uint8_t conn_err)
{
	struct bt_conn_info conn_info;
	int err;

	if (conn_err) {
		printk("%s: Failed to connect to %s (0x%02x)\n", __func__, bt_conn_dst_str(conn),
		       conn_err);
		return;
	}

	err = bt_conn_get_info(conn, &conn_info);
	if (err) {
		printk("Failed to get connection info (%d).\n", err);
		return;
	}

	printk("%s: %s role %u\n", __func__, bt_conn_dst_str(conn), conn_info.role);

	notify_conn_reset();
	conn_connected = bt_conn_ref(conn);

	err = mtu_exchange(conn);
	if (err != 0) {
		/* No MTU-exchange callback will run; start discovery now. */
		subscribe_if_needed(conn);
	}

#if defined(CONFIG_BT_SMP)
	if (conn_info.role == BT_CONN_ROLE_CENTRAL) {
		err = bt_conn_set_security(conn, BT_SECURITY_L2);
		if (err) {
			printk("Failed to set security (%d).\n", err);
		}
	}
#endif

	if (IS_ENABLED(CONFIG_BT_USER_PHY_UPDATE)) {
		phy_update_countdown = PHY_UPDATE_COUNTDOWN;
		phy_param_idx = 0U;
	}

	/* Every 1 second the acknowledged total GATT Write without Response data size is used for
	 * the throughput calculation.
	 * PHY update is performed in reference to this calculation interval, and connection update
	 * is offset by 1 of this interval so that connection update is initiated one such interval
	 * after PHY update was requested.
	 */
	param_update_countdown = PARAM_UPDATE_COUNTDOWN + 1U;
	param_update_iteration = PARAM_UPDATE_ITERATION_MAX;
	param_update_count = 0U;
	param_update_idx = 0U;

#if defined(CONFIG_BT_PERIPHERAL) && defined(CONFIG_BT_SHORTER_CONNECTION_INTERVALS)
	sci_step_idx = 0U;
#endif /* CONFIG_BT_PERIPHERAL && CONFIG_BT_SHORTER_CONNECTION_INTERVALS */
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	struct bt_conn_info conn_info;
	int err;

	err = bt_conn_get_info(conn, &conn_info);
	if (err) {
		printk("Failed to get connection info (%d).\n", err);
		return;
	}

	printk("%s: %s role %u, reason 0x%02x %s\n", __func__, bt_conn_dst_str(conn),
	       conn_info.role, reason, bt_hci_err_to_str(reason));

	conn_connected = NULL;
	notify_conn_reset();

	bt_conn_unref(conn);

	last_write_rate = UINT32_MAX;

	if (conn_info.role == BT_CONN_ROLE_CENTRAL) {
		start_scan_func();
	}
}

static void recycled_cb(void)
{
	/* Peripheral: the disconnected connection object is only freed, and thus
	 * available again for a connectable advertiser, once this callback runs.
	 * With CONFIG_BT_MAX_CONN=1 restarting advertising from the disconnected
	 * callback fails with -ENOMEM, so restart it here instead, letting a
	 * reset/reconnecting peer re-establish the link and resume throughput.
	 */
	if (restart_adv_func != NULL) {
		int err = restart_adv_func();

		if (err != 0) {
			printk("Advertising failed to restart (err %d)\n", err);
		}
	}
}

static bool le_param_req(struct bt_conn *conn, struct bt_le_conn_param *param)
{
	printk("%s: int (0x%04x, 0x%04x) lat %u to %u\n", __func__,
	       param->interval_min, param->interval_max, param->latency,
	       param->timeout);

	return true;
}

static void le_param_updated(struct bt_conn *conn, uint16_t interval,
			     uint16_t latency, uint16_t timeout)
{
	printk("%s: int 0x%04x lat %u to %u\n", __func__, interval,
	       latency, timeout);

	data_pause_start("Connection Update");
}

#if defined(CONFIG_BT_FRAME_SPACE_UPDATE)
static void frame_space_updated(struct bt_conn *conn,
				const struct bt_conn_le_frame_space_updated *params)
{
	printk("%s: status 0x%02x frame space %u us phys 0x%02x\n", __func__, params->status,
	       params->frame_space, params->phys);

	if (params->status == BT_HCI_ERR_SUCCESS) {
		data_pause_start("Frame Space Update");
	}
}
#endif /* CONFIG_BT_FRAME_SPACE_UPDATE */

#if defined(CONFIG_BT_SHORTER_CONNECTION_INTERVALS)
static void conn_rate_changed(struct bt_conn *conn, uint8_t status,
			      const struct bt_conn_le_conn_rate_changed *params)
{
	if (status != BT_HCI_ERR_SUCCESS) {
		printk("%s: status 0x%02x\n", __func__, status);
		return;
	}

	printk("%s: interval %u us factor %u lat %u cont %u to %u\n", __func__,
	       params->interval_us, params->subrate_factor, params->peripheral_latency,
	       params->continuation_number, params->supervision_timeout_10ms);

	data_pause_start("Connection Rate change");
}
#endif /* CONFIG_BT_SHORTER_CONNECTION_INTERVALS */

#if defined(CONFIG_BT_SMP)
static void security_changed(struct bt_conn *conn, bt_security_t level,
			     enum bt_security_err err)
{
	printk("%s: to level %u, err %s(%u)\n", __func__, level, bt_security_err_to_str(err), err);
}
#endif

#if defined(CONFIG_BT_USER_PHY_UPDATE)
static void le_phy_updated(struct bt_conn *conn,
			   struct bt_conn_le_phy_info *param)
{
	printk("LE PHY Updated: %s Tx 0x%x, Rx 0x%x\n", bt_conn_dst_str(conn), param->tx_phy,
	       param->rx_phy);

	data_pause_start("PHY Update");
}
#endif /* CONFIG_BT_USER_PHY_UPDATE */

#if defined(CONFIG_BT_USER_DATA_LEN_UPDATE)
static void le_data_len_updated(struct bt_conn *conn,
				struct bt_conn_le_data_len_info *info)
{
	printk("Data length updated: %s max tx %u (%u us) max rx %u (%u us)\n",
	       bt_conn_dst_str(conn), info->tx_max_len, info->tx_max_time, info->rx_max_len,
	       info->rx_max_time);
}
#endif /* CONFIG_BT_USER_DATA_LEN_UPDATE */

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
	.recycled = recycled_cb,
	.le_param_req = le_param_req,
	.le_param_updated = le_param_updated,

#if defined(CONFIG_BT_FRAME_SPACE_UPDATE)
	.frame_space_updated = frame_space_updated,
#endif /* CONFIG_BT_FRAME_SPACE_UPDATE */

#if defined(CONFIG_BT_SHORTER_CONNECTION_INTERVALS)
	.conn_rate_changed = conn_rate_changed,
#endif /* CONFIG_BT_SHORTER_CONNECTION_INTERVALS */

#if defined(CONFIG_BT_SMP)
	.security_changed = security_changed,
#endif

#if defined(CONFIG_BT_USER_PHY_UPDATE)
	.le_phy_updated = le_phy_updated,
#endif /* CONFIG_BT_USER_PHY_UPDATE */

#if defined(CONFIG_BT_USER_DATA_LEN_UPDATE)
	.le_data_len_updated = le_data_len_updated,
#endif /* CONFIG_BT_USER_DATA_LEN_UPDATE */
};

k_timeout_t conn_interval_get(struct bt_conn *conn)
{
	struct bt_conn_info info;

	if (bt_conn_get_info(conn, &info) != 0) {
		return K_MSEC(10);
	}

	return K_USEC(info.le.interval_us);
}

int write_cmd(struct bt_conn *conn)
{
	static uint8_t data[BT_ATT_MAX_ATTRIBUTE_LEN] = {0, };
	static uint16_t data_len;
	uint16_t data_len_max;
	int err;

	if (IS_ENABLED(CONFIG_USE_FIXED_LENGTH_DATA)) {
		data_len_max = CONFIG_USE_FIXED_LENGTH_DATA_LEN;
	} else {
		data_len_max = bt_gatt_get_mtu(conn) - 3;
		if (data_len_max > BT_ATT_MAX_ATTRIBUTE_LEN) {
			data_len_max = BT_ATT_MAX_ATTRIBUTE_LEN;
		}
	}

	if (IS_ENABLED(CONFIG_USE_VARIABLE_LENGTH_DATA)) {
		/* Use incremental length data for every write command */
		/* TODO: Include test case in BabbleSim tests */
		static bool decrement;

		if (decrement) {
			data_len--;
			if (data_len <= 1) {
				data_len = 1;
				decrement = false;
			}
		} else {
			data_len++;
			if (data_len >= data_len_max) {
				data_len = data_len_max;
				decrement = true;
			}
		}
	} else {
		/* Use fixed length data for every write command */
		data_len = data_len_max;
	}

	/* Pass the 16-bit data length value (instead of reference) in
	 * user_data so that unique value is pass for each write callback.
	 * Using handle 0x0001, we do not care if it is writable, we just want
	 * to transmit the data across.
	 */
	err = bt_gatt_write_without_response_cb(conn, 0x0001, data, data_len,
						false, write_cmd_cb,
						UINT_TO_POINTER(data_len));
	if (err) {
		printk("%s: Write cmd failed (%d).\n", __func__, err);
	}

	return err;
}
