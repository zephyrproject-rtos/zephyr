/*
 * Copyright (c) 2024 Charles Dias <charlesdias.cd@outlook.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT st_stm32_dcmi

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/video.h>
#include <zephyr/drivers/video/stm32_dcmi.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/dma/dma_stm32.h>
#include <zephyr/video/video.h>

#include <stm32_ll_dma.h>

#include "video_common.h"

LOG_MODULE_REGISTER(video_stm32_dcmi, CONFIG_VIDEO_LOG_LEVEL);

typedef void (*irq_config_func_t)(const struct device *dev);

struct stream {
	DMA_TypeDef *reg;
	const struct device *dma_dev;
	uint32_t channel;
	struct dma_config cfg;
	struct dma_block_config blk_cfg;
};

struct video_stm32_dcmi_ctrls {
	struct video_ctrl snapshot;
};

struct video_stm32_dcmi_data {
	const struct device *dev;
	DCMI_HandleTypeDef hdcmi;
	struct video_format fmt;
	struct video_stm32_dcmi_ctrls ctrls;
	int capture_rate;
	struct k_fifo fifo_in;
	struct k_fifo fifo_out;
	struct video_buffer *vbuf;
	struct stream dma;
	uint32_t snapshot_start_time;
};

struct video_stm32_dcmi_config {
	struct stm32_pclken pclken;
	irq_config_func_t irq_config;
	const struct pinctrl_dev_config *pctrl;
	const struct device *sensor_dev;
	bool snapshot_mode;
	int snapshot_timeout;
};

static void stm32_dcmi_process_dma_error(DCMI_HandleTypeDef *hdcmi)
{
	struct video_stm32_dcmi_data *dev_data =
		CONTAINER_OF(hdcmi, struct video_stm32_dcmi_data, hdcmi);

	LOG_DBG("Restart DMA after Error!");

	/* Lets try to recover by stopping and restart */
	if (HAL_DCMI_Stop(&dev_data->hdcmi) != HAL_OK) {
		LOG_DBG("HAL_DCMI_Stop FAILED!");
	}

	if (HAL_DCMI_Start_DMA(&dev_data->hdcmi,
			       dev_data->ctrls.snapshot.val ?
					DCMI_MODE_SNAPSHOT : DCMI_MODE_CONTINUOUS,
			       (uint32_t)dev_data->vbuf->buffer,
			       dev_data->vbuf->bytesused / 4) != HAL_OK) {
		LOG_WRN("HAL_DCMI_Start_DMA FAILED!");
		return;
	}
}

void HAL_DCMI_ErrorCallback(DCMI_HandleTypeDef *hdcmi)
{
	stm32_dcmi_process_dma_error(hdcmi);
}

void HAL_DCMI_FrameEventCallback(DCMI_HandleTypeDef *hdcmi)
{
	struct video_stm32_dcmi_data *dev_data =
			CONTAINER_OF(hdcmi, struct video_stm32_dcmi_data, hdcmi);
	struct video_buffer *vbuf;
	HAL_StatusTypeDef __maybe_unused hal_ret;

	if (dev_data->ctrls.snapshot.val) {
		/* we remove the buffer from the camera and add it to fifo_out */
		vbuf = dev_data->vbuf;
		dev_data->vbuf = NULL;
		vbuf->timestamp = k_uptime_get_32();
		k_fifo_put(&dev_data->fifo_out, vbuf);
		return;
	}

	/* Not in snapshot_mode */
	hal_ret = HAL_DCMI_Suspend(hdcmi);
	__ASSERT_NO_MSG(hal_ret == HAL_OK);

	vbuf = k_fifo_get(&dev_data->fifo_in, K_NO_WAIT);

	if (vbuf == NULL) {
		LOG_DBG("Failed to get buffer from fifo");
		goto resume;
	}

	vbuf->timestamp = k_uptime_get_32();
	memcpy(vbuf->buffer, dev_data->vbuf->buffer, vbuf->bytesused);

	k_fifo_put(&dev_data->fifo_out, vbuf);

resume:
	hal_ret = HAL_DCMI_Resume(hdcmi);
	__ASSERT_NO_MSG(hal_ret == HAL_OK);
}

static void stm32_dcmi_isr(const struct device *dev)
{
	struct video_stm32_dcmi_data *data = dev->data;

	HAL_DCMI_IRQHandler(&data->hdcmi);
}

static void dcmi_dma_callback(const struct device *dev, void *arg, uint32_t channel, int status)
{
	DMA_HandleTypeDef *hdma = arg;

	ARG_UNUSED(dev);
	ARG_UNUSED(channel);
	ARG_UNUSED(status);

	HAL_DMA_IRQHandler(hdma);
}

static int stm32_dma_init(const struct device *dev)
{
	struct video_stm32_dcmi_data *data = dev->data;
	struct stream *dma = &data->dma;
	int ret;

	/* Check if the DMA device is ready */
	if (!device_is_ready(dma->dma_dev)) {
		LOG_ERR("%s DMA device not ready", dma->dma_dev->name);
		return -ENODEV;
	}

	/*
	 * DMA configuration
	 * Due to use of DMA HAL API in current driver,
	 * both HAL and Zephyr DMA drivers should be configured.
	 * The required configuration for Zephyr DMA driver should only provide
	 * the minimum information to inform the DMA slot will be in used and
	 * how to route callbacks.
	 */
	struct dma_config *dma_cfg = &dma->cfg;
	static DMA_HandleTypeDef hdma;

	/* Proceed to the minimum Zephyr DMA driver init */
	dma_cfg->user_data = &hdma;
#if !DT_HAS_COMPAT_STATUS_OKAY(st_stm32u5_dma)
	dma_cfg->cyclic = 1;
#endif
	/* HACK: This field is used to inform driver that it is overridden */
	dma_cfg->linked_channel = STM32_DMA_HAL_OVERRIDE;
	ret = dma_config(dma->dma_dev, dma->channel, dma_cfg);
	if (ret != 0) {
		LOG_ERR("Failed to configure DMA channel %d", dma->channel);
		return ret;
	}

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32_dma_v1)
	/* Only the v1 nodes carry the features cell holding the FIFO threshold. */
	dma->blk_cfg.fifo_mode_control =
		STM32_DMA_FEATURES_FIFO_THRESHOLD(DT_INST_DMAS_CELL_BY_IDX(0, 0, features));
	dma_cfg->head_block = &dma->blk_cfg;
#endif

	ret = dma_stm32_zcfg_to_halcfg(dma->dma_dev, dma_cfg, &hdma.Init,
				       DMA_ADDR_ADJ_NO_CHANGE, DMA_ADDR_ADJ_INCREMENT);
	if (ret < 0) {
		return ret;
	}

	hdma.Instance = STM32_DMA_GET_INSTANCE(dma->reg, dma->channel);

	/* Initialize DMA HAL */
	__HAL_LINKDMA(&data->hdcmi, DMA_Handle, hdma);

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32u5_dma)
	/*
	 * The GPDMA has no circular mode outside of linked-list: use a single node queue looping
	 * on itself. HAL_DCMI_Start_DMA() fills in the node addresses and block size.
	 */
	static DMA_NodeTypeDef node;
	static DMA_QListTypeDef queue;
	DMA_NodeConfTypeDef node_cfg = {0};

	node_cfg.NodeType = DMA_GPDMA_LINEAR_NODE;
	node_cfg.Init = hdma.Init;
	node_cfg.Init.TransferAllocatedPort = DMA_SRC_ALLOCATED_PORT0 | DMA_DEST_ALLOCATED_PORT1;
	node_cfg.Init.TransferEventMode = DMA_TCEM_BLOCK_TRANSFER;
	node_cfg.TriggerConfig.TriggerPolarity = DMA_TRIG_POLARITY_MASKED;
	node_cfg.DataHandlingConfig.DataExchange = DMA_EXCHANGE_NONE;
	node_cfg.DataHandlingConfig.DataAlignment = DMA_DATA_RIGHTALIGN_ZEROPADDED;

	hdma.InitLinkedList.Priority = hdma.Init.Priority;
	hdma.InitLinkedList.LinkStepMode = DMA_LSM_FULL_EXECUTION;
	hdma.InitLinkedList.LinkAllocatedPort = DMA_LINK_ALLOCATED_PORT0;
	hdma.InitLinkedList.TransferEventMode = DMA_TCEM_LAST_LL_ITEM_TRANSFER;
	hdma.InitLinkedList.LinkedListMode = DMA_LINKEDLIST_CIRCULAR;

	if ((HAL_DMAEx_List_BuildNode(&node_cfg, &node) != HAL_OK) ||
	    (HAL_DMAEx_List_InsertNode_Tail(&queue, &node) != HAL_OK) ||
	    (HAL_DMAEx_List_SetCircularMode(&queue) != HAL_OK) ||
	    (HAL_DMAEx_List_Init(&hdma) != HAL_OK) ||
	    (HAL_DMAEx_List_LinkQ(&hdma, &queue) != HAL_OK)) {
		LOG_ERR("DCMI DMA linked-list init failed");
		return -EIO;
	}
#else
	if (HAL_DMA_Init(&hdma) != HAL_OK) {
		LOG_ERR("DCMI DMA Init failed");
		return -EIO;
	}
#endif

	return 0;
}

static int stm32_dcmi_enable_clock(const struct device *dev)
{
	const struct video_stm32_dcmi_config *config = dev->config;
	const struct device *dcmi_clock = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);

	/* Turn on DCMI peripheral clock */
	return clock_control_on(dcmi_clock, (clock_control_subsys_t)&config->pclken);
}

static int video_stm32_dcmi_set_fmt(const struct device *dev, struct video_format *fmt)
{
	const struct video_stm32_dcmi_config *config = dev->config;
	struct video_stm32_dcmi_data *data = dev->data;
	int ret;

	ret = video_set_format(config->sensor_dev, fmt);
	if (ret < 0) {
		return ret;
	}

	ret = video_estimate_fmt_size(fmt);
	if (ret < 0) {
		return ret;
	}

	data->fmt = *fmt;

	return 0;
}

static int video_stm32_dcmi_get_fmt(const struct device *dev, struct video_format *fmt)
{
	struct video_stm32_dcmi_data *data = dev->data;
	const struct video_stm32_dcmi_config *config = dev->config;
	int ret;

	/* Align DCMI format with the one provided by the sensor */
	ret = video_get_format(config->sensor_dev, fmt);
	if (ret < 0) {
		return ret;
	}

	ret = video_estimate_fmt_size(fmt);
	if (ret < 0) {
		return ret;
	}

	data->fmt = *fmt;

	return 0;
}

#define STM32_DCMI_GET_CAPTURE_RATE(capture_rate)					\
	((capture_rate) == 1 ? DCMI_CR_ALL_FRAME :					\
	(capture_rate) == 2 ? DCMI_CR_ALTERNATE_2_FRAME :				\
	(capture_rate) == 4 ? DCMI_CR_ALTERNATE_4_FRAME :				\
	DCMI_CR_ALL_FRAME)

static int video_stm32_dcmi_set_stream(const struct device *dev, bool enable,
				       enum video_buf_type type)
{
	struct video_stm32_dcmi_data *data = dev->data;
	const struct video_stm32_dcmi_config *config = dev->config;
	HAL_StatusTypeDef hal_ret;
	int err;

	if (!enable) {
		hal_ret = HAL_DCMI_Stop(&data->hdcmi);
		if (hal_ret != HAL_OK) {
			LOG_DBG("Failed to stop DCMI");
		}

		err = video_stream_stop(config->sensor_dev, type);
		if (err < 0) {
			return err;
		}

		/* Release the video buffer allocated when start streaming */
		if (data->vbuf) {
			k_fifo_put(&data->fifo_in, data->vbuf);
			data->vbuf = NULL;
		}

		return 0;
	}

	if (!data->ctrls.snapshot.val) {
		data->vbuf = k_fifo_get(&data->fifo_in, K_NO_WAIT);

		if (data->vbuf == NULL) {
			LOG_ERR("No buffers");
			return -ENOMEM;
		}
	}

	/* Set the frame control */
	data->hdcmi.Instance->CR &= ~(DCMI_CR_FCRC_0 | DCMI_CR_FCRC_1);
	data->hdcmi.Instance->CR |= STM32_DCMI_GET_CAPTURE_RATE(data->capture_rate);

	/* don't start the DCMI DMA if we are in Snapshot mode */
	if (!data->ctrls.snapshot.val) {
		hal_ret = HAL_DCMI_Start_DMA(&data->hdcmi, DCMI_MODE_CONTINUOUS,
					     (uint32_t)data->vbuf->buffer,
					     data->vbuf->bytesused / 4);
		if (hal_ret != HAL_OK) {
			LOG_ERR("Failed to start DCMI DMA");
			return -EIO;
		}
	}

	return video_stream_start(config->sensor_dev, type);
}

static int video_stm32_dcmi_enqueue(const struct device *dev, struct video_buffer *vbuf)
{
	struct video_stm32_dcmi_data *data = dev->data;
	const uint32_t buffer_size = data->fmt.pitch * data->fmt.height;

	if (buffer_size > vbuf->size) {
		return -EINVAL;
	}

	vbuf->bytesused = buffer_size;
	vbuf->line_offset = 0;

	k_fifo_put(&data->fifo_in, vbuf);

	return 0;
}

static int video_stm32_dcmi_snapshot(const struct device *dev, struct video_buffer **vbuf,
				     k_timeout_t timeout)
{
	struct video_stm32_dcmi_data *data = dev->data;
	const struct video_stm32_dcmi_config *config = dev->config;
	HAL_StatusTypeDef hal_ret;

	LOG_DBG("dequeue snapshot: %p %llu", data->vbuf, timeout.ticks);

	/* See if we were already called and have an active buffer */
	if (data->vbuf == NULL) {
		/* check first to see if we already have a buffer returned */
		*vbuf = k_fifo_get(&data->fifo_out, K_NO_WAIT);
		if (*vbuf != NULL) {
			if (HAL_DCMI_Stop(&data->hdcmi) != HAL_OK) {
				LOG_DBG("HAL_DCMI_Stop FAILED!");
			}

			/* return the retrieved buffer */
			return 0;
		}
		data->vbuf = k_fifo_get(&data->fifo_in, K_NO_WAIT);
		if (data->vbuf == NULL) {
			LOG_WRN("Snapshot: No Buffers available!");
			return -ENOMEM;
		}

		hal_ret = HAL_DCMI_Start_DMA(&data->hdcmi, DCMI_MODE_SNAPSHOT,
				       (uint32_t)data->vbuf->buffer,
				       data->vbuf->bytesused / 4);
		if (hal_ret != HAL_OK) {
			LOG_WRN("Snapshot: HAL_DCMI_Start_DMA FAILED!");
			return -EIO;
		}

		/* remember when we started this request */
		data->snapshot_start_time = k_uptime_get_32();
	}

	*vbuf = k_fifo_get(&data->fifo_out, timeout);
	if (*vbuf == NULL) {
		uint32_t time_since_start_time =
			(uint32_t)(k_uptime_get_32() - data->snapshot_start_time);

		if (time_since_start_time > config->snapshot_timeout) {
			LOG_WRN("Snapshot: Timed out!");
			if (HAL_DCMI_Stop(&data->hdcmi) != HAL_OK) {
				LOG_DBG("HAL_DCMI_Stop FAILED!");
			}

			/* verify it did not come in during this processing */
			*vbuf = k_fifo_get(&data->fifo_out, K_NO_WAIT);
			if (*vbuf != NULL) {
				return 0;
			}

			if (data->vbuf != NULL) {
				k_fifo_put(&data->fifo_in, data->vbuf);
				data->vbuf = NULL;
			}
		}

		return -ETIMEDOUT;
	}

	if (HAL_DCMI_Stop(&data->hdcmi) != HAL_OK) {
		LOG_DBG("HAL_DCMI_Stop FAILED!");
	}

	return 0;
}

static int video_stm32_dcmi_dequeue(const struct device *dev, struct video_buffer **vbuf,
				    k_timeout_t timeout)
{
	struct video_stm32_dcmi_data *data = dev->data;

	if (data->ctrls.snapshot.val) {
		return video_stm32_dcmi_snapshot(dev, vbuf, timeout);
	}

	*vbuf = k_fifo_get(&data->fifo_out, timeout);

	return (*vbuf == NULL) ? -EAGAIN : 0;
}

static int video_stm32_dcmi_get_caps(const struct device *dev, struct video_caps *caps)
{
	const struct video_stm32_dcmi_config *config = dev->config;

	/* 2 buffers are needed for DCMI_MODE_CONTINUOUS, one 1 for DCMI_MODE_SNAPSHOT */
	caps->min_vbuf_count = 1;

	/* Forward the message to the sensor device */
	return video_get_caps(config->sensor_dev, caps);
}

#define STM32_DCMI_MAX_FRAME_DROP    4
/* Capture rates the DCMI frame control supports: every frame, every 2nd, every 4th */
#define STM32_DCMI_NUM_CAPTURE_RATES 3

static int video_stm32_dcmi_enum_frmival(const struct device *dev, struct video_frmival_enum *fie)
{
	const struct video_stm32_dcmi_config *config = dev->config;
	uint32_t capture_rate = BIT(fie->index % STM32_DCMI_NUM_CAPTURE_RATES);
	struct video_frmival_enum sensor_fie = {
		.index = fie->index / STM32_DCMI_NUM_CAPTURE_RATES,
		.format = fie->format,
	};
	int ret;

	/*
	 * Report each sensor interval once per capture rate: dropping every 2nd or 4th
	 * frame multiplies the interval and its step, which one stepwise range with the
	 * sensor step cannot express.
	 */
	ret = video_enum_frmival(config->sensor_dev, &sensor_fie);
	if (ret < 0) {
		return ret;
	}

	fie->type = sensor_fie.type;
	if (sensor_fie.type == VIDEO_FRMIVAL_TYPE_DISCRETE) {
		fie->discrete = sensor_fie.discrete;
		fie->discrete.numerator *= capture_rate;
	} else {
		fie->stepwise = sensor_fie.stepwise;
		fie->stepwise.min.numerator *= capture_rate;
		fie->stepwise.max.numerator *= capture_rate;
		fie->stepwise.step.numerator *= capture_rate;
	}

	return 0;
}

static int video_stm32_dcmi_set_frmival(const struct device *dev, struct video_frmival *frmival)
{
	const struct video_stm32_dcmi_config *config = dev->config;
	struct video_stm32_dcmi_data *data = dev->data;
	struct video_frmival_enum fie = {
		.format = &data->fmt,
	};
	struct video_frmival best_sensor_frmival;
	uint32_t best_diff_us = INT32_MAX;
	uint32_t diff_us = 0, a, b;
	int best_capture_rate = 1;
	int ret;

	a = video_frmival_nsec(frmival) / USEC_PER_MSEC;

	/*
	 * Try to figure out a frameinterval setting allow to reach as close as
	 * possible to the request. At first without relying on DCMI frame control,
	 * then enabling it
	 */
	for (int capture_rate = 1; capture_rate <= STM32_DCMI_MAX_FRAME_DROP; capture_rate *= 2) {
		/*
		 * Take into consideration the drop done by the DCMI hence multiply
		 * denominator by the rate introduced by the DCMI
		 */
		fie.discrete.numerator = frmival->numerator;
		fie.discrete.denominator = frmival->denominator * capture_rate;

		ret = video_closest_frmival(config->sensor_dev, &fie);
		if (ret < 0) {
			return ret;
		}
		b = video_frmival_nsec(&fie.discrete) * capture_rate / USEC_PER_MSEC;
		diff_us = a > b ? a - b : b - a;
		if (diff_us < best_diff_us) {
			best_diff_us = diff_us;
			best_sensor_frmival = fie.discrete;
			best_capture_rate = capture_rate;
		}
		if (diff_us == 0) {
			break;
		}
	}

	/*
	 * Give back the achieved frame interval achieved, ensuring to take into
	 * consideration the DCMI frame control
	 */
	frmival->numerator = best_sensor_frmival.numerator * best_capture_rate;
	frmival->denominator = best_sensor_frmival.denominator;

	data->capture_rate = best_capture_rate;

	return video_set_frmival(config->sensor_dev, &best_sensor_frmival);
}

static int video_stm32_dcmi_get_frmival(const struct device *dev, struct video_frmival *frmival)
{
	const struct video_stm32_dcmi_config *config = dev->config;
	struct video_stm32_dcmi_data *data = dev->data;
	int ret;

	ret = video_get_frmival(config->sensor_dev, frmival);
	if (ret < 0) {
		return ret;
	}

	frmival->numerator *= data->capture_rate;

	return 0;
}

static int video_stm32_dcmi_set_selection(const struct device *dev, struct video_selection *sel)
{
	const struct video_stm32_dcmi_config *config = dev->config;

	return video_set_selection(config->sensor_dev, sel);
}

static int video_stm32_dcmi_get_selection(const struct device *dev, struct video_selection *sel)
{
	const struct video_stm32_dcmi_config *config = dev->config;

	return video_get_selection(config->sensor_dev, sel);
}

static DEVICE_API(video, video_stm32_dcmi_driver_api) = {
	.set_format = video_stm32_dcmi_set_fmt,
	.get_format = video_stm32_dcmi_get_fmt,
	.set_stream = video_stm32_dcmi_set_stream,
	.enqueue = video_stm32_dcmi_enqueue,
	.dequeue = video_stm32_dcmi_dequeue,
	.get_caps = video_stm32_dcmi_get_caps,
	.enum_frmival = video_stm32_dcmi_enum_frmival,
	.set_frmival = video_stm32_dcmi_set_frmival,
	.get_frmival = video_stm32_dcmi_get_frmival,
	.set_selection = video_stm32_dcmi_set_selection,
	.get_selection = video_stm32_dcmi_get_selection,
};

static int video_stm32_dcmi_init_controls(const struct device *dev)
{
	struct video_stm32_dcmi_data *data = dev->data;
	const struct video_stm32_dcmi_config *config = dev->config;

	data->ctrls.snapshot.range.def = config->snapshot_mode;

	return video_register_ctrl(&data->ctrls.snapshot, dev);
}

static void video_stm32_dcmi_irq_config_func(const struct device *dev)
{
	IRQ_CONNECT(DT_INST_IRQN(0), DT_INST_IRQ(0, priority),
		stm32_dcmi_isr, DEVICE_DT_INST_GET(0), 0);
	irq_enable(DT_INST_IRQN(0));
}

#define DCMI_DMA_CHANNEL_INIT(index, src_dev, dest_dev)					\
	.dma_dev = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_IDX(index, 0)),			\
	.channel = DT_INST_DMAS_CELL_BY_IDX(index, 0, channel),				\
	.reg = (DMA_TypeDef *)DT_REG_ADDR(						\
				DT_PHANDLE_BY_IDX(DT_DRV_INST(0), dmas, 0)),		\
	.cfg = {									\
		.dma_slot = STM32_DT_INST_DMA_SLOT_BY_IDX(index, 0),			\
		.channel_direction = STM32_DMA_CONFIG_DIRECTION(			\
			STM32_DT_INST_DMA_CHANNEL_CONFIG_BY_IDX(index, 0)),		\
		.source_data_size = STM32_DMA_CONFIG_##src_dev##_DATA_SIZE(		\
			STM32_DT_INST_DMA_CHANNEL_CONFIG_BY_IDX(index, 0)),		\
		.dest_data_size = STM32_DMA_CONFIG_##dest_dev##_DATA_SIZE(		\
			STM32_DT_INST_DMA_CHANNEL_CONFIG_BY_IDX(index, 0)),		\
		/* single transfers on the DCMI side, 4 beat bursts to memory */	\
		.source_burst_length = STM32_DMA_CONFIG_##src_dev##_DATA_SIZE(		\
			STM32_DT_INST_DMA_CHANNEL_CONFIG_BY_IDX(index, 0)),		\
		.dest_burst_length = 4 * STM32_DMA_CONFIG_##dest_dev##_DATA_SIZE(	\
			STM32_DT_INST_DMA_CHANNEL_CONFIG_BY_IDX(index, 0)),		\
		.channel_priority = STM32_DMA_CONFIG_PRIORITY(				\
			STM32_DT_INST_DMA_CHANNEL_CONFIG_BY_IDX(index, 0)),		\
		.dma_callback = dcmi_dma_callback,					\
	},										\

PINCTRL_DT_INST_DEFINE(0);

#define STM32_DCMI_GET_BUS_WIDTH(bus_width)						\
	((bus_width) == 8 ? DCMI_EXTEND_DATA_8B :					\
	(bus_width) == 10 ? DCMI_EXTEND_DATA_10B :					\
	(bus_width) == 12 ? DCMI_EXTEND_DATA_12B :					\
	(bus_width) == 14 ? DCMI_EXTEND_DATA_14B :					\
	DCMI_EXTEND_DATA_8B)

#define DCMI_DMA_CHANNEL(id, src, dest)							\
	.dma = {									\
		COND_CODE_1(DT_INST_DMAS_HAS_IDX(id, 0),				\
			(DCMI_DMA_CHANNEL_INIT(id, src, dest)),				\
			(NULL))								\
	},

static struct video_stm32_dcmi_data video_stm32_dcmi_data_0 = {
	.ctrls.snapshot = {.id = VIDEO_CID_ST_SNAPSHOT_MODE, .range = {.max = 1}},
	.hdcmi = {
		.Instance = (DCMI_TypeDef *) DT_INST_REG_ADDR(0),
		.Init = {
				.SynchroMode = DCMI_SYNCHRO_HARDWARE,
				.PCKPolarity = DT_PROP_OR(DT_INST_ENDPOINT_BY_ID(0, 0, 0),
							  pclk_sample, 0) ?
							  DCMI_PCKPOLARITY_RISING :
							  DCMI_PCKPOLARITY_FALLING,
				.HSPolarity = DT_PROP_OR(DT_INST_ENDPOINT_BY_ID(0, 0, 0),
							 hsync_active, 0) ?
							 DCMI_HSPOLARITY_HIGH : DCMI_HSPOLARITY_LOW,
				.VSPolarity = DT_PROP_OR(DT_INST_ENDPOINT_BY_ID(0, 0, 0),
							 vsync_active, 0) ?
							 DCMI_VSPOLARITY_HIGH : DCMI_VSPOLARITY_LOW,
				.ExtendedDataMode = STM32_DCMI_GET_BUS_WIDTH(
							DT_PROP_OR(DT_INST_ENDPOINT_BY_ID(0, 0, 0),
								   bus_width, 8)),
				.JPEGMode = DCMI_JPEG_DISABLE,
				.ByteSelectMode = DCMI_BSM_ALL,
				.ByteSelectStart = DCMI_OEBS_ODD,
				.LineSelectMode = DCMI_LSM_ALL,
				.LineSelectStart = DCMI_OELS_ODD,
		},
	},
	DCMI_DMA_CHANNEL(0, PERIPHERAL, MEMORY)
};

#define SOURCE_DEV(n) DEVICE_DT_GET(DT_NODE_REMOTE_DEVICE(DT_INST_ENDPOINT_BY_ID(n, 0, 0)))

static const struct video_stm32_dcmi_config video_stm32_dcmi_config_0 = {
	.pclken = STM32_DT_INST_CLOCK_INFO(0),
	.irq_config = video_stm32_dcmi_irq_config_func,
	.pctrl = PINCTRL_DT_INST_DEV_CONFIG_GET(0),
	.sensor_dev = SOURCE_DEV(0),
	.snapshot_mode = DT_INST_PROP(0, snapshot_mode),
	.snapshot_timeout = DT_INST_PROP(0, snapshot_timeout)
};

static int video_stm32_dcmi_init(const struct device *dev)
{
	const struct video_stm32_dcmi_config *config = dev->config;
	struct video_stm32_dcmi_data *data = dev->data;
	int err;

	/* Configure DT provided pins */
	err = pinctrl_apply_state(config->pctrl, PINCTRL_STATE_DEFAULT);
	if (err < 0) {
		LOG_ERR("pinctrl setup failed. Error %d.", err);
		return err;
	}

	/* Initialize DMA peripheral */
	err = stm32_dma_init(dev);
	if (err < 0) {
		LOG_ERR("DMA initialization failed.");
		return err;
	}

	/* Enable DCMI clock */
	err = stm32_dcmi_enable_clock(dev);
	if (err < 0) {
		LOG_ERR("Clock enabling failed.");
		return err;
	}

	data->dev = dev;
	k_fifo_init(&data->fifo_in);
	k_fifo_init(&data->fifo_out);
	data->capture_rate = 1;

	/* Run IRQ init */
	config->irq_config(dev);

	/* Initialize DCMI peripheral */
	if (HAL_DCMI_Init(&data->hdcmi) != HAL_OK) {
		LOG_ERR("DCMI initialization failed.");
		return -EIO;
	}

	k_sleep(K_MSEC(100));

	/* Initialize controls */
	err =  video_stm32_dcmi_init_controls(dev);
	if (err < 0) {
		return err;
	}

	LOG_DBG("%s inited", dev->name);

	return err;
}

DEVICE_DT_INST_DEFINE(0, &video_stm32_dcmi_init,
		    NULL, &video_stm32_dcmi_data_0,
		    &video_stm32_dcmi_config_0,
		    POST_KERNEL, CONFIG_VIDEO_INIT_PRIORITY,
		    &video_stm32_dcmi_driver_api);

VIDEO_DEVICE_DEFINE(dcmi, DEVICE_DT_INST_GET(0), SOURCE_DEV(0));
