/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_DISPLAY_DISPLAY_QSPI_H_
#define ZEPHYR_DRIVERS_DISPLAY_DISPLAY_QSPI_H_

#include <zephyr/device.h>
#include <zephyr/drivers/mspi.h>
#include <zephyr/kernel.h>

/*
 * MSPI transfers for display controllers that take MIPI DCS commands in a
 * QSPI write (opcode 0x02 or 0x32, the command as a 24-bit address, then
 * data). A controller driver embeds the two structs below in its own
 * config and data.
 */

/* Opcode, address and data on one line */
#define DISPLAY_QSPI_WRITE      0x02U
/* Opcode and address on one line, data on four lines */
#define DISPLAY_QSPI_WRITE_QUAD 0x32U

struct display_qspi_config {
	const struct device *bus;
	struct mspi_dev_id dev_id;
	uint16_t chunk_size;
	bool sw_multi_periph;
};

struct display_qspi_data {
	struct mspi_dev_cfg dev_cfg;
	struct k_sem lock;
};

/** Initializer of struct display_qspi_config for a node on an MSPI bus */
#define DISPLAY_QSPI_CONFIG_DT(node_id)                                                            \
	{                                                                                          \
		.bus = DEVICE_DT_GET(DT_BUS(node_id)),                                             \
		.dev_id = {.dev_idx = DT_REG_ADDR(node_id)},                                       \
		.chunk_size = DT_PROP(node_id, chunk_size),                                        \
		.sw_multi_periph = DT_PROP(DT_BUS(node_id), software_multiperipheral),             \
	}

/** Initializer of struct display_qspi_data for a node on an MSPI bus */
#define DISPLAY_QSPI_DATA_DT(node_id)                                                              \
	{                                                                                          \
		.dev_cfg = MSPI_DEVICE_CONFIG_DT(node_id),                                         \
	}

/**
 * @brief Configure the MSPI controller for the display.
 *
 * @retval 0 Success
 * @retval -errno Error from mspi_dev_config()
 */
int display_qspi_init(const struct display_qspi_config *config, struct display_qspi_data *data);

/**
 * @brief Write a command and its parameters on one line.
 *
 * @retval 0 Success
 * @retval -errno Error from mspi_transceive()
 */
int display_qspi_cmd_write(const struct display_qspi_config *config, struct display_qspi_data *data,
			   uint8_t cmd, const void *buf, size_t len);

/**
 * @brief Write pixels on four lines after a memory write start command.
 *
 * @retval 0 Success
 * @retval -errno Error from mspi_transceive()
 */
int display_qspi_pixel_write(const struct display_qspi_config *config,
			     struct display_qspi_data *data, const void *buf, size_t len);

#endif /* ZEPHYR_DRIVERS_DISPLAY_DISPLAY_QSPI_H_ */
