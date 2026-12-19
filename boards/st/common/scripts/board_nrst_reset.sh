#!/usr/bin/env bash
#
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0
#
# Reset the board through the ST-LINK NRST line. STM32_Programmer_CLI can
# report a connection error after the reset, so its exit status is ignored.

STM32_Programmer_CLI -c port=swd mode=UR reset=HWrst > /dev/null 2>&1

sleep 2
