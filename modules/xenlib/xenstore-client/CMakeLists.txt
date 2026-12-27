# SPDX-License-Identifier: Apache-2.0

zephyr_library()
xenlib_include_zephyr_headers()
zephyr_library_sources(
  ${ZEPHYR_XENLIB_MODULE_DIR}/xenstore-client/src/xenstore_client.c)
zephyr_library_link_libraries(XEN_STORE_COMMON)
