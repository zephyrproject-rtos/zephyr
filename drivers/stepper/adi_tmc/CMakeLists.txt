# SPDX-FileCopyrightText: Copyright (c) 2024 Carl Zeiss Meditec AG
# SPDX-License-Identifier: Apache-2.0

add_subdirectory_ifdef(CONFIG_STEPPER_ADI_TMC2209 tmc22xx)
add_subdirectory_ifdef(CONFIG_STEPPER_ADI_TMC2300 tmc2300)
add_subdirectory_ifdef(CONFIG_STEPPER_ADI_TMC50XX tmc50xx)
add_subdirectory_ifdef(CONFIG_STEPPER_ADI_TMC51XX tmc51xx)
add_subdirectory_ifdef(CONFIG_STEPPER_ADI_TMC522X tmc522x)
add_subdirectory_ifdef(CONFIG_STEPPER_ADI_TMC5241 tmc5241)
add_subdirectory_ifdef(CONFIG_STEPPER_ADI_TMC5262 tmc5262)
add_subdirectory_ifdef(CONFIG_STEPPER_ADI_TMCM3216 tmcm3216)

add_subdirectory(bus)
add_subdirectory(common)
