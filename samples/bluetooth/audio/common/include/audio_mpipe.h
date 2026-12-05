/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SAMPLES_BLUETOOTH_AUDIO_COMMON_AUDIO_MPIPE_H_
#define ZEPHYR_SAMPLES_BLUETOOTH_AUDIO_COMMON_AUDIO_MPIPE_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/bluetooth/iso.h>
#include <zephyr/net_buf.h>

#include <audio_playback.h>

/*
 * The functions declared in this header are provided only when
 * CONFIG_SAMPLE_BT_AUDIO_MPIPE is enabled. Their implementation sources
 * (audio_mpipe.c and the selected PCM sink backend) are omitted from the
 * build otherwise - there is no no-op stub to link against - so every caller
 * must guard the call with IS_ENABLED(CONFIG_SAMPLE_BT_AUDIO_MPIPE).
 */

/**
 * @brief Initialise the mpipe playback pipeline.
 *
 * Sets the initial output volume to 200 on the 0..255 VCS scale.
 *
 * Must be called once at boot before any stream is started. Guard the call
 * with IS_ENABLED(CONFIG_SAMPLE_BT_AUDIO_MPIPE).
 *
 * @return 0 on success, negative errno otherwise.
 */
int sample_bt_audio_mpipe_init(void);

/**
 * @brief Start the mpipe playback pipeline for a newly accepted stream.
 *
 * Safe to call from a BAP RX workqueue context; the actual codec/I2S and
 * pipeline bring-up is deferred to a dedicated workqueue.
 *
 * @param cfg Negotiated LC3 stream parameters.
 *
 * @return 0 on success, negative errno otherwise.
 */
int sample_bt_audio_mpipe_start(const struct sample_bt_audio_pcm_cfg *cfg);

/**
 * @brief Stop the mpipe playback pipeline.
 *
 * Asynchronous: records the stop intent and defers the blocking pipeline and
 * transport teardown to the dedicated workqueue, then returns immediately.
 */
void sample_bt_audio_mpipe_stop(void);

/**
 * @brief Copy a received BAP SDU for the mpipe source element.
 *
 * A fixed-size FIFO stores SDU copies in reception order. Its depth is set by
 * CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_PCM_QUEUE_DEPTH. When full, it discards the
 * oldest pending SDU to admit the newest.
 * Invalid SDUs trigger packet-loss concealment in FIFO order. Before the first
 * notification, the source waits without generating PCM. Once notifications begin,
 * an empty queue and two SDU periods without any notification enable fallback PLC,
 * paced at one SDU per period. Any notification resets the inactivity deadline.
 * Decoded blocks enter a separate four-block PCM FIFO. A dedicated playback thread
 * starts the sink after the first decoded block, waits for two queued blocks before
 * playing audio, and feeds silence during prebuffering or decoder starvation.
 * A full PCM FIFO discards its oldest queued block. Sink errors stop the pipeline.
 *
 * @param info ISO receive info from the BAP stream_recv callback.
 * @param buf ISO SDU. The payload is copied before returning; the pipeline
 *            does not retain a reference to the Bluetooth buffer.
 */
void sample_bt_audio_mpipe_recv(const struct bt_iso_recv_info *info, struct net_buf *buf);

/**
 * @brief Apply a VCS-scale (0..255) output volume to the codec.
 *
 * @param vcs_volume Volume in the 0..255 VCS range.
 */
void sample_bt_audio_mpipe_set_volume(uint8_t vcs_volume);

/**
 * @brief Mute or unmute the codec output.
 *
 * @param mute true to mute, false to unmute.
 */
void sample_bt_audio_mpipe_set_mute(bool mute);
#endif /* ZEPHYR_SAMPLES_BLUETOOTH_AUDIO_COMMON_AUDIO_MPIPE_H_ */
