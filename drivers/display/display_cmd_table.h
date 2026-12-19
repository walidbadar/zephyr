/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_DISPLAY_DISPLAY_CMD_TABLE_H_
#define ZEPHYR_DRIVERS_DISPLAY_DISPLAY_CMD_TABLE_H_

#include <zephyr/device.h>
#include <zephyr/kernel.h>

/** One command of a display controller command table */
struct display_cmd {
	uint8_t cmd;
	uint8_t len;
	uint8_t delay_ms;
	const uint8_t *data;
};

/** Table entry with parameter bytes, usable at file scope only */
#define DISPLAY_CMD(_cmd, _delay_ms, ...)                                                          \
	{                                                                                          \
		.cmd = (_cmd),                                                                     \
		.len = sizeof((const uint8_t[]){__VA_ARGS__}),                                     \
		.delay_ms = (_delay_ms),                                                           \
		.data = (const uint8_t[]){__VA_ARGS__},                                            \
	}

/** Table entry without parameters */
#define DISPLAY_CMD_NO_PARAM(_cmd, _delay_ms)                                                      \
	{                                                                                          \
		.cmd = (_cmd),                                                                     \
		.len = 0,                                                                          \
		.delay_ms = (_delay_ms),                                                           \
		.data = NULL,                                                                      \
	}

/** Bus write of one command and its parameters */
typedef int (*display_cmd_write_fn)(const struct device *dev, uint8_t cmd, const void *buf,
				    size_t len);

/**
 * @brief Write a command table, each command followed by its delay.
 *
 * @param dev Display device
 * @param write Bus write of the controller driver
 * @param cmds Command table
 * @param num_cmds Number of commands in the table
 *
 * @retval 0 Success
 * @retval -errno Error from @p write, the remaining commands are not sent
 */
static inline int display_cmd_table_write(const struct device *dev, display_cmd_write_fn write,
					  const struct display_cmd *cmds, size_t num_cmds)
{
	for (size_t i = 0; i < num_cmds; i++) {
		const struct display_cmd *cmd = &cmds[i];
		int ret = write(dev, cmd->cmd, cmd->data, cmd->len);

		if (ret < 0) {
			return ret;
		}

		if (cmd->delay_ms > 0U) {
			k_msleep(cmd->delay_ms);
		}
	}

	return 0;
}

#endif /* ZEPHYR_DRIVERS_DISPLAY_DISPLAY_CMD_TABLE_H_ */
