/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_mipi_dbi_emul

#include <zephyr/device.h>
#include <zephyr/display/mipi_display.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/mipi_dbi.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/sys/util.h>
#include <soc.h>

#include "mipi_dbi_emul_bottom.h"

LOG_MODULE_REGISTER(mipi_dbi_emul, CONFIG_MIPI_DBI_LOG_LEVEL);

/* The low three bits of COLMOD are the pixel format of the DBI interface */
#define MIPI_DBI_EMUL_COLMOD_DBI(colmod) ((colmod) & BIT_MASK(3))

/* Entry of the pixel format table for MIPI_DCS_PIXEL_FORMAT_<bits> */
#define MIPI_DBI_EMUL_FORMAT(bits, group_bytes, group_pixels, decode_fn)			\
	[MIPI_DBI_EMUL_COLMOD_DBI(MIPI_DCS_PIXEL_FORMAT_##bits)] = {				\
		.bytes = (group_bytes),								\
		.pixels = (group_pixels),							\
		.decode = (decode_fn),								\
	}

/* An opaque pixel of the screen */
#define MIPI_DBI_EMUL_PIXEL(red_value, green_value, blue_value)					\
	((struct mipi_dbi_emul_pixel){								\
		.red = (red_value),								\
		.green = (green_value),								\
		.blue = (blue_value),								\
		.alpha = UINT8_MAX,								\
	})

/* A pixel format of the DBI interface: a group of bytes carries a group of pixels */
struct mipi_dbi_emul_format {
	uint8_t bytes;
	uint8_t pixels;
	/* Pixel at index in the group, as the controller received it */
	struct mipi_dbi_emul_pixel (*decode)(const struct device *dev, const uint8_t *bytes,
					     uint8_t index);
};

/* A pixel of the screen as it is shown, in the byte order the bottom takes */
struct mipi_dbi_emul_pixel {
	uint8_t blue;
	uint8_t green;
	uint8_t red;
	uint8_t alpha;
};

struct mipi_dbi_emul_config {
	const char *title;
	struct mipi_dbi_emul_pixel *screen;
	uint16_t screen_width;
	uint16_t screen_height;
	/* Size of the controller memory */
	uint16_t ram_width;
	uint16_t ram_height;
	/* First column and row of the controller memory wired to the screen */
	uint16_t x_gap;
	uint16_t y_gap;
	/* The screen shows the right colors with the BGR bit of MADCTL set */
	bool bgr_panel;
	/* The screen shows the right colors with the inversion on */
	bool inverted_panel;
	/* 16 bit pixels arrive least significant byte first */
	bool lsb_first;
	bool no_reset_pin;
};

struct mipi_dbi_emul_data {
	/* Window that shows the screen */
	struct mipi_dbi_emul_bottom bottom;
	struct k_mutex lock;
	uint8_t madctl;
	const struct mipi_dbi_emul_format *format;
	bool inversion;
	bool display_on;
	bool sleeping;
	/* Address window and the position the next pixel is written to */
	uint16_t x_start;
	uint16_t x_end;
	uint16_t y_start;
	uint16_t y_end;
	uint16_t x;
	uint16_t y;
	/* Bytes of a group of pixels split over two transfers */
	uint8_t carry[DISPLAY_BITS_PER_PIXEL(PIXEL_FORMAT_RGB_888) / BITS_PER_BYTE];
	uint8_t carry_len;
	/* Screen rows changed since they were last shown */
	bool dirty;
	uint16_t dirty_first;
	uint16_t dirty_last;
	/* Pixels of a transfer that fell outside the screen */
	uint32_t missed;
};

/* Widen a color of the given number of bits to eight bits */
static uint8_t mipi_dbi_emul_widen(uint8_t color, uint8_t bits)
{
	return color * UINT8_MAX / BIT_MASK(bits);
}

/* Two pixels a byte, in bits 5 to 3 and in bits 2 to 0, one bit a color */
static struct mipi_dbi_emul_pixel mipi_dbi_emul_from_rgb111(const struct device *dev,
							    const uint8_t *bytes, uint8_t index)
{
	uint8_t rgb111 = (index == 0U) ? (bytes[0] >> 3) : bytes[0];

	ARG_UNUSED(dev);

	return MIPI_DBI_EMUL_PIXEL(mipi_dbi_emul_widen(FIELD_GET(BIT(2), rgb111), 1U),
				   mipi_dbi_emul_widen(FIELD_GET(BIT(1), rgb111), 1U),
				   mipi_dbi_emul_widen(FIELD_GET(BIT(0), rgb111), 1U));
}

/* Three bits of red, three of green and two of blue */
static struct mipi_dbi_emul_pixel mipi_dbi_emul_from_rgb332(const struct device *dev,
							    const uint8_t *bytes, uint8_t index)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(index);

	return MIPI_DBI_EMUL_PIXEL(mipi_dbi_emul_widen(FIELD_GET(GENMASK(7, 5), bytes[0]), 3U),
				   mipi_dbi_emul_widen(FIELD_GET(GENMASK(4, 2), bytes[0]), 3U),
				   mipi_dbi_emul_widen(FIELD_GET(GENMASK(1, 0), bytes[0]), 2U));
}

/* Two pixels in three bytes, four bits a color */
static struct mipi_dbi_emul_pixel mipi_dbi_emul_from_rgb444(const struct device *dev,
							    const uint8_t *bytes, uint8_t index)
{
	/* The first pixel is the high 12 bits of the group, the second the low 12 bits */
	uint32_t group = sys_get_be24(bytes);
	uint16_t rgb444 = (index == 0U) ? (group >> 12) : (group & BIT_MASK(12));

	ARG_UNUSED(dev);

	return MIPI_DBI_EMUL_PIXEL(mipi_dbi_emul_widen(FIELD_GET(GENMASK(11, 8), rgb444), 4U),
				   mipi_dbi_emul_widen(FIELD_GET(GENMASK(7, 4), rgb444), 4U),
				   mipi_dbi_emul_widen(FIELD_GET(GENMASK(3, 0), rgb444), 4U));
}

/* Five bits of red, six of green and five of blue */
static struct mipi_dbi_emul_pixel mipi_dbi_emul_from_rgb565(const struct device *dev,
							    const uint8_t *bytes, uint8_t index)
{
	const struct mipi_dbi_emul_config *config = dev->config;
	uint16_t rgb565 = config->lsb_first ? sys_get_le16(bytes) : sys_get_be16(bytes);

	ARG_UNUSED(index);

	return MIPI_DBI_EMUL_PIXEL(mipi_dbi_emul_widen(FIELD_GET(GENMASK(15, 11), rgb565), 5U),
				   mipi_dbi_emul_widen(FIELD_GET(GENMASK(10, 5), rgb565), 6U),
				   mipi_dbi_emul_widen(FIELD_GET(GENMASK(4, 0), rgb565), 5U));
}

/* One byte a color, with the color in its high six bits */
static struct mipi_dbi_emul_pixel mipi_dbi_emul_from_rgb666(const struct device *dev,
							    const uint8_t *bytes, uint8_t index)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(index);

	return MIPI_DBI_EMUL_PIXEL(mipi_dbi_emul_widen(FIELD_GET(GENMASK(7, 2), bytes[0]), 6U),
				   mipi_dbi_emul_widen(FIELD_GET(GENMASK(7, 2), bytes[1]), 6U),
				   mipi_dbi_emul_widen(FIELD_GET(GENMASK(7, 2), bytes[2]), 6U));
}

/* One byte a color */
static struct mipi_dbi_emul_pixel mipi_dbi_emul_from_rgb888(const struct device *dev,
							    const uint8_t *bytes, uint8_t index)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(index);

	return MIPI_DBI_EMUL_PIXEL(bytes[0], bytes[1], bytes[2]);
}

/* Pixel format COLMOD selects for the DBI interface, NULL if it is not one of MIPI DCS */
static const struct mipi_dbi_emul_format *mipi_dbi_emul_format_get(uint8_t colmod)
{
	static const struct mipi_dbi_emul_format formats[BIT(3)] = {
		MIPI_DBI_EMUL_FORMAT(3BIT, 1U, 2U, mipi_dbi_emul_from_rgb111),
		MIPI_DBI_EMUL_FORMAT(8BIT, 1U, 1U, mipi_dbi_emul_from_rgb332),
		MIPI_DBI_EMUL_FORMAT(12BIT, 3U, 2U, mipi_dbi_emul_from_rgb444),
		MIPI_DBI_EMUL_FORMAT(16BIT, 2U, 1U, mipi_dbi_emul_from_rgb565),
		MIPI_DBI_EMUL_FORMAT(18BIT, 3U, 1U, mipi_dbi_emul_from_rgb666),
		MIPI_DBI_EMUL_FORMAT(24BIT, 3U, 1U, mipi_dbi_emul_from_rgb888),
	};
	const struct mipi_dbi_emul_format *format = &formats[MIPI_DBI_EMUL_COLMOD_DBI(colmod)];

	return (format->decode != NULL) ? format : NULL;
}

static void mipi_dbi_emul_swap_red_blue(struct mipi_dbi_emul_pixel *pixel)
{
	uint8_t red = pixel->red;

	pixel->red = pixel->blue;
	pixel->blue = red;
}

static void mipi_dbi_emul_invert(struct mipi_dbi_emul_pixel *pixel)
{
	pixel->red = ~pixel->red;
	pixel->green = ~pixel->green;
	pixel->blue = ~pixel->blue;
}

static bool mipi_dbi_emul_bgr(const struct device *dev)
{
	const struct mipi_dbi_emul_config *config = dev->config;
	const struct mipi_dbi_emul_data *data = dev->data;

	return ((data->madctl & MIPI_DCS_ADDRESS_MODE_BGR) != 0U) != config->bgr_panel;
}

static bool mipi_dbi_emul_inverted(const struct device *dev)
{
	const struct mipi_dbi_emul_config *config = dev->config;
	const struct mipi_dbi_emul_data *data = dev->data;

	return data->inversion != config->inverted_panel;
}

/* The screen is lit with the display on and the controller out of sleep */
static bool mipi_dbi_emul_lit(const struct device *dev)
{
	const struct mipi_dbi_emul_data *data = dev->data;

	return data->display_on && !data->sleeping;
}

static void mipi_dbi_emul_mark_dirty(const struct device *dev, uint16_t first, uint16_t last)
{
	struct mipi_dbi_emul_data *data = dev->data;

	if (!data->dirty) {
		data->dirty = true;
		data->dirty_first = first;
		data->dirty_last = last;
		return;
	}

	data->dirty_first = min(data->dirty_first, first);
	data->dirty_last = max(data->dirty_last, last);
}

/* Show the screen with the rows that changed */
static void mipi_dbi_emul_show(const struct device *dev)
{
	const struct mipi_dbi_emul_config *config = dev->config;
	struct mipi_dbi_emul_data *data = dev->data;
	uint16_t first = data->dirty_first;
	uint16_t count = data->dirty_last - first + 1U;
	size_t offset = (size_t)first * config->screen_width;
	const struct mipi_dbi_emul_pixel *rows = &config->screen[offset];

	if (data->dirty) {
		mipi_dbi_emul_update_bottom(&data->bottom, rows, first, count,
					    config->screen_width);
		data->dirty = false;
	}

	mipi_dbi_emul_show_bottom(&data->bottom, mipi_dbi_emul_lit(dev));
}

/* Redraw the whole screen after a change to the color order or to the inversion */
static void mipi_dbi_emul_recolor(const struct device *dev, bool swap_red_blue, bool invert)
{
	const struct mipi_dbi_emul_config *config = dev->config;
	size_t count = (size_t)config->screen_width * config->screen_height;
	size_t i;

	if (!swap_red_blue && !invert) {
		return;
	}

	for (i = 0U; i < count; i++) {
		if (swap_red_blue) {
			mipi_dbi_emul_swap_red_blue(&config->screen[i]);
		}
		if (invert) {
			mipi_dbi_emul_invert(&config->screen[i]);
		}
	}

	mipi_dbi_emul_mark_dirty(dev, 0U, config->screen_height - 1U);
	mipi_dbi_emul_show(dev);
}

/* Color of the pixel at index in a group of bytes, as the screen shows it */
static struct mipi_dbi_emul_pixel mipi_dbi_emul_color(const struct device *dev,
						      const uint8_t *bytes, uint8_t index)
{
	const struct mipi_dbi_emul_data *data = dev->data;
	struct mipi_dbi_emul_pixel pixel = data->format->decode(dev, bytes, index);

	if (mipi_dbi_emul_bgr(dev)) {
		mipi_dbi_emul_swap_red_blue(&pixel);
	}
	if (mipi_dbi_emul_inverted(dev)) {
		mipi_dbi_emul_invert(&pixel);
	}

	return pixel;
}

/* Move to the next position of the address window, row by row */
static void mipi_dbi_emul_advance(const struct device *dev)
{
	struct mipi_dbi_emul_data *data = dev->data;

	if (data->x < data->x_end) {
		data->x++;
		return;
	}

	data->x = data->x_start;
	if (data->y < data->y_end) {
		data->y++;
		return;
	}

	data->y = data->y_start;
}

/* Write one pixel where the address window and MADCTL put it, then advance */
static void mipi_dbi_emul_put_pixel(const struct device *dev, struct mipi_dbi_emul_pixel pixel)
{
	const struct mipi_dbi_emul_config *config = dev->config;
	struct mipi_dbi_emul_data *data = dev->data;
	int32_t column = data->x;
	int32_t row = data->y;
	int32_t screen_x;
	int32_t screen_y;
	bool on_screen;

	/* Column and row of the controller memory, as MADCTL maps the position */
	if ((data->madctl & MIPI_DCS_ADDRESS_MODE_SWAP_XY) != 0U) {
		column = data->y;
		row = data->x;
	}
	if ((data->madctl & MIPI_DCS_ADDRESS_MODE_MIRROR_X) != 0U) {
		column = (int32_t)config->ram_width - 1 - column;
	}
	if ((data->madctl & MIPI_DCS_ADDRESS_MODE_MIRROR_Y) != 0U) {
		row = (int32_t)config->ram_height - 1 - row;
	}

	mipi_dbi_emul_advance(dev);

	/* The same place on the screen, if the screen is wired to it */
	screen_x = column - config->x_gap;
	screen_y = row - config->y_gap;
	on_screen = IN_RANGE(screen_x, 0, config->screen_width - 1) &&
		   IN_RANGE(screen_y, 0, config->screen_height - 1);
	if (!on_screen) {
		data->missed++;
		return;
	}

	config->screen[(size_t)screen_y * config->screen_width + screen_x] = pixel;
	mipi_dbi_emul_mark_dirty(dev, screen_y, screen_y);
}

/* Take one byte, and write the pixels of its group once the group is complete */
static void mipi_dbi_emul_put_byte(const struct device *dev, uint8_t byte)
{
	struct mipi_dbi_emul_data *data = dev->data;
	uint8_t i;

	data->carry[data->carry_len] = byte;
	data->carry_len++;
	if (data->carry_len < data->format->bytes) {
		return;
	}

	data->carry_len = 0U;
	for (i = 0U; i < data->format->pixels; i++) {
		mipi_dbi_emul_put_pixel(dev, mipi_dbi_emul_color(dev, data->carry, i));
	}
}

static void mipi_dbi_emul_put_pixels(const struct device *dev, const uint8_t *buf, size_t len)
{
	struct mipi_dbi_emul_data *data = dev->data;
	size_t i;

	for (i = 0U; i < len; i++) {
		mipi_dbi_emul_put_byte(dev, buf[i]);
	}

	if (data->missed > 0U) {
		LOG_WRN("%u pixels written outside the screen", data->missed);
		data->missed = 0U;
	}
}

static void mipi_dbi_emul_set_state_after_reset(const struct device *dev)
{
	const struct mipi_dbi_emul_config *config = dev->config;
	struct mipi_dbi_emul_data *data = dev->data;
	bool was_bgr = mipi_dbi_emul_bgr(dev);
	bool was_inverted = mipi_dbi_emul_inverted(dev);

	data->madctl = 0U;
	data->format = mipi_dbi_emul_format_get(MIPI_DCS_PIXEL_FORMAT_24BIT);
	data->inversion = false;
	data->display_on = false;
	data->sleeping = true;
	data->x_start = 0U;
	data->x_end = config->ram_width - 1U;
	data->y_start = 0U;
	data->y_end = config->ram_height - 1U;
	data->x = 0U;
	data->y = 0U;
	data->carry_len = 0U;

	/* The memory keeps its content over a reset */
	mipi_dbi_emul_recolor(dev, was_bgr != mipi_dbi_emul_bgr(dev),
			      was_inverted != mipi_dbi_emul_inverted(dev));
	mipi_dbi_emul_show(dev);
}

static void mipi_dbi_emul_set_address_mode(const struct device *dev, uint8_t madctl)
{
	struct mipi_dbi_emul_data *data = dev->data;
	bool was_bgr = mipi_dbi_emul_bgr(dev);

	LOG_INF("MADCTL 0x%02x", madctl);
	data->madctl = madctl;

	mipi_dbi_emul_recolor(dev, was_bgr != mipi_dbi_emul_bgr(dev), false);
}

static void mipi_dbi_emul_set_inversion(const struct device *dev, bool inversion)
{
	struct mipi_dbi_emul_data *data = dev->data;
	bool was_inverted = mipi_dbi_emul_inverted(dev);

	LOG_INF("Inversion %s", inversion ? "on" : "off");
	data->inversion = inversion;

	mipi_dbi_emul_recolor(dev, false, was_inverted != mipi_dbi_emul_inverted(dev));
}

static void mipi_dbi_emul_set_pixel_format(const struct device *dev, uint8_t colmod)
{
	struct mipi_dbi_emul_data *data = dev->data;
	const struct mipi_dbi_emul_format *format = mipi_dbi_emul_format_get(colmod);

	if (format == NULL) {
		LOG_WRN("COLMOD 0x%02x is not emulated", colmod);
		return;
	}

	data->format = format;
	data->carry_len = 0U;
}

static int mipi_dbi_emul_command(const struct device *dev, uint8_t cmd, const uint8_t *buf,
				 size_t len)
{
	struct mipi_dbi_emul_data *data = dev->data;

	switch (cmd) {
	case MIPI_DCS_SOFT_RESET:
		mipi_dbi_emul_set_state_after_reset(dev);
		break;
	case MIPI_DCS_ENTER_SLEEP_MODE:
		data->sleeping = true;
		mipi_dbi_emul_show(dev);
		break;
	case MIPI_DCS_EXIT_SLEEP_MODE:
		data->sleeping = false;
		mipi_dbi_emul_show(dev);
		break;
	case MIPI_DCS_SET_DISPLAY_OFF:
		data->display_on = false;
		mipi_dbi_emul_show(dev);
		break;
	case MIPI_DCS_SET_DISPLAY_ON:
		data->display_on = true;
		mipi_dbi_emul_show(dev);
		break;
	case MIPI_DCS_EXIT_INVERT_MODE:
		mipi_dbi_emul_set_inversion(dev, false);
		break;
	case MIPI_DCS_ENTER_INVERT_MODE:
		mipi_dbi_emul_set_inversion(dev, true);
		break;
	case MIPI_DCS_SET_ADDRESS_MODE:
		if (len < 1U) {
			return -EINVAL;
		}
		mipi_dbi_emul_set_address_mode(dev, buf[0]);
		break;
	case MIPI_DCS_SET_PIXEL_FORMAT:
		if (len < 1U) {
			return -EINVAL;
		}
		mipi_dbi_emul_set_pixel_format(dev, buf[0]);
		break;
	case MIPI_DCS_SET_COLUMN_ADDRESS:
		if (len < 4U) {
			return -EINVAL;
		}
		data->x_start = sys_get_be16(&buf[0]);
		data->x_end = sys_get_be16(&buf[2]);
		break;
	case MIPI_DCS_SET_PAGE_ADDRESS:
		if (len < 4U) {
			return -EINVAL;
		}
		data->y_start = sys_get_be16(&buf[0]);
		data->y_end = sys_get_be16(&buf[2]);
		break;
	case MIPI_DCS_WRITE_MEMORY_START:
		data->x = data->x_start;
		data->y = data->y_start;
		data->carry_len = 0U;
		mipi_dbi_emul_put_pixels(dev, buf, len);
		mipi_dbi_emul_show(dev);
		break;
	case MIPI_DCS_WRITE_MEMORY_CONTINUE:
		mipi_dbi_emul_put_pixels(dev, buf, len);
		mipi_dbi_emul_show(dev);
		break;
	default:
		LOG_DBG("Command 0x%02x with %zu bytes is not emulated", cmd, len);
		break;
	}

	return 0;
}

static int mipi_dbi_emul_command_write(const struct device *dev,
				       const struct mipi_dbi_config *config, uint8_t cmd,
				       const uint8_t *buf, size_t len)
{
	struct mipi_dbi_emul_data *data = dev->data;
	int ret;

	ARG_UNUSED(config);

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	ret = mipi_dbi_emul_command(dev, cmd, buf, len);
	(void)k_mutex_unlock(&data->lock);

	return ret;
}

static int mipi_dbi_emul_write_display(const struct device *dev,
				       const struct mipi_dbi_config *config,
				       const uint8_t *framebuf,
				       struct display_buffer_descriptor *desc,
				       pixel_format_t pixfmt)
{
	struct mipi_dbi_emul_data *data = dev->data;

	ARG_UNUSED(config);
	ARG_UNUSED(pixfmt);

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	mipi_dbi_emul_put_pixels(dev, framebuf, desc->buf_size);
	/* The rows of an incomplete frame are shown with the rest of it */
	if (!desc->frame_incomplete) {
		mipi_dbi_emul_show(dev);
	}
	(void)k_mutex_unlock(&data->lock);

	return 0;
}

static int mipi_dbi_emul_reset(const struct device *dev, k_timeout_t delay)
{
	const struct mipi_dbi_emul_config *config = dev->config;
	struct mipi_dbi_emul_data *data = dev->data;

	if (config->no_reset_pin) {
		return -ENOTSUP;
	}

	(void)k_sleep(delay);

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	mipi_dbi_emul_set_state_after_reset(dev);
	(void)k_mutex_unlock(&data->lock);

	return 0;
}

static int mipi_dbi_emul_release(const struct device *dev, const struct mipi_dbi_config *config)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(config);

	return 0;
}

static int mipi_dbi_emul_init(const struct device *dev)
{
	const struct mipi_dbi_emul_config *config = dev->config;
	struct mipi_dbi_emul_data *data = dev->data;
	size_t count = (size_t)config->screen_width * config->screen_height;
	size_t i;
	int ret;

	k_mutex_init(&data->lock);

	ret = mipi_dbi_emul_init_bottom(&data->bottom, config->title, dev, config->screen_width,
					config->screen_height, CONFIG_MIPI_DBI_EMUL_ZOOM_PCT);
	if (ret < 0) {
		LOG_ERR("Could not open a window for the screen");
		return -EIO;
	}

	for (i = 0U; i < count; i++) {
		config->screen[i] = MIPI_DBI_EMUL_PIXEL(0U, 0U, 0U);
	}
	mipi_dbi_emul_mark_dirty(dev, 0U, config->screen_height - 1U);
	mipi_dbi_emul_set_state_after_reset(dev);

	return 0;
}

static DEVICE_API(mipi_dbi, mipi_dbi_emul_api) = {
	.command_write = mipi_dbi_emul_command_write,
	.write_display = mipi_dbi_emul_write_display,
	.reset = mipi_dbi_emul_reset,
	.release = mipi_dbi_emul_release,
};

#define MIPI_DBI_EMUL_INIT(n)									\
	static struct mipi_dbi_emul_pixel							\
		mipi_dbi_emul_screen_##n[DT_INST_PROP(n, width) * DT_INST_PROP(n, height)];	\
												\
	static const struct mipi_dbi_emul_config mipi_dbi_emul_config_##n = {			\
		.title = DT_INST_PROP_OR(n, title, "Zephyr MIPI DBI Panel"),			\
		.screen = mipi_dbi_emul_screen_##n,						\
		.screen_width = DT_INST_PROP(n, width),						\
		.screen_height = DT_INST_PROP(n, height),					\
		.ram_width = DT_INST_PROP(n, ram_width),					\
		.ram_height = DT_INST_PROP(n, ram_height),					\
		.x_gap = DT_INST_PROP(n, x_gap),						\
		.y_gap = DT_INST_PROP(n, y_gap),						\
		.bgr_panel = DT_INST_PROP(n, bgr_panel),					\
		.inverted_panel = DT_INST_PROP(n, inverted_panel),				\
		.lsb_first = DT_INST_PROP(n, lsb_first),					\
		.no_reset_pin = DT_INST_PROP(n, no_reset_pin),					\
	};											\
												\
	static struct mipi_dbi_emul_data mipi_dbi_emul_data_##n;				\
												\
	static void mipi_dbi_emul_cleanup_##n(void)						\
	{											\
		mipi_dbi_emul_cleanup_bottom(&mipi_dbi_emul_data_##n.bottom);			\
	}											\
												\
	NATIVE_TASK(mipi_dbi_emul_cleanup_##n, ON_EXIT, 1);					\
												\
	DEVICE_DT_INST_DEFINE(n, mipi_dbi_emul_init, NULL, &mipi_dbi_emul_data_##n,		\
			      &mipi_dbi_emul_config_##n, POST_KERNEL,				\
			      CONFIG_MIPI_DBI_INIT_PRIORITY, &mipi_dbi_emul_api);

DT_INST_FOREACH_STATUS_OKAY(MIPI_DBI_EMUL_INIT)
