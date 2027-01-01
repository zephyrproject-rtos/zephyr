# Copyright (c) 2026 Baochip contributors
# SPDX-License-Identifier: Apache-2.0

# Each BIO core is a CPU cluster, with an image of its own
foreach(core RANGE 3)
  ExternalZephyrProject_Add(
    APPLICATION bio_core${core}
    SOURCE_DIR ${APP_DIR}/bio_core
    BOARD dabao/bao1x/bio${core}
  )

  # The main image embeds the images of the BIO cores
  add_dependencies(${DEFAULT_IMAGE} bio_core${core})
  sysbuild_add_dependencies(CONFIGURE ${DEFAULT_IMAGE} bio_core${core})
endforeach()
