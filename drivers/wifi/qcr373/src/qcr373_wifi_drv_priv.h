#ifndef ZEPHYR_DRIVERS_WIFI_QCR373_WIFI_DRV_PRIV_H_
#define ZEPHYR_DRIVERS_WIFI_QCR373_WIFI_DRV_PRIV_H_

#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_mgmt.h>

enum qcr373_state_flag {
	QCR373_STA_STOPPED,
	QCR373_STA_STARTED,
	QCR373_STA_MONITOR,
	QCR373_STA_CONNECTING,
	QCR373_STA_DISCONNECTING,
	QCR373_STA_CONNECTED,
	QCR373_AP_STARTED,
	QCR373_AP_CONNECTED,
	QCR373_AP_DISCONNECTED,
	QCR373_AP_STOPPED,
};

struct qcr373_wifi_status {
	char ssid[WIFI_SSID_MAX_LEN + 1];
	char key[WIFI_PSK_MAX_LEN + 1];
	enum wifi_security_type security;
	enum wifi_mfp_options mfp;
	bool connected;
	uint8_t channel;
	int rssi;
};

struct qcr373_wifi_ps_state {
	enum wifi_ps enabled;
	unsigned short listen_interval;
	enum wifi_ps_wakeup_mode wakeup_mode;
	enum wifi_ps_mode mode;
	unsigned int timeout_ms;
	enum wifi_ps_exit_strategy exit_strategy;
};

struct qcr373_wifi_runtime {
	void *fhostvif;
	uint8_t mac_addr[WIFI_MAC_ADDR_LEN];
#if defined(CONFIG_NET_STATISTICS_WIFI)
	struct net_stats_wifi stats;
#endif
	struct qcr373_wifi_status status;
	struct qcr373_wifi_ps_state ps;
	scan_result_cb_t scan_cb;
	uint16_t monitor_channel;
	uint16_t monitor_buffer_size;
	enum wifi_frequency_bands monitor_band;
	uint8_t monitor_filter;
	bool monitor_enabled;
	uint32_t monitor_rx_count;
	uint32_t monitor_rx_dropped;
	uint8_t state;
};

extern struct net_if *qcr373_wifi_iface;
extern struct qcr373_wifi_runtime qcr373_data;

#if defined(CONFIG_QCR373_WIFI_AP_STA_MODE)
extern struct net_if *qcr373_wifi_iface_ap;
extern struct qcr373_wifi_runtime qcr373_ap_sta_data;
#endif

int qcr373_wifi_dev_init(const struct device *dev);
void qcr373_wifi_event_handler(uint32_t code, uint32_t code1);

void *net_al_tx_buf_alloc(int32_t timeout);
void net_al_tx_buf_free(void *buf);
void net_al_tx_buf_set_len(void *buf, int length);

#endif /* ZEPHYR_DRIVERS_WIFI_QCR373_WIFI_DRV_PRIV_H_ */
