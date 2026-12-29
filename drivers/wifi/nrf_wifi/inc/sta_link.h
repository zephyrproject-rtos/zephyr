/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @brief Tells a roam of the station from a lost link.
 *
 * The supplicant closes the port both when the link is lost and in every roam.
 * A roam is not a disconnect, so the interface has to stay up in it, while the
 * TX path drops everything but EAPOL until the port is authorized again. The
 * closed port alone therefore does not take the link down. One of these does:
 * - the supplicant deauthenticates, also to give up on an attempt,
 * - the access point in use, or the one being joined, disconnects the station,
 * - the carrier is lost while the port is open,
 * - the supplicant scans while the port is closed, so the roam has failed.
 *
 * This header has no dependencies on the rest of the driver, so that the tests
 * can run it without the hardware.
 */

#ifndef ZEPHYR_DRIVERS_WIFI_NRF_WIFI_STA_LINK_H_
#define ZEPHYR_DRIVERS_WIFI_NRF_WIFI_STA_LINK_H_

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

struct nrf_wifi_sta_link {
	/* Set by the first authorization, and kept in a roam */
	bool up;
	/* Access point in use, or being joined */
	uint8_t bssid[6];
};

static inline void nrf_wifi_sta_link_lost(struct nrf_wifi_sta_link *link)
{
	link->up = false;
}

static inline void nrf_wifi_sta_link_join(struct nrf_wifi_sta_link *link, const uint8_t *bssid)
{
	memcpy(link->bssid, bssid, sizeof(link->bssid));
}

static inline void nrf_wifi_sta_link_authorized(struct nrf_wifi_sta_link *link)
{
	link->up = true;
}

static inline void nrf_wifi_sta_link_carrier_off(struct nrf_wifi_sta_link *link, bool authorized)
{
	/* The old association can take the carrier with it in a roam */
	if (authorized) {
		link->up = false;
	}
}

static inline void nrf_wifi_sta_link_disconnected(struct nrf_wifi_sta_link *link,
						  const uint8_t *bssid, bool authorized)
{
	/* Leaving the old access point is part of a roam */
	if (authorized || memcmp(link->bssid, bssid, sizeof(link->bssid)) == 0) {
		link->up = false;
	}
}

static inline void nrf_wifi_sta_link_scan(struct nrf_wifi_sta_link *link, bool authorized)
{
	if (!authorized) {
		link->up = false;
	}
}

static inline bool nrf_wifi_sta_link_operational(const struct nrf_wifi_sta_link *link,
						 bool carrier_on, bool authorized)
{
	return link->up && (carrier_on || !authorized);
}

#endif /* ZEPHYR_DRIVERS_WIFI_NRF_WIFI_STA_LINK_H_ */
