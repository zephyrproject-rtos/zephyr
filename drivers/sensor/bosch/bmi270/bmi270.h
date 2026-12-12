/*
 * Copyright (c) 2021 Bosch Sensortec GmbH
 * Copyright (c) 2022 Nordic Semiconductor ASA
 * Copyright (c) 2026 Infineon Technologies AG,
 * or an affiliate of Infineon Technologies AG.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_BMI270_BMI270_H_
#define ZEPHYR_DRIVERS_SENSOR_BMI270_BMI270_H_

#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/types.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/mpsc_lockfree.h>

#define BMI270_WR_LEN                           32
#define BMI270_CONFIG_FILE_RETRIES              15
#define BMI270_CONFIG_FILE_POLL_PERIOD_US       10000
#define BMI270_INTER_WRITE_DELAY_US             1000

#if defined(CONFIG_BMI270_STREAM)
#include <zephyr/rtio/rtio.h>
#endif

int bmi270_adv_power_save_enable(const struct device *dev);
int bmi270_adv_power_save_disable(const struct device *dev);

#if defined(CONFIG_BMI270_STREAM)
void bmi270_stream_init(const struct device *dev);
void bmi270_stream_handle_fifo(const struct device *dev);
void bmi270_stream_submit_fifo_job(const struct device *dev);
void bmi270_submit_stream(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe);
#endif

#define BMI270_REG_CHIP_ID         0x00
#define BMI270_REG_ERROR           0x02
#define BMI270_REG_STATUS          0x03
#define BMI270_REG_AUX_X_LSB       0x04
#define BMI270_REG_ACC_X_LSB       0x0C
#define BMI270_REG_GYR_X_LSB       0x12
#define BMI270_REG_SENSORTIME_0    0x18
#define BMI270_REG_EVENT           0x1B
#define BMI270_REG_INT_STATUS_0    0x1C
#define BMI270_REG_INT_STATUS_1    0x1D
#define BMI270_REG_SC_OUT_0        0x1E
#define BMI270_REG_WR_GEST_ACT     0x20
#define BMI270_REG_INTERNAL_STATUS 0x21
#define BMI270_REG_TEMPERATURE_0   0x22
#define BMI270_REG_FIFO_LENGTH_0   0x24
#define BMI270_REG_FIFO_DATA       0x26
#define BMI270_REG_FEAT_PAGE       0x2F
#define BMI270_REG_FEATURES_0      0x30
#define BMI270_REG_ACC_CONF        0x40
#define BMI270_REG_ACC_RANGE       0x41
#define BMI270_REG_GYR_CONF        0x42
#define BMI270_REG_GYR_RANGE       0x43
#define BMI270_REG_AUX_CONF        0x44
#define BMI270_REG_FIFO_DOWNS      0x45
#define BMI270_REG_FIFO_WTM_0      0x46
#define BMI270_REG_FIFO_WTM_1      0x47
#define BMI270_REG_FIFO_CONFIG_0   0x48
#define BMI270_REG_FIFO_CONFIG_1   0x49
#define BMI270_REG_SATURATION      0x4A
#define BMI270_REG_AUX_DEV_ID      0x4B
#define BMI270_REG_AUX_IF_CONF     0x4C
#define BMI270_REG_AUX_RD_ADDR     0x4D
#define BMI270_REG_AUX_WR_ADDR     0x4E
#define BMI270_REG_AUX_WR_DATA     0x4F
#define BMI270_REG_ERR_REG_MSK     0x52
#define BMI270_REG_INT1_IO_CTRL    0x53
#define BMI270_REG_INT2_IO_CTRL    0x54
#define BMI270_REG_INT_LATCH       0x55
#define BMI270_REG_INT1_MAP_FEAT   0x56
#define BMI270_REG_INT2_MAP_FEAT   0x57
#define BMI270_REG_INT_MAP_DATA    0x58
#define BMI270_REG_INIT_CTRL       0x59
#define BMI270_REG_INIT_ADDR_0     0x5B
#define BMI270_REG_INIT_DATA       0x5E
#define BMI270_REG_INTERNAL_ERROR  0x5F
#define BMI270_REG_AUX_IF_TRIM     0x68
#define BMI270_REG_GYR_CRT_CONF    0x69
#define BMI270_REG_NVM_CONF        0x6A
#define BMI270_REG_IF_CONF         0x6B
#define BMI270_REG_DRV             0x6C
#define BMI270_REG_ACC_SELF_TEST   0x6D
#define BMI270_REG_GYR_SELF_TEST   0x6E
#define BMI270_REG_NV_CONF         0x70
#define BMI270_REG_OFFSET_0        0x71
#define BMI270_REG_PWR_CONF        0x7C
#define BMI270_REG_PWR_CTRL        0x7D
#define BMI270_REG_CMD             0x7E
#define BMI270_REG_MASK            GENMASK(6, 0)

#define BMI270_ANYMO_1_DURATION_POS	0
#define BMI270_ANYMO_1_DURATION_MASK	BIT_MASK(12)
#define BMI270_ANYMO_1_DURATION(n)	((n) << BMI270_ANYMO_1_DURATION_POS)
#define BMI270_ANYMO_1_SELECT_X		BIT(13)
#define BMI270_ANYMO_1_SELECT_Y		BIT(14)
#define BMI270_ANYMO_1_SELECT_Z		BIT(15)
#define BMI270_ANYMO_1_SELECT_XYZ	(BMI270_ANYMO_1_SELECT_X | \
					 BMI270_ANYMO_1_SELECT_Y | \
					 BMI270_ANYMO_1_SELECT_Z)
#define BMI270_ANYMO_2_THRESHOLD_POS	0
#define BMI270_ANYMO_2_THRESHOLD_MASK	BIT_MASK(11)
#define BMI270_ANYMO_2_THRESHOLD(n)	(((n) & BMI270_ANYMO_2_THRESHOLD_MASK) << \
					 BMI270_ANYMO_2_THRESHOLD_POS)
#define BMI270_ANYMO_2_THRESHOLD_LSB_PER_G 2048 /* 0.48828 mg/LSB, max 1 g */
#define BMI270_ANYMO_2_OUT_CONF_POS	11
#define BMI270_ANYMO_2_OUT_CONF_MASK	(BIT(11) | BIT(12) | BIT(13) | BIT(14))
#define BMI270_ANYMO_2_ENABLE		BIT(15)
#define BMI270_ANYMO_2_OUT_CONF_OFF	(0x00 << BMI270_ANYMO_2_OUT_CONF_POS)
#define BMI270_ANYMO_2_OUT_CONF_BIT_0	(0x01 << BMI270_ANYMO_2_OUT_CONF_POS)
#define BMI270_ANYMO_2_OUT_CONF_BIT_1	(0x02 << BMI270_ANYMO_2_OUT_CONF_POS)
#define BMI270_ANYMO_2_OUT_CONF_BIT_2	(0x03 << BMI270_ANYMO_2_OUT_CONF_POS)
#define BMI270_ANYMO_2_OUT_CONF_BIT_3	(0x04 << BMI270_ANYMO_2_OUT_CONF_POS)
#define BMI270_ANYMO_2_OUT_CONF_BIT_4	(0x05 << BMI270_ANYMO_2_OUT_CONF_POS)
#define BMI270_ANYMO_2_OUT_CONF_BIT_5	(0x06 << BMI270_ANYMO_2_OUT_CONF_POS)
#define BMI270_ANYMO_2_OUT_CONF_BIT_6	(0x07 << BMI270_ANYMO_2_OUT_CONF_POS)
#define BMI270_ANYMO_2_OUT_CONF_BIT_8	(0x08 << BMI270_ANYMO_2_OUT_CONF_POS)

#define BMI270_INT_IO_CTRL_LVL		BIT(1) /* Output level (0 = active low, 1 = active high) */
#define BMI270_INT_IO_CTRL_OD		BIT(2) /* Open-drain (0 = push-pull, 1 = open-drain)*/
#define BMI270_INT_IO_CTRL_OUTPUT_EN	BIT(3) /* Output enabled */
#define BMI270_INT_IO_CTRL_INPUT_EN	BIT(4) /* Input enabled */

#define BMI270_INT_LATCH_NONE      0x00
#define BMI270_INT_LATCH_PERMANENT 0x01

/* Applies to INT1_MAP_FEAT, INT2_MAP_FEAT, INT_STATUS_0 */
#define BMI270_INT_MAP_SIG_MOTION        BIT(0)
#define BMI270_INT_MAP_STEP_COUNTER      BIT(1)
#define BMI270_INT_MAP_ACTIVITY          BIT(2)
#define BMI270_INT_MAP_WRIST_WEAR_WAKEUP BIT(3)
#define BMI270_INT_MAP_WRIST_GESTURE     BIT(4)
#define BMI270_INT_MAP_NO_MOTION         BIT(5)
#define BMI270_INT_MAP_ANY_MOTION        BIT(6)

#define BMI270_INT_MAP_DATA_FFULL_INT1		BIT(0)
#define BMI270_INT_MAP_DATA_FWM_INT1		BIT(1)
#define BMI270_INT_MAP_DATA_DRDY_INT1		BIT(2)
#define BMI270_INT_MAP_DATA_ERR_INT1		BIT(3)
#define BMI270_INT_MAP_DATA_FFULL_INT2		BIT(4)
#define BMI270_INT_MAP_DATA_FWM_INT2		BIT(5)
#define BMI270_INT_MAP_DATA_DRDY_INT2		BIT(6)
#define BMI270_INT_MAP_DATA_ERR_INT2		BIT(7)

#define BMI270_INT_STATUS_ANY_MOTION		BIT(6)

/* INT_STATUS_1 */
#define BMI270_INT_STATUS_1_FFULL_INT    BIT(0)
#define BMI270_INT_STATUS_1_FWM_INT      BIT(1)
#define BMI270_INT_STATUS_1_ERR_INT      BIT(2)
#define BMI270_INT_STATUS_1_ACC_DRDY_INT BIT(7)
#define BMI270_INT_STATUS_1_GYR_DRDY_INT BIT(6)
#define BMI270_INT_STATUS_1_AUX_DRDY_INT BIT(5)

/* FIFO header mode (fh_mode<1:0>) - type of frame (regular or control)*/
#define BMI270_FIFO_HEADER_REGULAR 0x02
#define BMI270_FIFO_HEADER_CONTROL 0x01

/* FIFO header parameters (fh_parm<3:0>) - sensors in the payload or control opcode */
#define BMI270_FIFO_FHPARM_ACC BIT(0)
#define BMI270_FIFO_FHPARM_GYR BIT(1)
#define BMI270_FIFO_FHPARM_AUX BIT(2)

/* FIFO_LENGTH_0/1: 14 bit byte counter */
#define BMI270_FIFO_LENGTH_MSK 0x3FFF

/* Regular frame payload: acc only = 6 bytes, acc+gyr = 6 + 6 bytes */
#define BMI270_FIFO_FRAME_PAYLOAD_ACC_BYTES     6
#define BMI270_FIFO_FRAME_PAYLOAD_ACC_GYR_BYTES 12
#define BMI270_FIFO_HEADER_BYTES                1
#define BMI270_FIFO_FRAME_ACC_GYR_BYTES                                                            \
	(BMI270_FIFO_HEADER_BYTES + BMI270_FIFO_FRAME_PAYLOAD_ACC_GYR_BYTES)

/* Chunk size used when draining leftover FIFO bytes that exceed a stream block */
#define BMI270_FIFO_DRAIN_CHUNK_SIZE 64

/* FIFO_DOWNS (register 0x45) */
#define BMI270_FIFO_DOWNS_GYR_DOWNS_MSK     0x07
#define BMI270_FIFO_DOWNS_GYR_DOWNS_POS     0
#define BMI270_FIFO_DOWNS_GYR_FILT_DATA_MSK BIT(3)
#define BMI270_FIFO_DOWNS_ACC_DOWNS_MSK     0x70
#define BMI270_FIFO_DOWNS_ACC_DOWNS_POS     4
#define BMI270_FIFO_DOWNS_ACC_FILT_DATA_MSK BIT(7)

/* FIFO_CONFIG_0 (register 0x48) */
#define BMI270_FIFO_CONFIG_0_STOP_ON_FULL_MSK BIT(0)
#define BMI270_FIFO_CONFIG_0_FIFO_TIME_EN_MSK BIT(1)

/* FIFO_CONFIG_1 (register 0x49) */
#define BMI270_FIFO_CONFIG_1_FIFO_HEADER_EN_MSK BIT(4)
#define BMI270_FIFO_CONFIG_1_FIFO_AUX_EN_MSK    BIT(5)
#define BMI270_FIFO_CONFIG_1_FIFO_ACC_EN_MSK    BIT(6)
#define BMI270_FIFO_CONFIG_1_FIFO_GYR_EN_MSK    BIT(7)

#define BMI270_CHIP_ID 0x24

#define BMI270_CMD_G_TRIGGER  0x02
#define BMI270_CMD_USR_GAIN   0x03
#define BMI270_CMD_NVM_PROG   0xA0
#define BMI270_CMD_FIFO_FLUSH 0xB0
#define BMI270_CMD_SOFT_RESET 0xB6

#define BMI270_POWER_ON_TIME                500
#define BMI270_SOFT_RESET_TIME              2000
#define BMI270_ACC_SUS_TO_NOR_START_UP_TIME 2000
#define BMI270_GYR_SUS_TO_NOR_START_UP_TIME 45000
#define BMI270_GYR_FAST_START_UP_TIME       2000
#define BMI270_TRANSC_DELAY_SUSPEND         450
#define BMI270_TRANSC_DELAY_NORMAL          2

#define BMI270_PREPARE_CONFIG_LOAD  0x00
#define BMI270_COMPLETE_CONFIG_LOAD 0x01

#define BMI270_INST_MESSAGE_MSK        0x0F
#define BMI270_INST_MESSAGE_NOT_INIT   0x00
#define BMI270_INST_MESSAGE_INIT_OK    0x01
#define BMI270_INST_MESSAGE_INIT_ERR   0x02
#define BMI270_INST_MESSAGE_DRV_ERR    0x03
#define BMI270_INST_MESSAGE_SNS_STOP   0x04
#define BMI270_INST_MESSAGE_NVM_ERR    0x05
#define BMI270_INST_MESSAGE_STRTUP_ERR 0x06
#define BMI270_INST_MESSAGE_COMPAT_ERR 0x07

#define BMI270_INST_AXES_REMAP_ERROR 0x20
#define BMI270_INST_ODR_50HZ_ERROR   0x40

#define BMI270_PWR_CONF_ADV_PWR_SAVE_MSK 0x01
#define BMI270_PWR_CONF_ADV_PWR_SAVE_EN  0x01
#define BMI270_PWR_CONF_ADV_PWR_SAVE_DIS 0x00

#define BMI270_PWR_CONF_FIFO_SELF_WKUP_MSK 0x02
#define BMI270_PWR_CONF_FIFO_SELF_WKUP_POS 0x01
#define BMI270_PWR_CONF_FIFO_SELF_WKUP_EN  0x01
#define BMI270_PWR_CONF_FIFO_SELF_WKUP_DIS 0x00

#define BMI270_PWR_CONF_FUP_EN_MSK 0x04
#define BMI270_PWR_CONF_FUP_EN_POS 0x02
#define BMI270_PWR_CONF_FUP_EN     0x01
#define BMI270_PWR_CONF_FUP_DIS    0x00

#define BMI270_PWR_CTRL_MSK     0x0F
#define BMI270_PWR_CTRL_AUX_EN  0x01
#define BMI270_PWR_CTRL_GYR_EN  0x02
#define BMI270_PWR_CTRL_ACC_EN  0x04
#define BMI270_PWR_CTRL_TEMP_EN 0x08

#define BMI270_ACC_ODR_MSK      0x0F
#define BMI270_ACC_ODR_25D32_HZ 0x01
#define BMI270_ACC_ODR_25D16_HZ 0x02
#define BMI270_ACC_ODR_25D8_HZ  0x03
#define BMI270_ACC_ODR_25D4_HZ  0x04
#define BMI270_ACC_ODR_25D2_HZ  0x05
#define BMI270_ACC_ODR_25_HZ    0x06
#define BMI270_ACC_ODR_50_HZ    0x07
#define BMI270_ACC_ODR_100_HZ   0x08
#define BMI270_ACC_ODR_200_HZ   0x09
#define BMI270_ACC_ODR_400_HZ   0x0A
#define BMI270_ACC_ODR_800_HZ   0x0B
#define BMI270_ACC_ODR_1600_HZ  0x0C

#define BMI270_ACC_BWP_MSK        0x30
#define BMI270_ACC_BWP_POS        4
#define BMI270_ACC_BWP_OSR4_AVG1  0x00
#define BMI270_ACC_BWP_OSR2_AVG2  0x01
#define BMI270_ACC_BWP_NORM_AVG4  0x02
#define BMI270_ACC_BWP_CIC_AVG8   0x03
#define BMI270_ACC_BWP_RES_AVG16  0x04
#define BMI270_ACC_BWP_RES_AVG32  0x05
#define BMI270_ACC_BWP_RES_AVG64  0x06
#define BMI270_ACC_BWP_RES_AVG128 0x07

#define BMI270_ACC_FILT_MSK      0x80
#define BMI270_ACC_FILT_POS      7
#define BMI270_ACC_FILT_PWR_OPT  0x00
#define BMI270_ACC_FILT_PERF_OPT 0x01

#define BMI270_ACC_RANGE_MSK 0x03
#define BMI270_ACC_RANGE_2G  0x00
#define BMI270_ACC_RANGE_4G  0x01
#define BMI270_ACC_RANGE_8G  0x02
#define BMI270_ACC_RANGE_16G 0x03

#define BMI270_GYR_ODR_MSK     0x0F
#define BMI270_GYR_ODR_25_HZ   0x06
#define BMI270_GYR_ODR_50_HZ   0x07
#define BMI270_GYR_ODR_100_HZ  0x08
#define BMI270_GYR_ODR_200_HZ  0x09
#define BMI270_GYR_ODR_400_HZ  0x0A
#define BMI270_GYR_ODR_800_HZ  0x0B
#define BMI270_GYR_ODR_1600_HZ 0x0C
#define BMI270_GYR_ODR_3200_HZ 0x0D

#define BMI270_GYR_BWP_MSK  0x30
#define BMI270_GYR_BWP_POS  4
#define BMI270_GYR_BWP_OSR4 0x00
#define BMI270_GYR_BWP_OSR2 0x01
#define BMI270_GYR_BWP_NORM 0x02

#define BMI270_GYR_FILT_NOISE_MSK      0x40
#define BMI270_GYR_FILT_NOISE_POS      6
#define BMI270_GYR_FILT_NOISE_PWR      0x00
#define BMI270_GYR_FILT_NOISE_PERF     0x01

#define BMI270_GYR_FILT_MSK      0x80
#define BMI270_GYR_FILT_POS      7
#define BMI270_GYR_FILT_PWR_OPT  0x00
#define BMI270_GYR_FILT_PERF_OPT 0x01

#define BMI270_GYR_RANGE_MSK     0x07
#define BMI270_GYR_RANGE_2000DPS 0x00
#define BMI270_GYR_RANGE_1000DPS 0x01
#define BMI270_GYR_RANGE_500DPS  0x02
#define BMI270_GYR_RANGE_250DPS  0x03
#define BMI270_GYR_RANGE_125DPS  0x04

#define BMI270_GYR_OIS_RANGE_MSK     0x80
#define BMI270_GYR_OIS_RANGE_POS     3
#define BMI270_GYR_OIS_RANGE_250DPS  0x00
#define BMI270_GYR_OIS_RANGE_2000DPS 0x01

#define BMI270_SET_BITS(reg_data, bitname, data)		  \
	((reg_data & ~(bitname##_MSK)) | ((data << bitname##_POS) \
					  & bitname##_MSK))
#define BMI270_SET_BITS_POS_0(reg_data, bitname, data) \
	((reg_data & ~(bitname##_MSK)) | (data & bitname##_MSK))

/* Temperature Sensor Constants */
#define BMI270_TEMP_INVALID        0x8000
#define BMI270_TEMP_CENTER_OFFSET  23000000LL
#define BMI270_TEMP_LSB_PER_DEG    512LL

struct bmi270_data {
	int16_t ax, ay, az, gx, gy, gz, temp;
	uint8_t acc_range, acc_odr, gyr_odr;
	uint16_t gyr_range;

#if CONFIG_BMI270_TRIGGER
	const struct device *dev;
	struct k_mutex trigger_mutex;
	sensor_trigger_handler_t motion_handler;
	const struct sensor_trigger *motion_trigger;
	sensor_trigger_handler_t drdy_handler;
	const struct sensor_trigger *drdy_trigger;
	struct gpio_callback int1_cb;
	struct gpio_callback int2_cb;
	atomic_t int_flags;
	uint16_t anymo_1;
	uint16_t anymo_2;

#if CONFIG_BMI270_TRIGGER_OWN_THREAD
	struct k_sem trig_sem;

	K_KERNEL_STACK_MEMBER(thread_stack, CONFIG_BMI270_THREAD_STACK_SIZE);
	struct k_thread thread;

#elif CONFIG_BMI270_TRIGGER_GLOBAL_THREAD
	struct k_work trig_work;
#endif
#endif /* CONFIG_BMI270_TRIGGER */

#if defined(CONFIG_BMI270_STREAM)
	struct rtio *rtio_ctx;
	struct rtio_iodev *iodev;
	struct rtio_iodev_sqe *streaming_sqe;
	uint16_t fifo_watermark_bytes;
	uint16_t fifo_len;
	uint16_t fifo_drain_len;
	uint8_t int_status_1;
	uint8_t fifo_status[2];
	uint8_t *fifo_data_buf;
	uint8_t fifo_discard_buf[BMI270_FIFO_DRAIN_CHUNK_SIZE];
	uint8_t spi_dummy_byte;
	uint64_t timestamp;
	struct mpsc fifo_jobs;
	struct mpsc_node fifo_job;
	struct k_work fifo_job_work;
	struct k_spinlock fifo_job_lock;
	uint16_t fifo_job_pending;
	uint8_t fifo_job_phase;
	bool fifo_job_queued;
	bool fifo_job_processing;
	bool fifo_configured;
	/* Stream that last armed the FIFO, and the sensor config its FIFO setup assumed. */
	struct rtio_iodev_sqe *last_stream_sqe;
	uint32_t fifo_cfg_sig;
	/* A new stream that waits for the FIFO job of the previous one to finish. */
	struct k_work_delayable stream_retry_work;
	struct rtio_iodev_sqe *stream_retry_sqe;
	uint8_t stream_retry_count;
#endif /* CONFIG_BMI270_STREAM */
};

struct bmi270_feature_reg {
	/* Which feature page the register resides in */
	uint8_t page;
	uint8_t addr;
};

struct bmi270_feature_config {
	const char *name;
	const uint8_t *config_file;
	size_t config_file_len;
	struct bmi270_feature_reg *anymo_1;
	struct bmi270_feature_reg *anymo_2;
};

union bmi270_bus {
#if CONFIG_BMI270_BUS_SPI
	struct spi_dt_spec spi;
#endif
#if CONFIG_BMI270_BUS_I2C
	struct i2c_dt_spec i2c;
#endif
};

typedef int (*bmi270_bus_check_fn)(const union bmi270_bus *bus);
typedef int (*bmi270_bus_init_fn)(const union bmi270_bus *bus);
typedef int (*bmi270_reg_read_fn)(const union bmi270_bus *bus,
				  uint8_t start,
				  uint8_t *data,
				  uint16_t len);
typedef int (*bmi270_reg_write_fn)(const union bmi270_bus *bus,
				   uint8_t start,
				   const uint8_t *data,
				   uint16_t len);

struct bmi270_bus_io {
	bmi270_bus_check_fn check;
	bmi270_reg_read_fn read;
	bmi270_reg_write_fn write;
	bmi270_bus_init_fn init;
};

struct bmi270_config {
	union bmi270_bus bus;
	const struct bmi270_bus_io *bus_io;
	const struct bmi270_feature_config *feature;
#if CONFIG_BMI270_TRIGGER
	struct gpio_dt_spec int1;
	struct gpio_dt_spec int2;
#endif
};

#if CONFIG_BMI270_BUS_SPI
#define BMI270_SPI_OPERATION (SPI_WORD_SET(8) | SPI_TRANSFER_MSB)
#define BMI270_SPI_ACC_DELAY_US 2
extern const struct bmi270_bus_io bmi270_bus_io_spi;
#endif

#if CONFIG_BMI270_BUS_I2C
extern const struct bmi270_bus_io bmi270_bus_io_i2c;
#endif

#if defined(CONFIG_BMI270_STREAM)
int bmi270_prep_reg_read_async(const struct device *dev, uint8_t reg, uint8_t *buf, size_t len,
			       uint8_t flags);
int bmi270_prep_reg_write_async(const struct device *dev, uint8_t reg, const uint8_t *buf,
				size_t len, uint8_t flags);
#if defined(CONFIG_BMI270_BUS_SPI)
int bmi270_spi_prep_reg_read_async(const struct device *dev, uint8_t reg, uint8_t *buf,
				   size_t len, uint8_t flags);
int bmi270_spi_prep_reg_write_async(const struct device *dev, uint8_t reg, const uint8_t *buf,
				    size_t len, uint8_t flags);
#endif
#if defined(CONFIG_BMI270_BUS_I2C)
int bmi270_i2c_prep_reg_read_async(const struct device *dev, uint8_t reg, uint8_t *buf,
				   size_t len, uint8_t flags);
int bmi270_i2c_prep_reg_write_async(const struct device *dev, uint8_t reg, const uint8_t *buf,
				    size_t len, uint8_t flags);
#endif
#endif

int bmi270_reg_read(const struct device *dev, uint8_t reg, uint8_t *data, uint16_t length);

int bmi270_reg_write(const struct device *dev, uint8_t reg,
		     const uint8_t *data, uint16_t length);

int bmi270_reg_write_with_delay(const struct device *dev,
				uint8_t reg,
				const uint8_t *data,
				uint16_t length,
				uint32_t delay_us);

int bmi270_feature_reg_write(const struct device *dev, const struct bmi270_feature_reg *reg,
			     uint16_t value);

#ifdef CONFIG_BMI270_TRIGGER
int bmi270_trigger_set(const struct device *dev,
		       const struct sensor_trigger *trig,
		       sensor_trigger_handler_t handler);

int bmi270_init_interrupts(const struct device *dev);
#endif

#endif /* ZEPHYR_DRIVERS_SENSOR_BMI270_BMI270_H_ */
