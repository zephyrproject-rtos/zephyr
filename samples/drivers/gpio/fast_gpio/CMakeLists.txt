# SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
# SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
#
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED COMPONENTS HINTS $ENV{ZEPHYR_BASE})
project(fast_gpio)

target_sources(app PRIVATE src/main.c src/consumer.c)

if(CONFIG_LIBRARY_DRIVERS_GPIO_INTERFACE)
  # Compile the GPIO driver sources in app, in one translation unit with
  # main.c, so the toggle loop inlines down to the register writes.
  # consumer.c stays a separate translation unit and calls through the
  # device API vtable.
  target_link_libraries(app PRIVATE drivers__gpio)
  get_target_property(gpio_sources drivers__gpio INTERFACE_SOURCES)
  set_source_files_properties(src/main.c ${gpio_sources}
    TARGET_DIRECTORY app PROPERTIES UNITY_GROUP fast_gpio)
  set_target_properties(app PROPERTIES
    UNITY_BUILD ON
    UNITY_BUILD_MODE GROUP
  )
endif()
