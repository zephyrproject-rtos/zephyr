/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Room for the replacements of the instructions that bio_erratum.py takes out of the image */
. = ALIGN(4);
__bao1x_bio_erratum_start = .;
. += CONFIG_BAO1X_BIO_ERRATUM_PATCH_SIZE;
__bao1x_bio_erratum_end = .;
