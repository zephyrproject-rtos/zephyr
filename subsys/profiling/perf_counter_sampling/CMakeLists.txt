# SPDX-License-Identifier: Apache-2.0

zephyr_sources(perf_counter_sampling.c)
zephyr_sources_ifdef(CONFIG_ARM64 perf_counter_sampling_arm64.c)
