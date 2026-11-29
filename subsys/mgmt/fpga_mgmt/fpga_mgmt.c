/*
 * Copyright (c) 2026, Altera Corporation.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/fpga.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/mgmt/fpga_mgmt.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/util.h>

#include "fpga_mgmt_priv.h"

LOG_MODULE_REGISTER(fpga_mgmt, CONFIG_FPGA_MGMT_LOG_LEVEL);

BUILD_ASSERT((CONFIG_FPGA_LOAD_STREAM_SIZE % sizeof(uint32_t)) == 0,
	     "The stream buffer size must be a multiple of 4");

/* The FPGA all bitstreams are loaded into */
static const struct device *const fpga_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_fpga));

/* The backend fills one buffer while fpga_load() takes the other */
#define STREAM_BUFS 2U

/* fpga_load() takes its data as an array of 32-bit words */
static uint32_t stream_buf[STREAM_BUFS][CONFIG_FPGA_LOAD_STREAM_SIZE / sizeof(uint32_t)]
	__aligned(CONFIG_FPGA_LOAD_BUFFER_ALIGNMENT);

/* Serializes the loads: the stream buffers, the reader and the state of the backends */
static K_MUTEX_DEFINE(load_lock);

/* Reads the bitstream ahead of fpga_load() for the duration of a load */
static K_KERNEL_STACK_DEFINE(reader_stack, CONFIG_FPGA_MGMT_READER_STACK_SIZE);
static struct k_thread reader_thread;

/* A bitstream on its way from a backend to the FPGA driver */
struct stream {
	const struct fpga_mgmt_backend_ops *ops;
	void *ctx;
	size_t size;
	/* Each fill: its length and read result, valid once full is given */
	size_t len[STREAM_BUFS];
	int err[STREAM_BUFS];
	struct k_sem full[STREAM_BUFS];
	struct k_sem free[STREAM_BUFS];
	/* The load ended early: the reader returns at its next free buffer */
	bool stop;
};

static const struct fpga_mgmt_backend_ops *backend_ops(enum fpga_mgmt_backend backend)
{
	switch (backend) {
#if defined(CONFIG_FPGA_MGMT_BACKEND_FLASH)
	case FPGA_MGMT_BACKEND_FLASH:
		return &fpga_mgmt_flash_ops;
#endif
#if defined(CONFIG_FPGA_MGMT_BACKEND_FS)
	case FPGA_MGMT_BACKEND_FS:
		return &fpga_mgmt_fs_ops;
#endif
	default:
		return NULL;
	}
}

/* Fill the buffers in turn until the last fill, which is shorter than a buffer, or a failure */
static void stream_reader(void *p1, void *p2, void *p3)
{
	struct stream *s = p1;
	size_t off = 0;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (uint32_t i = 0;; i = (i + 1U) % STREAM_BUFS) {
		size_t len = MIN(s->size - off, CONFIG_FPGA_LOAD_STREAM_SIZE);

		(void)k_sem_take(&s->free[i], K_FOREVER);
		if (s->stop) {
			return;
		}

		s->len[i] = len;
		s->err[i] = (len > 0U) ? s->ops->read(s->ctx, stream_buf[i], len) : 0;
		k_sem_give(&s->full[i]);

		if ((s->err[i] != 0) || (len < CONFIG_FPGA_LOAD_STREAM_SIZE)) {
			return;
		}

		off += len;
	}
}

/*
 * Stream the bitstream to fpga_load() through the buffers, the reader filling
 * the next one while the driver takes the current one.
 */
static int load_stream(const struct fpga_mgmt_backend_ops *ops, void *ctx, size_t size)
{
	struct stream s = {.ops = ops, .ctx = ctx, .size = size};
	/* The driver has taken a full buffer and expects the rest of the bitstream */
	bool open = false;
	size_t off = 0;
	int err;

	for (uint32_t i = 0; i < STREAM_BUFS; i++) {
		k_sem_init(&s.full[i], 0, 1);
		k_sem_init(&s.free[i], 1, 1);
	}

	(void)k_thread_create(&reader_thread, reader_stack, K_KERNEL_STACK_SIZEOF(reader_stack),
			      stream_reader, &s, NULL, NULL, k_thread_priority_get(k_current_get()),
			      0, K_NO_WAIT);
	(void)k_thread_name_set(&reader_thread, "fpga_mgmt_reader");

	for (uint32_t i = 0;; i = (i + 1U) % STREAM_BUFS) {
		size_t len;

		(void)k_sem_take(&s.full[i], K_FOREVER);
		len = s.len[i];
		err = s.err[i];
		if (err != 0) {
			LOG_ERR("Bitstream read failed at offset %zu: %d", off, err);
			if (open) {
				/* An empty call ends the stream in the driver */
				(void)fpga_load(fpga_dev, stream_buf[i], 0U);
			}
			break;
		}

		/* A call shorter than the buffer, which can be empty, is the last one */
		err = fpga_load(fpga_dev, stream_buf[i], len);
		k_sem_give(&s.free[i]);
		if ((err != 0) || (len < CONFIG_FPGA_LOAD_STREAM_SIZE)) {
			LOG_DBG("fpga_load() returned %d after %zu bytes", err, off + len);
			break;
		}

		off += len;
		open = true;
	}

	/* The reader may still wait for a buffer or be filling one */
	s.stop = true;
	for (uint32_t i = 0; i < STREAM_BUFS; i++) {
		k_sem_give(&s.free[i]);
	}
	(void)k_thread_join(&reader_thread, K_FOREVER);

	return err;
}

int fpga_mgmt_load(const struct fpga_mgmt_source *src)
{
	const struct fpga_mgmt_backend_ops *ops = backend_ops(src->backend);
	size_t size;
	void *ctx;
	int err;

	if (!device_is_ready(fpga_dev)) {
		LOG_ERR("%s is not ready", fpga_dev->name);
		return -ENODEV;
	}

	if (ops == NULL) {
		LOG_ERR("Backend %d is not enabled", src->backend);
		return -ENOTSUP;
	}

	(void)k_mutex_lock(&load_lock, K_FOREVER);

	err = ops->open(src, &ctx, &size);
	if (err == 0) {
		LOG_INF("%s: loading %zu bytes", fpga_dev->name, size);

		err = load_stream(ops, ctx, size);
		ops->close(ctx);
	}

	k_mutex_unlock(&load_lock);

	return err;
}

#if defined(CONFIG_FPGA_MGMT_LOAD_ON_BOOT)
static int fpga_mgmt_boot_load(void)
{
	const struct fpga_mgmt_source src = {
#if defined(CONFIG_FPGA_MGMT_LOAD_ON_BOOT_FS)
		.backend = FPGA_MGMT_BACKEND_FS,
		.path = CONFIG_FPGA_MGMT_BACKEND_FS_BOOT_FILE,
#elif defined(CONFIG_FPGA_MGMT_LOAD_ON_BOOT_FLASH)
		.backend = FPGA_MGMT_BACKEND_FLASH,
		.area_id = DT_FIXED_PARTITION_ID(DT_CHOSEN(zephyr_fpga_bitstream_partition)),
#endif
	};
	int err;

	err = fpga_mgmt_load(&src);
	if (err != 0) {
		/* The system boots with the FPGA left as it was */
		LOG_ERR("%s: no bitstream loaded at boot (%d)", fpga_dev->name, err);
	} else {
		LOG_INF("%s configured at boot", fpga_dev->name);
	}

	return 0;
}

SYS_INIT(fpga_mgmt_boot_load, APPLICATION, CONFIG_FPGA_MGMT_LOAD_ON_BOOT_PRIORITY);
#endif /* CONFIG_FPGA_MGMT_LOAD_ON_BOOT */
