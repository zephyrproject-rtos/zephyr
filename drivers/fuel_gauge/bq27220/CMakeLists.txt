# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

zephyr_library_sources(bq27220.c)

zephyr_include_directories_ifdef(CONFIG_EMUL_BQ27220 .)
zephyr_library_sources_ifdef(CONFIG_EMUL_BQ27220 emul_bq27220.c)
