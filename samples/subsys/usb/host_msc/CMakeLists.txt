# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(usb_host_msc)

target_sources(app PRIVATE
  src/main.c
  src/usb_host_dump.c
)

if(CONFIG_SAMPLE_USB_HOST_MSC_FAT_FILE_DEMO)
  target_sources(app PRIVATE
    src/msc_fat_file_demo.c
  )
endif()

if(CONFIG_SAMPLE_USB_HOST_MSC_FS_SHELL)
  target_sources(app PRIVATE
    src/msc_multi_mount.c
    src/msc_shell.c
  )
endif()

if(CONFIG_SAMPLE_USB_HOST_MSC_LARGE_FILE_WRITE)
  target_sources(app PRIVATE src/msc_large_file_write.c)
endif()
