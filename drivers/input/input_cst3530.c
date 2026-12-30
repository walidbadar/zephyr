/*
 * Copyright (c) 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT hynitron_cst3530

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/input/input.h>
#include <zephyr/input/input_touch.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(cst3530, CONFIG_INPUT_LOG_LEVEL);

/* Registers and commands are 32 bits wide and sent most significant byte first */
#define CST3530_REG_INFO      0xD0030000U
#define CST3530_REG_FRAME     0xD0070000U
#define CST3530_CMD_FRAME_END 0xD00002ABU

#define CST3530_REG_LEN 4U

/*
 * The chip ID is the first little-endian word of the information block. Its
 * upper half is the same on every CST3530.
 */
#define CST3530_INFO_LEN      4U
#define CST3530_INFO_ID_MAGIC 2U
#define CST3530_ID_MAGIC      0xCACAU

/*
 * A frame is a header followed by one entry of CST3530_ENTRY_LEN bytes for
 * every key and then for every touch point.
 */
#define CST3530_FRAME_HDR_LEN 4U
#define CST3530_ENTRY_LEN     5U
#define CST3530_MAX_ENTRIES   5U
#define CST3530_FRAME_LEN     (CST3530_FRAME_HDR_LEN + CST3530_ENTRY_LEN * CST3530_MAX_ENTRIES)

/* Header: 16-bit little-endian checksum of the entries, frame type, counts */
#define CST3530_HDR_CHECKSUM 0U
#define CST3530_HDR_TYPE     2U
#define CST3530_HDR_COUNT    3U

#define CST3530_TYPE_TOUCH    0xFFU
#define CST3530_COUNT_TOUCH   GENMASK(3, 0)
#define CST3530_COUNT_KEY     GENMASK(7, 4)
#define CST3530_CHECKSUM_SEED 0x55U

/* Entry of a touch point */
#define CST3530_ENTRY_X_LSB  0U
#define CST3530_ENTRY_Y_LSB  1U
#define CST3530_ENTRY_XY_MSB 3U
#define CST3530_ENTRY_STATE  4U

#define CST3530_XY_MSB_X    GENMASK(3, 0)
#define CST3530_XY_MSB_Y    GENMASK(7, 4)
#define CST3530_STATE_EVENT GENMASK(7, 4)
#define CST3530_EVENT_NONE  0U

#define CST3530_RESET_PULSE_MS 50
#define CST3530_RESET_WAIT_MS  100

struct cst3530_config {
	struct input_touchscreen_common_config common;
	struct i2c_dt_spec i2c;
	struct gpio_dt_spec int_gpio;
	struct gpio_dt_spec reset_gpio;
};

struct cst3530_data {
	const struct device *dev;
	struct k_work work;
	struct gpio_callback int_gpio_cb;
	bool pressed;
};

INPUT_TOUCH_STRUCT_CHECK(struct cst3530_config);

static int cst3530_read(const struct device *dev, uint32_t reg, uint8_t *buf, size_t len)
{
	const struct cst3530_config *config = dev->config;
	uint8_t reg_buf[CST3530_REG_LEN];

	sys_put_be32(reg, reg_buf);

	return i2c_write_read_dt(&config->i2c, reg_buf, sizeof(reg_buf), buf, len);
}

static int cst3530_write_cmd(const struct device *dev, uint32_t cmd)
{
	const struct cst3530_config *config = dev->config;
	uint8_t cmd_buf[CST3530_REG_LEN];

	sys_put_be32(cmd, cmd_buf);

	return i2c_write_dt(&config->i2c, cmd_buf, sizeof(cmd_buf));
}

/* Get the position of the first touch point; false when nothing is pressed */
static bool cst3530_frame_parse(const uint8_t *frame, uint16_t *x, uint16_t *y)
{
	uint8_t touches = FIELD_GET(CST3530_COUNT_TOUCH, frame[CST3530_HDR_COUNT]);
	uint8_t keys = FIELD_GET(CST3530_COUNT_KEY, frame[CST3530_HDR_COUNT]);
	uint8_t entries = keys + touches;
	uint16_t checksum = CST3530_CHECKSUM_SEED;
	const uint8_t *entry;

	if (frame[CST3530_HDR_TYPE] != CST3530_TYPE_TOUCH) {
		return false;
	}

	if (touches == 0U || entries > CST3530_MAX_ENTRIES) {
		return false;
	}

	for (size_t i = 0; i < entries * CST3530_ENTRY_LEN; i++) {
		checksum += frame[CST3530_FRAME_HDR_LEN + i];
	}

	if (checksum != sys_get_le16(&frame[CST3530_HDR_CHECKSUM])) {
		LOG_WRN("Frame checksum mismatch");
		return false;
	}

	entry = &frame[CST3530_FRAME_HDR_LEN + keys * CST3530_ENTRY_LEN];

	if (FIELD_GET(CST3530_STATE_EVENT, entry[CST3530_ENTRY_STATE]) == CST3530_EVENT_NONE) {
		return false;
	}

	*x = entry[CST3530_ENTRY_X_LSB] |
	     (FIELD_GET(CST3530_XY_MSB_X, entry[CST3530_ENTRY_XY_MSB]) << 8);
	*y = entry[CST3530_ENTRY_Y_LSB] |
	     (FIELD_GET(CST3530_XY_MSB_Y, entry[CST3530_ENTRY_XY_MSB]) << 8);

	return true;
}

static void cst3530_report(const struct device *dev, bool pressed, uint16_t x, uint16_t y)
{
	struct cst3530_data *data = dev->data;

	if (!pressed && !data->pressed) {
		return;
	}

	if (pressed) {
		input_touchscreen_report_pos(dev, x, y);
	}

	input_report_key(dev, INPUT_BTN_TOUCH, pressed ? 1 : 0);
	input_sync(dev);

	data->pressed = pressed;
}

static void cst3530_work_handler(struct k_work *work)
{
	struct cst3530_data *data = CONTAINER_OF(work, struct cst3530_data, work);
	const struct device *dev = data->dev;
	uint8_t frame[CST3530_FRAME_LEN];
	bool pressed = false;
	uint16_t x = 0U;
	uint16_t y = 0U;
	int ret;

	/* A frame that cannot be read or is not valid releases the touch */
	ret = cst3530_read(dev, CST3530_REG_FRAME, frame, sizeof(frame));
	if (ret < 0) {
		LOG_ERR("Could not read frame: %d", ret);
	} else {
		pressed = cst3530_frame_parse(frame, &x, &y);
	}

	cst3530_report(dev, pressed, x, y);

	/* The controller does not signal the next frame until this one is ended */
	ret = cst3530_write_cmd(dev, CST3530_CMD_FRAME_END);
	if (ret < 0) {
		LOG_ERR("Could not end frame: %d", ret);
	}
}

static void cst3530_isr_handler(const struct device *port, struct gpio_callback *cb, uint32_t pins)
{
	struct cst3530_data *data = CONTAINER_OF(cb, struct cst3530_data, int_gpio_cb);

	ARG_UNUSED(port);
	ARG_UNUSED(pins);

	input_work_submit(&data->work);
}

static int cst3530_reset(const struct device *dev)
{
	const struct cst3530_config *config = dev->config;
	int ret;

	if (config->reset_gpio.port == NULL) {
		return 0;
	}

	if (!gpio_is_ready_dt(&config->reset_gpio)) {
		LOG_ERR_DEVICE_NOT_READY(config->reset_gpio.port);
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(&config->reset_gpio, GPIO_OUTPUT_ACTIVE);
	if (ret < 0) {
		LOG_ERR("Could not configure reset GPIO: %d", ret);
		return ret;
	}

	k_msleep(CST3530_RESET_PULSE_MS);

	ret = gpio_pin_set_dt(&config->reset_gpio, 0);
	if (ret < 0) {
		LOG_ERR("Could not release reset: %d", ret);
		return ret;
	}

	k_msleep(CST3530_RESET_WAIT_MS);

	return 0;
}

static int cst3530_init_interrupt(const struct device *dev)
{
	const struct cst3530_config *config = dev->config;
	struct cst3530_data *data = dev->data;
	int ret;

	if (!gpio_is_ready_dt(&config->int_gpio)) {
		LOG_ERR_DEVICE_NOT_READY(config->int_gpio.port);
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(&config->int_gpio, GPIO_INPUT);
	if (ret < 0) {
		LOG_ERR("Could not configure interrupt GPIO: %d", ret);
		return ret;
	}

	gpio_init_callback(&data->int_gpio_cb, cst3530_isr_handler, BIT(config->int_gpio.pin));

	ret = gpio_add_callback(config->int_gpio.port, &data->int_gpio_cb);
	if (ret < 0) {
		LOG_ERR("Could not add interrupt callback: %d", ret);
		return ret;
	}

	ret = gpio_pin_interrupt_configure_dt(&config->int_gpio, GPIO_INT_EDGE_TO_ACTIVE);
	if (ret < 0) {
		LOG_ERR("Could not enable interrupt: %d", ret);
		return ret;
	}

	return 0;
}

static int cst3530_init(const struct device *dev)
{
	const struct cst3530_config *config = dev->config;
	struct cst3530_data *data = dev->data;
	uint8_t info[CST3530_INFO_LEN];
	int ret;

	data->dev = dev;
	k_work_init(&data->work, cst3530_work_handler);

	if (!i2c_is_ready_dt(&config->i2c)) {
		LOG_ERR_DEVICE_NOT_READY(config->i2c.bus);
		return -ENODEV;
	}

	ret = cst3530_reset(dev);
	if (ret < 0) {
		return ret;
	}

	ret = cst3530_read(dev, CST3530_REG_INFO, info, sizeof(info));
	if (ret < 0) {
		LOG_ERR("Could not read chip ID: %d", ret);
		return ret;
	}

	if (sys_get_le16(&info[CST3530_INFO_ID_MAGIC]) != CST3530_ID_MAGIC) {
		LOG_ERR("Unexpected chip ID 0x%08x", sys_get_le32(info));
		return -ENODEV;
	}

	LOG_DBG("Chip ID 0x%08x", sys_get_le32(info));

	ret = cst3530_init_interrupt(dev);
	if (ret < 0) {
		return ret;
	}

	/* End a frame left pending from before the interrupt was enabled */
	ret = cst3530_write_cmd(dev, CST3530_CMD_FRAME_END);
	if (ret < 0) {
		LOG_ERR("Could not end frame: %d", ret);
		return ret;
	}

	return 0;
}

#define CST3530_DEFINE(index)                                                                      \
	static const struct cst3530_config cst3530_config_##index = {                              \
		.common = INPUT_TOUCH_DT_INST_COMMON_CONFIG_INIT(index),                           \
		.i2c = I2C_DT_SPEC_INST_GET(index),                                                \
		.int_gpio = GPIO_DT_SPEC_INST_GET(index, int_gpios),                               \
		.reset_gpio = GPIO_DT_SPEC_INST_GET_OR(index, reset_gpios, {0}),                   \
	};                                                                                         \
	static struct cst3530_data cst3530_data_##index;                                           \
	DEVICE_DT_INST_DEFINE(index, cst3530_init, NULL, &cst3530_data_##index,                    \
			      &cst3530_config_##index, POST_KERNEL, CONFIG_INPUT_INIT_PRIORITY,    \
			      NULL);

DT_INST_FOREACH_STATUS_OKAY(CST3530_DEFINE)
