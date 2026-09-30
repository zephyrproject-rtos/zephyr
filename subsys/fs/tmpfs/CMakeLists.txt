# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

zephyr_library_named(TMPFS)
zephyr_library_include_directories(${ZEPHYR_BASE}/subsys/fs)
zephyr_library_sources(tmpfs.c)
zephyr_library_link_libraries(FS)
