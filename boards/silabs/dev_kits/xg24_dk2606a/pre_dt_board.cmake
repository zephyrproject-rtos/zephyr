# SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
# SPDX-License-Identifier: Apache-2.0

# SPI is implemented via EUSART, so the node name is not spi@...
list(APPEND EXTRA_DTC_FLAGS "-Wno-spi_bus_bridge")
