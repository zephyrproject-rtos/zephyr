# SPDX-FileCopyrightText: Copyright (c) 2026 Basalte bv
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_sources(eap_peer.c)

zephyr_linker_sources(SECTIONS iterables.ld)
zephyr_iterable_section(NAME net_eap_peer_method KVMA RAM_REGION GROUP RODATA_REGION)
