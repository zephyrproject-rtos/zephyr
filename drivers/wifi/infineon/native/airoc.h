/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_WIFI_INFINEON_NATIVE_AIROC_H_
#define ZEPHYR_DRIVERS_WIFI_INFINEON_NATIVE_AIROC_H_

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/sys/util.h>

#if defined(CONFIG_AIROC_WIFI_BUS_SDIO)
#include <zephyr/sd/sd.h>
#endif
#if defined(CONFIG_AIROC_WIFI_BUS_SPI)
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/spi.h>
#endif

/* Bus functions, the same numbers on SDIO and gSPI */
#define AIROC_F0 0U /* bus control */
#define AIROC_F1 1U /* backplane */
#define AIROC_F2 2U /* frames */

/* Function 1 registers */
#define AIROC_F1_WATERMARK 0x10008U
#define AIROC_F1_WINDOW    0x1000AU /* three bytes: address bits 15, 23:16, 31:24 */
#define AIROC_F1_FRAME_CTL 0x1000DU
#define AIROC_F1_CLOCK_CSR 0x1000EU
#define AIROC_F1_SLEEP_CSR 0x1001FU
#define AIROC_F1_BLHS_H2D  0x10030U
#define AIROC_F1_BLHS_D2H  0x10038U

/* Address of the bus core on the backplane, and its registers from there */
#define AIROC_BUS_CORE           COND_CODE_1(CONFIG_CYW55500, (0x18003000U), (0x18002000U))
#define AIROC_CORE_INT_STATUS    0x20U
#define AIROC_CORE_INT_HOST_MASK 0x24U
#define AIROC_CORE_FUNC_INT_MASK 0x34U
#define AIROC_CORE_CHIP_ID       0x330U
#define AIROC_CORE_INT_HOST      0xF0U /* the interrupts meant for the host */

/* Largest frame on function 2, and the buffer alignment the SD hosts ask for */
#define AIROC_FRAME_MAX 2048U
#define AIROC_BUF_ALIGN 32U

/* Frame header, little endian */
struct airoc_sdpcm {
	uint16_t size;
	uint16_t size_inv;
	uint8_t seq;
	uint8_t chan;
	uint8_t next_len;
	uint8_t hdr_len;
	uint8_t flow_ctl;
	uint8_t credit; /* last sequence number the firmware takes */
	uint8_t rsv[2];
} __packed;

#define AIROC_CHAN_CTL   0U
#define AIROC_CHAN_EVENT 1U
#define AIROC_CHAN_DATA  2U

/* Control message header, little endian */
struct airoc_cdc {
	uint32_t cmd;
	uint32_t len;
	uint32_t flags; /* bit 0 error, bit 1 set, bits 31:16 request id */
	uint32_t status;
} __packed;

#define AIROC_CTL_HDR_LEN  (sizeof(struct airoc_sdpcm) + sizeof(struct airoc_cdc))
/* Data frames: pad bytes and the BDC header follow the frame header. */
#define AIROC_DATA_PAD_LEN 2U
#define AIROC_BDC_HDR_LEN  4U
#define AIROC_DATA_HDR_LEN (sizeof(struct airoc_sdpcm) + AIROC_DATA_PAD_LEN + AIROC_BDC_HDR_LEN)

/* Ioctl numbers */
#define AIROC_C_GET_MAGIC    0U
#define AIROC_C_UP           2U
#define AIROC_C_DOWN         3U
#define AIROC_C_SET_INFRA    20U
#define AIROC_C_SET_AUTH     22U
#define AIROC_C_SET_SSID     26U
#define AIROC_C_DISASSOC     52U
#define AIROC_C_SET_PM       86U
#define AIROC_C_SET_AP       118U
#define AIROC_C_GET_RSSI     127U
#define AIROC_C_SET_WSEC     134U
#define AIROC_C_SET_WPA_AUTH 165U
#define AIROC_C_GET_VAR      262U
#define AIROC_C_SET_VAR      263U
#define AIROC_C_DEAUTH       201U
#define AIROC_C_SET_WSEC_PMK 268U

/* Firmware events */
#define AIROC_E_SET_SSID     0U
#define AIROC_E_AUTH         3U
#define AIROC_E_DEAUTH       5U
#define AIROC_E_DEAUTH_IND   6U
#define AIROC_E_ASSOC_IND    8U
#define AIROC_E_REASSOC_IND  10U
#define AIROC_E_DISASSOC     11U
#define AIROC_E_DISASSOC_IND 12U
#define AIROC_E_LINK         16U
#define AIROC_E_ROAM         19U
#define AIROC_E_PSK_SUP      46U
#define AIROC_E_IF           54U
#define AIROC_E_ESCAN_RESULT 69U
#define AIROC_E_MASK_LEN     24U
#define AIROC_EV_FLAG_LINK   BIT(0)

#define AIROC_WSEC_TKIP     2U
#define AIROC_WSEC_AES      4U
#define AIROC_WPA_AUTH_PSK  0x4U
#define AIROC_WPA2_AUTH_PSK 0x80U

/* Scan request without a channel list */
#define AIROC_ESCAN_LEN 72U
#define AIROC_SCAN_SEEN 16U

struct airoc_event {
	uint32_t type;
	uint32_t status;
	uint32_t reason;
	uint16_t flags;
	uint8_t bsscfg; /* index of the BSS the event is about, with an AP next to the station */
	const uint8_t *addr;
	const uint8_t *data;
	size_t len;
};

struct airoc_ctl;
typedef void (*airoc_ctl_done_t)(const struct device *dev, struct airoc_ctl *ctl);

/*
 * A control request. The driver thread submits it, sends it when the previous
 * one has its reply and calls done, if set, with status set.
 */
struct airoc_ctl {
	sys_snode_t node;
	uint32_t cmd;
	const char *iovar; /* variable name for GET_VAR and SET_VAR */
	void *buf;         /* value sent, and for a get where the reply goes */
	const void *tail;  /* more value bytes of a set, sent after buf */
	uint16_t len;
	uint16_t tail_len;
	bool set;
	uint8_t ifidx; /* firmware interface, with an AP next to the station */
	int status;
	airoc_ctl_done_t done;
};

enum airoc_req_type {
	AIROC_REQ_SCAN,
	AIROC_REQ_CONNECT,
	AIROC_REQ_DISCONNECT,
	AIROC_REQ_STATUS,
	AIROC_REQ_AP_ENABLE,
	AIROC_REQ_AP_DISABLE,
	AIROC_REQ_AP_STATUS,
	AIROC_REQ_AP_KICK,
};

/* A management request, on the caller's stack until the driver thread answers. */
struct airoc_req {
	void *fifo_reserved;
	enum airoc_req_type type;
	void *arg;
	int result;
	struct k_sem done;
};

enum airoc_scan_state {
	AIROC_SCAN_IDLE,
	AIROC_SCAN_START, /* request sent, waits for the firmware to take it */
	AIROC_SCAN_RUN,   /* results arrive as events */
	AIROC_SCAN_ABORT, /* ran too long, abort sent */
};

struct airoc_scan {
	enum airoc_scan_state state;
	uint16_t sync_id;
	scan_result_cb_t cb;
	k_timepoint_t deadline;
	struct airoc_ctl ctl;
	uint8_t params[AIROC_ESCAN_LEN];
	/* Access points reported last, to tell repeated results */
	uint8_t seen[AIROC_SCAN_SEEN][WIFI_MAC_ADDR_LEN];
	uint8_t seen_next;
};

enum airoc_join_state {
	AIROC_JOIN_IDLE,
	AIROC_JOIN_CONFIG, /* security settings go out one by one */
	AIROC_JOIN_ASSOC,  /* waits for link and keys */
	AIROC_JOIN_SETTLE, /* joined, gives frames time to get through */
	AIROC_JOIN_RETRY,  /* leaves a failed attempt, then tries again */
	AIROC_JOIN_UP,
	AIROC_JOIN_ABORT, /* waits for the request in flight, then leaves */
	AIROC_JOIN_LEAVE, /* disconnect sent */
	AIROC_JOIN_SCAN,  /* looks for the access point to pin the join to */
};

/* Access points of one security found by the scan of an auto join, and the strongest */
struct airoc_auto_bss {
	uint8_t count;
	int8_t rssi;
	uint8_t channel;
	uint8_t band;
	uint8_t bssid[WIFI_MAC_ADDR_LEN];
};

#define AIROC_AUTO_SECS 3U /* WPA-PSK, WPA2-PSK and WPA3-SAE */

/* What scans found of a network */
struct airoc_cache_entry {
	uint32_t stamp;   /* uptime in ms of the last result */
	uint16_t sync_id; /* scan the results came from */
	uint8_t ssid_len; /* 0: unused */
	uint8_t ssid[WIFI_SSID_MAX_LEN];
	struct airoc_auto_bss found[AIROC_AUTO_SECS];
};

#if defined(CONFIG_WIFI_AIROC_HOST_SCAN_CACHE)
struct airoc_cache {
	struct airoc_cache_entry entry[CONFIG_WIFI_AIROC_HOST_SCAN_CACHE_SIZE];
	struct airoc_cache_entry *used; /* by the join */
};
#endif

/* Count a scan result under each security a WPA auto join can use with it. */
void airoc_auto_count(struct airoc_auto_bss *found, const struct wifi_scan_result *res);
/* Scan cache, with CONFIG_WIFI_AIROC_HOST_SCAN_CACHE */
void airoc_cache_add(const struct device *dev, const struct wifi_scan_result *res);
bool airoc_cache_find(const struct device *dev);
void airoc_cache_drop(const struct device *dev);

struct airoc_join {
	enum airoc_join_state state;
	uint8_t step; /* setting being sent in AIROC_JOIN_CONFIG */
	uint8_t tries_left; /* 0: no limit but end */
	uint8_t mfp;        /* asked for, enum wifi_mfp_options */
	uint8_t seen; /* AIROC_SEEN_* events of this attempt */
	bool was_up;
	bool user_left; /* a disconnect request ends this join */
	bool cached;    /* WPA auto: the join took the scan cache instead of a scan */
	bool auto_sec;  /* WPA auto: the scan picks the security */
	int status;     /* reported when the join ends */
	k_timepoint_t deadline; /* of the step that waits */
	k_timepoint_t end;      /* of the whole join */
	struct airoc_ctl ctl;
	enum wifi_security_type security;
	uint8_t ssid_len;
	uint8_t key_len;
	uint8_t ssid[WIFI_SSID_MAX_LEN];
	uint8_t key[WIFI_SAE_PSWD_MAX_LEN];
	uint8_t bssid[WIFI_MAC_ADDR_LEN];
	/* With pin set, every attempt keeps to the BSSID or channel asked for. */
	uint8_t channel; /* or WIFI_CHANNEL_ANY */
	uint8_t band;
	bool pin;
	bool pin_bssid;
	bool pin_asked; /* the request named the BSSID or channel */
	/* Value of the setting in flight */
	union {
		uint32_t word[2];
		uint8_t raw[WIFI_SAE_PSWD_MAX_LEN + 4];
		/* While an auto join scans, no setting is in flight. */
		struct airoc_auto_bss found[AIROC_AUTO_SECS];
	} val;
};

enum airoc_ap_state {
	AIROC_AP_IDLE,
	AIROC_AP_CONFIG, /* settings go out one by one */
	AIROC_AP_START,  /* waits for the firmware: the AP's interface or its link */
	AIROC_AP_UP,
	AIROC_AP_STOP, /* BSS down and AP mode off go out */
};

/*
 * The soft AP. Without WIFI_AIROC_AP_STA it takes the primary interface
 * while there is no station join, and its settings go out through the idle
 * join's request, buffers and credentials. With it the AP has a BSS, a
 * firmware interface, a network interface and buffers of its own.
 */
struct airoc_ap {
	enum airoc_ap_state state;
	uint8_t step;
	uint8_t chan;
	uint8_t ifidx;         /* firmware interface, learned when the BSS is made */
	int status;            /* reported to req when the start or stop ends */
	struct airoc_req *req; /* the enable or disable request waiting */
	k_timepoint_t deadline;
#if defined(CONFIG_WIFI_AIROC_AP_STA)
	struct net_if *iface;
	uint8_t mac[WIFI_MAC_ADDR_LEN];
	struct airoc_join cfg;
#endif
};

/* The interface status query: two reads from the firmware while connected. */
struct airoc_status {
	struct airoc_req *req;
	struct airoc_ctl ctl;
	uint32_t val;
};

struct airoc_bus_api {
	/* Power the chip and bring the bus up to where function 1 answers. */
	int (*init)(const struct device *dev);
	/*
	 * Read or write bytes of function 0 or 1. Buffers of more than one byte
	 * are aligned to AIROC_BUF_ALIGN, as are the frame buffers.
	 */
	int (*read)(const struct device *dev, uint8_t fn, uint32_t addr, void *buf, size_t len);
	int (*write)(const struct device *dev, uint8_t fn, uint32_t addr, const void *buf,
		     size_t len);
	/* Wait until the firmware takes frames, then set up what needs it running. */
	int (*start)(const struct device *dev);
	/* Read the next frame into rx_buf. *len is 0 when there is none. */
	int (*rx_frame)(const struct device *dev, uint8_t **frame, size_t *len);
	/* Send the frame of len bytes in buf, which has room for padding. */
	int (*tx_frame)(const struct device *dev, uint8_t *buf, size_t len);
	/* Let the device interrupt post AIROC_EV_IRQ again. */
	void (*int_enable)(const struct device *dev);
	/* Optional: acknowledge the device interrupt before frames are read. */
	void (*int_ack)(const struct device *dev);
	/* Largest backplane (function 1) transfer, used for registers and the firmware download */
	uint16_t bp_chunk;
	/* Function 2 watermark, set once start succeeds */
	uint8_t watermark;
};

extern const struct airoc_bus_api airoc_sdio_api;
extern const struct airoc_bus_api airoc_gspi_api;

#if defined(CONFIG_AIROC_WIFI_BUS_SDIO)
struct airoc_sdio_config {
	const struct device *sdhc;
};

struct airoc_sdio_data {
	struct sd_card card;
	struct sdio_func f1, f2;
};
#endif

#if defined(CONFIG_AIROC_WIFI_BUS_SPI)
/* The "host_wake" pin state makes a shared data pin a GPIO input. */
#define PINCTRL_STATE_HOST_WAKE PINCTRL_STATE_PRIV_START

struct airoc_gspi_config {
	struct spi_dt_spec spi;
	struct gpio_dt_spec select;
	struct gpio_dt_spec host_wake;
	bool half_duplex;
	/* Pin states of a data line that doubles as the interrupt, NULL if there is none */
	const struct pinctrl_dev_config *pins;
};

struct airoc_gspi_data {
	struct gpio_callback cb;
	const struct device *dev; /* for the interrupt callback */
	bool armed;
	bool word32;
	uint8_t cmd[4];
};
#endif

/* The bus to the chip: its functions and its devicetree configuration. */
struct airoc_bus {
	const struct airoc_bus_api *api;
	union {
#if defined(CONFIG_AIROC_WIFI_BUS_SDIO)
		struct airoc_sdio_config sdio;
#endif
#if defined(CONFIG_AIROC_WIFI_BUS_SPI)
		struct airoc_gspi_config gspi;
#endif
	};
};

/* State of the bus */
union airoc_bus_data {
#if defined(CONFIG_AIROC_WIFI_BUS_SDIO)
	struct airoc_sdio_data sdio;
#endif
#if defined(CONFIG_AIROC_WIFI_BUS_SPI)
	struct airoc_gspi_data gspi;
#endif
};

#define AIROC_SDIO_BUS_DT_INST(inst)                                                               \
	{                                                                                          \
		.api = &airoc_sdio_api,                                                            \
		.sdio = {.sdhc = DEVICE_DT_GET(DT_INST_BUS(inst))},                                \
	}

#define AIROC_GSPI_OPERATION(inst)                                                                 \
	(SPI_WORD_SET(8) | SPI_TRANSFER_MSB |                                                      \
	 (DT_INST_PROP_OR(inst, spi_half_duplex, 0) ? SPI_HALF_DUPLEX : SPI_FULL_DUPLEX))

#define AIROC_GSPI_PINS(inst)                                                                      \
	COND_CODE_1(DT_INST_PROP_OR(inst, spi_data_irq_shared, 0),                                 \
		    (PINCTRL_DT_INST_DEV_CONFIG_GET(inst)), (NULL))

#define AIROC_GSPI_BUS_DT_INST(inst)                                                               \
	{                                                                                          \
		.api = &airoc_gspi_api,                                                            \
		.gspi =                                                                            \
			{                                                                          \
				.spi = SPI_DT_SPEC_INST_GET(inst, AIROC_GSPI_OPERATION(inst)),     \
				.select = GPIO_DT_SPEC_INST_GET_OR(inst, bus_select_gpios, {0}),   \
				.host_wake = GPIO_DT_SPEC_INST_GET(inst, wifi_host_wake_gpios),    \
				.half_duplex = DT_INST_PROP_OR(inst, spi_half_duplex, 0),          \
				.pins = AIROC_GSPI_PINS(inst),                                     \
			},                                                                         \
	}

#define AIROC_BUS_DT_INST(inst)                                                                    \
	COND_CODE_1(DT_INST_ON_BUS(inst, spi), (AIROC_GSPI_BUS_DT_INST(inst)),                     \
		    (AIROC_SDIO_BUS_DT_INST(inst)))

struct airoc_config {
	struct airoc_bus bus;
	struct gpio_dt_spec reg_on;
};

#define AIROC_EV_IRQ BIT(0)
#define AIROC_EV_TX  BIT(1)
#define AIROC_EV_REQ BIT(2)

/* Transmit state. Sequence numbers wrap at 8 bits. */
struct airoc_tx {
	struct net_pkt *pkt;   /* taken from txq, waits for credit */
	uint8_t seq;           /* sequence number of the next frame sent */
	uint8_t max;           /* last sequence number the firmware takes */
	uint8_t stop;          /* per-priority bits; data waits while any is set */
	bool blocked;          /* pkt waits for credit or for stop to clear */
	k_timepoint_t poke_at; /* next credit poke while blocked */
	k_timepoint_t pace_end; /* data frames are spaced until then */
	k_timepoint_t pace_at;  /* earliest time of the next spaced data frame */
	k_timepoint_t stall_at; /* when the blocked pkt marks a stall, then when to query */
};

/* Control path state: one request in flight at a time */
struct airoc_ctl_path {
	sys_slist_t pending;    /* submitted, waits to be sent */
	struct airoc_ctl *cur;  /* sent, waits for its reply */
	uint16_t id;            /* id of cur; the reply carries it back */
	bool poked;             /* cur got its one poke */
	uint8_t timeouts;       /* requests in a row that timed out */
	k_timepoint_t poke_at;  /* when to poke for cur's reply */
	k_timepoint_t deadline; /* when cur fails with -ETIMEDOUT */
	bool waiting;           /* pending waits for credit */
	k_timepoint_t wait_end; /* when the first of pending fails with -ETIMEDOUT */
	struct airoc_ctl alive; /* asks in a stall whether the firmware still answers */
	uint32_t magic;         /* the answer */
};

struct airoc_data {
	struct net_if *iface;
	uint8_t mac[6];
	atomic_t dead; /* set once by the driver thread */

	/* Inputs of the driver thread */
	struct k_event events;
	struct k_fifo txq;
	atomic_t txq_stalled; /* the firmware takes no frames; txq drops packets */
	struct k_fifo reqq;

	/* Everything below belongs to the driver thread. */
	uint32_t window;
	struct airoc_tx tx;
	uint8_t rx_errors;
	struct airoc_ctl_path ctl;

	struct airoc_scan scan;
	struct airoc_join join;
#if defined(CONFIG_WIFI_AIROC_HOST_SCAN_CACHE)
	struct airoc_cache cache;
#endif
	struct airoc_status status;
#if defined(CONFIG_WIFI_AIROC_AP)
	struct airoc_ap ap;
#endif

	union airoc_bus_data bus;
	struct k_thread thread;
	uint8_t reg_buf[AIROC_BUF_ALIGN] __aligned(AIROC_BUF_ALIGN);
	uint8_t rx_buf[AIROC_BUF_ALIGN + AIROC_FRAME_MAX] __aligned(AIROC_BUF_ALIGN);
	uint8_t tx_buf[AIROC_FRAME_MAX] __aligned(AIROC_BUF_ALIGN);
};

static inline bool airoc_is_dead(struct airoc_data *data)
{
	return atomic_get(&data->dead) != 0;
}

/* Bus operations, for the driver thread */
static inline int airoc_bus_init(const struct device *dev)
{
	const struct airoc_config *cfg = dev->config;

	return cfg->bus.api->init(dev);
}

static inline int airoc_bus_read(const struct device *dev, uint8_t fn, uint32_t addr, void *buf,
				 size_t len)
{
	const struct airoc_config *cfg = dev->config;

	return cfg->bus.api->read(dev, fn, addr, buf, len);
}

static inline int airoc_bus_write(const struct device *dev, uint8_t fn, uint32_t addr,
				  const void *buf, size_t len)
{
	const struct airoc_config *cfg = dev->config;

	return cfg->bus.api->write(dev, fn, addr, buf, len);
}

static inline int airoc_bus_start(const struct device *dev)
{
	const struct airoc_config *cfg = dev->config;

	return cfg->bus.api->start(dev);
}

static inline int airoc_bus_rx_frame(const struct device *dev, uint8_t **frame, size_t *len)
{
	const struct airoc_config *cfg = dev->config;

	return cfg->bus.api->rx_frame(dev, frame, len);
}

static inline int airoc_bus_tx_frame(const struct device *dev, uint8_t *buf, size_t len)
{
	const struct airoc_config *cfg = dev->config;

	return cfg->bus.api->tx_frame(dev, buf, len);
}

static inline void airoc_bus_int_enable(const struct device *dev)
{
	const struct airoc_config *cfg = dev->config;

	cfg->bus.api->int_enable(dev);
}

static inline void airoc_bus_int_ack(const struct device *dev)
{
	const struct airoc_config *cfg = dev->config;

	if (cfg->bus.api->int_ack != NULL) {
		cfg->bus.api->int_ack(dev);
	}
}

/* Backplane access for the driver thread */
int airoc_reg_read(const struct device *dev, uint32_t addr, uint8_t *val);
int airoc_reg_write(const struct device *dev, uint32_t addr, uint8_t val);
int airoc_bp_read32(const struct device *dev, uint32_t addr, uint32_t *val);
int airoc_bp_write32(const struct device *dev, uint32_t addr, uint32_t val);
int airoc_bp_write(const struct device *dev, uint32_t addr, const uint8_t *buf, size_t len);

/* Driver thread: download and start the firmware. */
int airoc_boot(const struct device *dev);
/* Driver thread, before its main loop: configure the running firmware. */
int airoc_setup(const struct device *dev);
/* Poll a function 1 register until all bits of mask are set. */
int airoc_reg_wait(const struct device *dev, uint32_t addr, uint8_t mask, uint32_t timeout_ms);

/* Driver thread: queue a control request to be sent. */
void airoc_ctl_submit(const struct device *dev, struct airoc_ctl *ctl);
/* Driver thread, before its main loop: send a control request and wait for its reply. */
int airoc_ctl_sync(const struct device *dev, uint32_t cmd, const char *iovar, bool set, void *buf,
		   size_t len, const void *tail, size_t tail_len);
int airoc_request(const struct device *dev, enum airoc_req_type type, void *arg);

/* Management state machines, all called from the driver thread */
void airoc_mgmt_request(const struct device *dev, struct airoc_req *req);
void airoc_mgmt_event(const struct device *dev, const struct airoc_event *ev);
void airoc_mgmt_timeout(const struct device *dev);
void airoc_mgmt_dead(const struct device *dev);
k_timepoint_t airoc_mgmt_deadline(const struct device *dev);

static inline void airoc_req_end(struct airoc_req *req, int result)
{
	req->result = result;
	k_sem_give(&req->done);
}

/*
 * Soft AP, from the management state machines. The AP takes the requests and
 * events that are its own and answers true for them.
 */
bool airoc_ap_busy(const struct device *dev);
bool airoc_ap_request(const struct device *dev, struct airoc_req *req);
bool airoc_ap_event(const struct device *dev, const struct airoc_event *ev);
k_timepoint_t airoc_ap_deadline(const struct device *dev, k_timepoint_t t);
void airoc_ap_timeout(const struct device *dev);
void airoc_ap_dead(const struct device *dev);
int airoc_mgmt_ap_enable(const struct device *dev, struct net_if *iface,
			 struct wifi_connect_req_params *params);
int airoc_mgmt_ap_disable(const struct device *dev, struct net_if *iface);
int airoc_mgmt_ap_kick(const struct device *dev, struct net_if *iface, const uint8_t *mac);

extern const struct wifi_mgmt_ops airoc_mgmt_ops;

#endif /* ZEPHYR_DRIVERS_WIFI_INFINEON_NATIVE_AIROC_H_ */
