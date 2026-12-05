/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TMAP_PERIPHERAL_AUDIO_CAPTURE_H_
#define TMAP_PERIPHERAL_AUDIO_CAPTURE_H_

#include <zephyr/bluetooth/audio/bap.h>
#include <stddef.h>
#include <stdint.h>

#define AUDIO_CAPTURE_FRAME_DURATION_US 10000U
#define AUDIO_CAPTURE_MIN_OCTETS 30U
#define AUDIO_CAPTURE_MAX_OCTETS 155U
/* The RT1170 EVKB onboard microphone uses IN3R, routed to the right I2S slot. */
#define AUDIO_CAPTURE_MIC_I2S_SLOT 1U

int audio_capture_init(void);
int audio_capture_configure(const struct bt_audio_codec_cfg *codec_cfg);
void audio_capture_start(struct bt_bap_stream *stream);
void audio_capture_stop(struct bt_bap_stream *stream);

typedef void (*audio_capture_pcm_cb_t)(const int16_t *samples, size_t frames, void *user_data);
int audio_capture_start_pcm(audio_capture_pcm_cb_t callback, void *user_data);
void audio_capture_stop_pcm(void *user_data);

#endif /* TMAP_PERIPHERAL_AUDIO_CAPTURE_H_ */
