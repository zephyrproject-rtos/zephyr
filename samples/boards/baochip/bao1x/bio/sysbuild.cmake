# Copyright (c) 2026 Baochip contributors
# SPDX-License-Identifier: Apache-2.0

ExternalZephyrProject_Add(
  APPLICATION bio_core
  SOURCE_DIR ${APP_DIR}/bio_core
  BOARD dabao/bao1x/bio
)

# The main image embeds the image of the BIO core
add_dependencies(${DEFAULT_IMAGE} bio_core)
sysbuild_add_dependencies(CONFIGURE ${DEFAULT_IMAGE} bio_core)
