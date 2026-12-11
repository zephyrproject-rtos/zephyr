# SPDX-FileCopyrightText: Copyright (c) 2026 Basalte bv
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_sources(eap_peer.c)

if(CONFIG_EAP_PEER_TLS)
  zephyr_library_sources(eap_tls.c)
  zephyr_library_include_directories(${ZEPHYR_BASE}/subsys/net/lib/tls_credentials)
  zephyr_library_link_libraries_ifdef(CONFIG_MBEDTLS_BUILTIN mbedtls_iface)
endif()

zephyr_linker_sources(SECTIONS iterables.ld)
zephyr_iterable_section(NAME net_eap_peer_method KVMA RAM_REGION GROUP RODATA_REGION)
