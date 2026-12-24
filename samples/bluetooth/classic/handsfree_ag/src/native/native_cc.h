/* native_cc.h - Simulated call list for HFP AG native call control */
/*
 * Copyright (c) 2026 Xiaomi Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef NATIVE_CC_H_
#define NATIVE_CC_H_

#include <zephyr/bluetooth/classic/hfp_ag.h>

int native_cc_init(void);
void native_cc_start_call(struct bt_hfp_ag *ag);
void native_cc_sco_connected(struct bt_hfp_ag *ag);
void native_cc_sco_disconnected(void);
void native_cc_reset(void);

#endif /* NATIVE_CC_H_ */
