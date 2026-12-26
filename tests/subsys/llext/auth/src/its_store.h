/*
 * Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TESTS_LLEXT_AUTH_ITS_STORE_H_
#define TESTS_LLEXT_AUTH_ITS_STORE_H_

#include <stdbool.h>

/* Make every ITS read fail with PSA_ERROR_STORAGE_FAILURE */
void its_store_fail_reads(bool fail);

/* Make every ITS write fail with PSA_ERROR_STORAGE_FAILURE */
void its_store_fail_writes(bool fail);

#endif /* TESTS_LLEXT_AUTH_ITS_STORE_H_ */
