# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(fat_fs_api)

target_sources(app PRIVATE
  src/common.c
  src/main.c
  src/test_fat_fs.c
  src/test_fat_dir.c
  src/test_fat_mount.c
  src/test_fat_rename.c
  src/test_fat_rename.c
  src/test_fat_rd_only_mount.c
  src/test_fat_file.c
  src/test_fat_cve.c
  src/test_fat_utime.c
  ../common/test_fs_open_flags.c
)
if(CONFIG_FILE_SYSTEM_MKFS)
  target_sources_ifdef(CONFIG_FLASH app PRIVATE
    ../common/test_fs_mkfs.c
    src/test_fat_mkfs.c
  )
endif()
target_sources_ifdef(CONFIG_FILE_SYSTEM_GETATTR app PRIVATE
  src/test_fat_attr.c
)
target_sources_ifdef(CONFIG_FS_FATFS_REENTRANT app PRIVATE
  src/test_fat_file_reentrant.c
)
target_sources_ifdef(CONFIG_DT_HAS_ZEPHYR_FSTAB_FATFS_ENABLED app PRIVATE
  src/test_fat_fstab.c
)
