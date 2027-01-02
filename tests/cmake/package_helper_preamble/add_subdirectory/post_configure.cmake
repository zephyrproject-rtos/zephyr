# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Nordic Semiconductor ASA

set(PH_TEST_CONFIG_SYMBOL CONFIG_PACKAGE_HELPER_PREAMBLE_ADD_SUBDIR)
set(PH_TEST_EXPECT_WARNING "add_subdirectory\\(\\) before find_package\\(Zephyr\\) is not supported")
include(${CMAKE_CURRENT_LIST_DIR}/../common/verify_package_helper.cmake)
