# SPDX-FileCopyrightText: Copyright (c) 2026 Swarovski Optik AG & Co. KG
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(ads7142_sample)

# Demo is selected by the driver mode:
#   manual mode     -> poll.c    (prj.conf)
#   autonomous mode -> monitor.c (prj.conf + overlay-monitor.conf)
if(CONFIG_ADS7142_MODE_AUTONOMOUS)
  target_sources(app PRIVATE src/monitor.c)
else()
  target_sources(app PRIVATE src/poll.c)
endif()
