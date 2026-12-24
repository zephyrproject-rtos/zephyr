# Copyright (c) 2026 Baochip contributors
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_include_directories(include)

zephyr_library_sources(bao1x_pke.c)
zephyr_library_sources_ifdef(CONFIG_BAO1X_PSA_CRYPTO bao1x_psa_ecc.c)
