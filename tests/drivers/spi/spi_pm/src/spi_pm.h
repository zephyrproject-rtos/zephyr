/* SPDX-FileCopyrightText: Copyright 2026 NXP */
/* SPDX-License-Identifier: Apache-2.0 */

#ifndef TESTS_DRIVERS_SPI_SPI_PM_H_
#define TESTS_DRIVERS_SPI_SPI_PM_H_

#include <zephyr/drivers/spi.h>

#define SPI_PM_TARGET DT_ALIAS(spi_pm_target)
#define SPI_PM_OP     SPI_WORD_SET(8)
#define SPI_PM_LEN    (1 + DT_PROP_LEN(SPI_PM_TARGET, jedec_id))
#define SPI_PM_RDID   0x9f

extern const struct spi_dt_spec spi_pm_target;

void spi_pm_check_reply(const uint8_t *rx);
void spi_pm_check_transfer(const struct spi_dt_spec *target);

#endif
