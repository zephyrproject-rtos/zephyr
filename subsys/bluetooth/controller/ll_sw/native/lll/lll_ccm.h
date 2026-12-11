/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_BLUETOOTH_CONTROLLER_LL_SW_NATIVE_LLL_LLL_CCM_H_
#define ZEPHYR_SUBSYS_BLUETOOTH_CONTROLLER_LL_SW_NATIVE_LLL_LLL_CCM_H_

/* The radio model has no CCM, so PDUs are encrypted and decrypted in
 * software, a whole PDU at a time (Core Spec Vol 6, Part E). The header mask
 * selects the bits of the first header octet that are authenticated.
 */

/* The header mask of a data channel PDU: NESN, SN and MD can change on a
 * retransmission, so they are not authenticated.
 */
#define LLL_CCM_HDR_MASK_DC ((uint8_t)~(BIT(2) | BIT(3) | BIT(4)))

/* Encrypt the payload of pdu into out, appending the MIC. A PDU without
 * payload is copied as is.
 */
void lll_ccm_encrypt(const struct ccm *cnf, uint8_t hdr_mask, const struct pdu_data *pdu,
		     struct pdu_data *out);

/* Decrypt the payload of pdu into out, without the MIC. Returns true if the
 * MIC is valid. A PDU without payload is copied as is and is valid.
 */
bool lll_ccm_decrypt(const struct ccm *cnf, uint8_t hdr_mask, const struct pdu_data *pdu,
		     struct pdu_data *out);

/* Check the CCM against the sample data of the Core Specification. Returns 0
 * if it matches.
 */
int lll_ccm_ut(void);

#endif /* ZEPHYR_SUBSYS_BLUETOOTH_CONTROLLER_LL_SW_NATIVE_LLL_LLL_CCM_H_ */
