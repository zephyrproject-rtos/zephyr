# SPDX-License-Identifier: Apache-2.0

# MCUboot-based image management; this subsystem also provides the bootutil
# library, which only exists when an MCUboot-based image manager is used.
add_subdirectory_ifdef(CONFIG_IMG_MANAGER boot)
add_subdirectory_ifdef(CONFIG_IMG_MANAGER img_util)

add_subdirectory_ifdef(CONFIG_NXP_SB nxp_sb)
