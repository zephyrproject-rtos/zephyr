# Copyright 2021 Google LLC
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(adc_emul)

target_sources(app PRIVATE src/main.c)
target_sources_ifdef(CONFIG_ADC_STREAM app PRIVATE src/stream.c)
