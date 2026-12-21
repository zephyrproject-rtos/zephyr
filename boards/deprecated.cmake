# SPDX-License-Identifier: Apache-2.0

# This file contains boards in Zephyr which have been replaced with a new board
# name.
# This allows the system to automatically change the board while at the same
# time prints a warning to the user, that the board name is deprecated.
#
# To add a board rename, add a line in following format:
# set(<old_board_name>_DEPRECATED <new_board_name>)
#
# When adding board aliases here, remember to add a mention in the corresponding GitHub issue
# tracking the removal of API/options
# https://docs.zephyrproject.org/latest/develop/api/api_lifecycle.html#deprecated,
# so these aliases are eventually removed

set(rak3112/esp32s3/procpu_DEPRECATED
    rak3212/esp32s3/procpu
)
set(rak3112/esp32s3/appcpu_DEPRECATED
    rak3212/esp32s3/appcpu
)
set(it515xx_evb_DEPRECATED
    it51xxx_evb/it51526aw
)
set(bl54l15u_dvk/nrf54l15/cpuapp_DEPRECATED
    bl54l15_dvk/nrf54l15/cpuapp
)
set(bl54l15u_dvk/nrf54l15/cpuflpr_DEPRECATED
    bl54l15_dvk/nrf54l15/cpuflpr
)
set(adafruit_feather_esp32/esp32/procpu_DEPRECATED
    adafruit_feather_esp32_v2/esp32/procpu
)
set(adafruit_feather_esp32/esp32/appcpu_DEPRECATED
    adafruit_feather_esp32_v2/esp32/appcpu
)
set(elemrv/elemrv_n_DEPRECATED
    elemrv_flask_n
)
set(rak3172/stm32wle5xx_DEPRECATED
    rak3272s/stm32wle5xx
)
set(rak3172_DEPRECATED
    rak3272s
)
set(adafruit_metro_rp2350/rp2350b/m33_DEPRECATED
    adafruit_metro_rp2350/rp2350b/m33_0
)
set(motion_2350_pro/rp2350a/m33_DEPRECATED
    motion_2350_pro/rp2350a/m33_0
)
set(motion_2350_pro/rp2350a/hazard3_DEPRECATED
    motion_2350_pro/rp2350a/hazard3_0
)
set(beetle_rp2350/rp2350a/m33_DEPRECATED
    beetle_rp2350/rp2350a/m33_0
)
set(beetle_rp2350/rp2350a/hazard3_DEPRECATED
    beetle_rp2350/rp2350a/hazard3_0
)
set(pico2_spe/rp2350a/m33_DEPRECATED
    pico2_spe/rp2350a/m33_0
)
set(pico_plus2/rp2350b/m33_DEPRECATED
    pico_plus2/rp2350b/m33_0
)
set(pico_plus2/rp2350b/hazard3_DEPRECATED
    pico_plus2/rp2350b/hazard3_0
)
set(rpi_pico2/rp2350a/m33_DEPRECATED
    rpi_pico2/rp2350a/m33_0
)
set(rpi_pico2/rp2350a/m33/w_DEPRECATED
    rpi_pico2/rp2350a/m33_0/w
)
set(rpi_pico2/rp2350a/m33/mcuboot_DEPRECATED
    rpi_pico2/rp2350a/m33_0/mcuboot
)
set(rpi_pico2/rp2350a/m33/w/mcuboot_DEPRECATED
    rpi_pico2/rp2350a/m33_0/w/mcuboot
)
set(rpi_pico2/rp2350a/hazard3_DEPRECATED
    rpi_pico2/rp2350a/hazard3_0
)
set(xiao_rp2350/rp2350a/m33_DEPRECATED
    xiao_rp2350/rp2350a/m33_0
)
set(xiao_rp2350/rp2350a/hazard3_DEPRECATED
    xiao_rp2350/rp2350a/hazard3_0
)
set(rp2350_zero/rp2350a/m33_DEPRECATED
    rp2350_zero/rp2350a/m33_0
)
set(rp2350_zero/rp2350a/hazard3_DEPRECATED
    rp2350_zero/rp2350a/hazard3_0
)
set(rp2350b_core/rp2350b/m33_DEPRECATED
    rp2350b_core/rp2350b/m33_0
)
set(rp2350b_core/rp2350b/hazard3_DEPRECATED
    rp2350b_core/rp2350b/hazard3_0
)
set(w5500_evb_pico2/rp2350a/m33_DEPRECATED
    w5500_evb_pico2/rp2350a/m33_0
)
set(w6100_evb_pico2/rp2350a/m33_DEPRECATED
    w6100_evb_pico2/rp2350a/m33_0
)
set(w6300_evb_pico2/rp2350a/m33_DEPRECATED
    w6300_evb_pico2/rp2350a/m33_0
)
set(stm32mp157c_dk2_DEPRECATED
    stm32mp157x_dk2/stm32mp157cxx
)
set(kit_psc3m6_evk_DEPRECATED
    kit_psc3m6_eval
)
set(kit_psc3m6_evk/psc3m6ges3ahq1_DEPRECATED
    kit_psc3m6_eval/psc3m6ges3ahq1
)
set(tang_mega_138k_pro_dock/ae350_DEPRECATED
    tang_mega_138k_pro_dock/ae350_a25
)
set(tang_mega_138k_pro_dock/ae350/demo_DEPRECATED
    tang_mega_138k_pro_dock/ae350_a25/demo
)
set(adp_xc7k/ae350_DEPRECATED
    adp_xc7k/ae350_a25
)
set(adp_xc7k/ae350/clic_DEPRECATED
    adp_xc7k/ae350_d23/clic
)
set(stm32h7_renode_reference_board_DEPRECATED
    stm32h7_renode_reference_platform
)
set(stm32h7_renode_reference_board/stm32h753xx_DEPRECATED
    stm32h7_renode_reference_platform/stm32h753xx
)
set(rak11720/apollo3_blue_DEPRECATED
    rak11722/apollo3_blue
)
set(rak11720_DEPRECATED
    rak11722
)
set(arduino_uno_q_DEPRECATED arduino_uno_q/stm32u585xx)
