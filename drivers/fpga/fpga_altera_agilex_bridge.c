/*
 * Copyright (c) 2024, Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT altr_socfpga_agilex_bridge

#include <errno.h>
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/firmware/altera_sdm/altera_sdm.h>
#include <zephyr/drivers/fpga.h>
#include <zephyr/drivers/sip_svc/sip_svc_agilex_smc.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(fpga_altera, CONFIG_FPGA_LOG_LEVEL);

/* The SDM answers a status request at once, a bitstream buffer takes longer */
#define FPGA_STATUS_TIMEOUT   K_SECONDS(1)
#define FPGA_RECONFIG_TIMEOUT K_SECONDS(10)

/* First word of a bitstream: a configuration management firmware section */
#define FPGA_RBF_CMF_MAGIC 0x62294895U

/* The SDM takes up to a minute to configure a large fabric */
#define FPGA_RECONFIG_POLL_INTERVAL K_MSEC(500)
#define FPGA_RECONFIG_POLL_COUNT    120

/*
 * The SDM takes bitstream addresses as 32-bit offsets from the start of DRAM:
 * BL31 programs the SDM back-end address remap registers to the DRAM base
 * (intel_smmu_hps_remapper_init() in TF-A) and subtracts the base on its own
 * FPGA_CONFIG_WRITE path. With the remapper bypassed the SDM expects absolute
 * addresses and the base must be 0.
 */
#define FPGA_SDM_DRAM_BASE ((uintptr_t)CONFIG_ALTERA_AGILEX_DRAM_BASE)

/* The SDM fails RECONFIG_DATA from an address that is not 16-byte aligned */
#define FPGA_SDM_DATA_ALIGN 16U

/* Buffers the SDM reads are cleaned from the cache by line first */
#define FPGA_BUF_ALIGN ((uintptr_t)CONFIG_FPGA_LOAD_BUFFER_ALIGNMENT)
BUILD_ASSERT((FPGA_BUF_ALIGN % FPGA_SDM_DATA_ALIGN) == 0U,
	     "The buffer alignment must be a multiple of the SDM data alignment");

/*
 * A bitstream is a chain of sections, each a whole number of 4 KiB blocks.
 * The first is the configuration management firmware (CMF): its first word
 * is FPGA_RBF_CMF_MAGIC and the word at 0x400 begins its own section header.
 * Every section header starts with the section magic and carries the section
 * size in bytes in word 2 and a four-character name in word 3, so the next
 * header is found by adding the size. A core.rbf chains CMF, IO and CORE; an
 * hps.rbf chains CMF, HPIO and HPS and configures nothing from the HPS; a
 * partial reconfiguration persona is a lone PR section.
 */
#define FPGA_RBF_SECTION_MAGIC     0x97566593U
#define FPGA_RBF_SECTION_ALIGN     0x1000U
#define FPGA_RBF_SECTION_HDR_BYTES (4U * sizeof(uint32_t))
#define FPGA_RBF_SECTION_SIZE_WORD 2U
#define FPGA_RBF_SECTION_NAME_WORD 3U
#define FPGA_RBF_CMF_SECTION_WORD  (0x400U / sizeof(uint32_t))
#define FPGA_RBF_SECTION_NAME_CORE 0x45524f43U /* "CORE" */
#define FPGA_RBF_SECTION_NAME_PR   0x00005250U /* "PR" */
/* Sections a bitstream may chain, the bound librsu and U-Boot use */
#define FPGA_RBF_MAX_SECTIONS      64U

/* RECONFIG_DATA argument: the buffer is one indirect descriptor */
#define FPGA_RECONFIG_DATA_FORMAT 0x100U

/* Words of the RECONFIG response: transfers in flight and buffer size the SDM accepts */
#define FPGA_RECONFIG_WORDS 2
#define FPGA_RECONFIG_BUF   1

/* The HPS to FPGA, LW HPS to FPGA and FPGA to HPS bridges */
#define FPGA_BRIDGE_MASK 0x0FU

/* Words of a CONFIG_STATUS or RECONFIG_STATUS response */
#define FPGA_STATUS_WORDS          6
#define FPGA_STATUS_STATE          0
#define FPGA_STATUS_PIN            2
#define FPGA_STATUS_SOFTFUNC       3
#define FPGA_STATUS_ERROR_LOCATION 4

struct fpga_bridge_config {
	const struct device *sdm;
	/* Soft IP in the fabric, NULL terminated */
	const struct device *const *children;
};

struct fpga_bridge_data {
	/* Held from the first call of a stream to the last */
	struct k_mutex lock;
	bool streaming;
	/* Largest RECONFIG_DATA buffer the SDM accepts */
	uint32_t buf_size_max;
};

/* 0 when the design runs, -EINPROGRESS while configuring, -EIO when it failed */
static int altera_fpga_state(const struct device *dev, uint32_t cmd)
{
	const struct fpga_bridge_config *config = dev->config;
	uint32_t status[FPGA_STATUS_WORDS];
	size_t len = ARRAY_SIZE(status);
	int ret;

	ret = altera_sdm_send(config->sdm, ALTERA_SDM_CALL_MAILBOX, cmd, NULL, 0, status, &len,
			      FPGA_STATUS_TIMEOUT);
	if (ret < 0) {
		return ret;
	}

	if (ret != 0 || len < ARRAY_SIZE(status)) {
		LOG_ERR("Status command 0x%x failed: error 0x%x, %zu words", cmd, ret, len);
		return -EIO;
	}

	switch (status[FPGA_STATUS_STATE]) {
	case ALTERA_SDM_CFGSTAT_CONFIG:
	case ALTERA_SDM_CFGSTAT_VAB_PREAUTH:
		return -EINPROGRESS;
	case ALTERA_SDM_CFGSTAT_IDLE:
		break;
	default:
		LOG_ERR("Configuration error 0x%x at 0x%x", status[FPGA_STATUS_STATE],
			status[FPGA_STATUS_ERROR_LOCATION]);
		return -EIO;
	}

	if ((status[FPGA_STATUS_PIN] & ALTERA_SDM_PIN_NSTATUS) == 0U) {
		LOG_ERR("nSTATUS is low");
		return -EIO;
	}

	if ((status[FPGA_STATUS_SOFTFUNC] & ALTERA_SDM_SOFTFUNC_CONF_DONE) == 0U ||
	    (status[FPGA_STATUS_SOFTFUNC] & ALTERA_SDM_SOFTFUNC_INIT_DONE) == 0U) {
		return -EINPROGRESS;
	}

	return 0;
}

/* The EL3 firmware switches the bridges, bit 1 of its first argument applies the mask */
static int altera_fpga_switch_bridges(const struct device *dev, bool enable)
{
	const struct fpga_bridge_config *config = dev->config;
	const uint32_t args[] = {0, (enable ? BIT(0) : 0U) | BIT(1), FPGA_BRIDGE_MASK};
	size_t len = 0;
	int ret;

	ret = altera_sdm_send(config->sdm, ALTERA_SDM_CALL_SMC, SMC_FUNC_ID_SET_HPS_BRIDGES, args,
			      ARRAY_SIZE(args), NULL, &len, FPGA_STATUS_TIMEOUT);
	if (ret > 0) {
		LOG_ERR("SET_HPS_BRIDGES failed: status %d", ret);
		return -EIO;
	}

	return ret;
}

/* The bridges are only touched while the fabric is configured and running */
static int altera_fpga_set_bridges(const struct device *dev, bool enable)
{
	int ret;

	ret = altera_fpga_state(dev, ALTERA_SDM_CMD_CONFIG_STATUS);
	if (ret != 0) {
		LOG_ERR("FPGA not ready. Bridge reset aborted!");
		return -EIO;
	}

	ret = altera_fpga_switch_bridges(dev, enable);
	if (ret != 0) {
		LOG_ERR("Bridge reset failed");
		return ret;
	}

	return 0;
}

static int altera_fpga_on(const struct device *dev)
{
	return altera_fpga_set_bridges(dev, true);
}

static int altera_fpga_off(const struct device *dev)
{
	return altera_fpga_set_bridges(dev, false);
}

/* Start a full reconfiguration, the SDM answers with the buffer size it accepts */
static int altera_fpga_reconfig(const struct device *dev)
{
	const struct fpga_bridge_config *config = dev->config;
	struct fpga_bridge_data *data = dev->data;
	uint32_t resp[FPGA_RECONFIG_WORDS];
	size_t len = ARRAY_SIZE(resp);
	int ret;

	ret = altera_sdm_send(config->sdm, ALTERA_SDM_CALL_MAILBOX, ALTERA_SDM_CMD_RECONFIG, NULL,
			      0, resp, &len, FPGA_RECONFIG_TIMEOUT);
	if (ret < 0) {
		return ret;
	}

	if (ret != 0 || len < ARRAY_SIZE(resp) || resp[FPGA_RECONFIG_BUF] == 0U) {
		LOG_ERR("RECONFIG failed: error 0x%x, %zu words", ret, len);
		return -EIO;
	}

	data->buf_size_max = resp[FPGA_RECONFIG_BUF];

	return 0;
}

/* Hand one buffer of the bitstream to the SDM, which reads it from DRAM; returns once consumed */
static int altera_fpga_reconfig_data(const struct device *dev, uint32_t addr, uint32_t size)
{
	const struct fpga_bridge_config *config = dev->config;
	const uint32_t args[] = {FPGA_RECONFIG_DATA_FORMAT, addr, size};
	size_t len = 0;
	int ret;

	ret = altera_sdm_send(config->sdm, ALTERA_SDM_CALL_MAILBOX,
			      ALTERA_SDM_CMD_RECONFIG_DATA | ALTERA_SDM_INDIRECT, args,
			      ARRAY_SIZE(args), NULL, &len, FPGA_RECONFIG_TIMEOUT);
	if (ret > 0) {
		LOG_ERR("RECONFIG_DATA rejected: error 0x%x", ret);
		return -EIO;
	}

	return ret;
}

/*
 * Walk the section chain in the first len bytes of a bitstream.
 *
 * Returns 0 when the chain is sound: a whole bitstream must end exactly at
 * len and contain a CORE section, the first buffer of a stream is checked as
 * far as it goes. Otherwise -ENOTSUP for a partial reconfiguration persona,
 * -ENOENT for a whole bitstream without a CORE section, and -EINVAL for
 * anything else, including a first buffer shorter than block 0.
 */
static int altera_fpga_walk_sections(const uint32_t *buf, uint32_t len, bool whole)
{
	const uint32_t *hdr;
	uint32_t off = 0;
	bool core = false;

	if (len < FPGA_RBF_SECTION_ALIGN) {
		return -EINVAL;
	}

	if (buf[0] == FPGA_RBF_SECTION_MAGIC &&
	    buf[FPGA_RBF_SECTION_NAME_WORD] == FPGA_RBF_SECTION_NAME_PR) {
		return -ENOTSUP;
	}

	if (buf[0] != FPGA_RBF_CMF_MAGIC ||
	    buf[FPGA_RBF_CMF_SECTION_WORD] != FPGA_RBF_SECTION_MAGIC) {
		return -EINVAL;
	}

	/* The CMF's own header is inside block 0, the data sections follow the CMF */
	hdr = &buf[FPGA_RBF_CMF_SECTION_WORD];
	for (uint32_t n = 0; n < FPGA_RBF_MAX_SECTIONS; n++) {
		uint32_t size = hdr[FPGA_RBF_SECTION_SIZE_WORD];

		if (hdr[0] != FPGA_RBF_SECTION_MAGIC || size == 0U ||
		    (size % FPGA_RBF_SECTION_ALIGN) != 0U || size > UINT32_MAX - off) {
			return -EINVAL;
		}

		if (!core && hdr[FPGA_RBF_SECTION_NAME_WORD] == FPGA_RBF_SECTION_NAME_CORE) {
			core = true;
			if (!whole) {
				return 0;
			}
		}

		off += size;
		if (off > len - FPGA_RBF_SECTION_HDR_BYTES) {
			/* The next header is outside the buffer */
			if (!whole) {
				return 0;
			}
			if (off != len) {
				return -EINVAL;
			}
			return core ? 0 : -ENOENT;
		}

		hdr = &buf[off / sizeof(uint32_t)];
	}

	return -EINVAL;
}

/* Check a whole bitstream, or the first buffer of a stream, before it is handed to the SDM */
static int altera_fpga_check_bitstream(const uint32_t *buf, uint32_t len, bool whole)
{
	int ret = altera_fpga_walk_sections(buf, len, whole);

	switch (ret) {
	case 0:
		return 0;
	case -ENOTSUP:
		LOG_ERR("Partial reconfiguration bitstreams are not supported");
		return -ENOTSUP;
	case -ENOENT:
		LOG_ERR("No CORE section: not a core.rbf (an hps.rbf is loaded by the SDM)");
		return -EINVAL;
	default:
		LOG_ERR("Not a bitstream");
		return -EINVAL;
	}
}

/*
 * The soft IP in the fabric is only reachable while the fabric is configured,
 * so its deferred devices are initialized once a bitstream is loaded and
 * deinitialized before the fabric is reconfigured.
 */
static void altera_fpga_child_nodes(const struct device *dev, bool init)
{
	const struct fpga_bridge_config *config = dev->config;
	int ret;

	for (const struct device *const *child = config->children; *child != NULL; child++) {
		if (init) {
			ret = device_init(*child);
			if (ret == -EALREADY) {
				ret = 0;
			}
		} else {
			ret = device_is_ready(*child) ? device_deinit(*child) : 0;
		}

		if (ret != 0) {
			LOG_ERR("%s: %s failed (%d)", (*child)->name,
				init ? "initialization" : "deinitialization", ret);
		}
	}
}

/* Disable the bridges and start the reconfiguration */
static int altera_fpga_stream_begin(const struct device *dev)
{
	struct fpga_bridge_data *data = dev->data;
	int ret;

	/* The fabric goes away while it is reconfigured, so nothing may reach it */
	altera_fpga_child_nodes(dev, false);

	/*
	 * Disabling the FPGA-to-SDRAM bridges is a handshake with the fabric, which
	 * only answers while a design runs; before the first configuration the
	 * bridges are held in reset already and the handshake would time out.
	 */
	ret = altera_fpga_state(dev, ALTERA_SDM_CMD_CONFIG_STATUS);
	if (ret == 0) {
		ret = altera_fpga_switch_bridges(dev, false);
		if (ret != 0) {
			LOG_ERR("Bridge disable failed");
			return ret;
		}
	} else {
		LOG_DBG("Fabric not configured, bridges left as they are");
	}

	ret = altera_fpga_reconfig(dev);
	if (ret != 0) {
		LOG_ERR("Reconfiguration start failed");
		return ret;
	}

	data->streaming = true;

	return 0;
}

/*
 * Hand a buffer to the SDM in equal pieces of at most the size it accepts.
 * Sections and whole bitstreams are multiples of 4 KiB, so pieces cut on
 * 4 KiB boundaries never split a block or leave a short tail, which the SDM
 * rejects (a 16-byte one failed on the Agilex 5 SoC development kit).
 * The SDM has consumed the buffer on return.
 */
static int altera_fpga_stream_data(const struct device *dev, uintptr_t phys, uint32_t len)
{
	struct fpga_bridge_data *data = dev->data;
	uint32_t align = data->buf_size_max >= FPGA_RBF_SECTION_ALIGN ? FPGA_RBF_SECTION_ALIGN
								     : FPGA_SDM_DATA_ALIGN;
	uint32_t piece_max = ROUND_DOWN(data->buf_size_max, align);
	uint32_t pieces = DIV_ROUND_UP(len, piece_max);
	uint32_t piece_len = MIN(ROUND_UP(DIV_ROUND_UP(len, pieces), align), piece_max);
	uint32_t sdm_addr = (uint32_t)(phys - FPGA_SDM_DRAM_BASE);
	int ret;

	sys_cache_data_flush_range((void *)phys, len);

	for (uint32_t off = 0; off < len; off += piece_len) {
		ret = altera_fpga_reconfig_data(dev, sdm_addr + off, MIN(piece_len, len - off));
		if (ret != 0) {
			LOG_ERR("Bitstream rejected at offset %u (%d)", off, ret);
			return ret;
		}
	}

	return 0;
}

/* Wait for the configuration and enable the bridges, or give the stream up */
static int altera_fpga_stream_end(const struct device *dev, int ret)
{
	struct fpga_bridge_data *data = dev->data;

	data->streaming = false;

	if (ret == 0) {
		ret = -EINPROGRESS;
		for (uint32_t i = 0; i < FPGA_RECONFIG_POLL_COUNT && ret == -EINPROGRESS; i++) {
			k_sleep(FPGA_RECONFIG_POLL_INTERVAL);
			ret = altera_fpga_state(dev, ALTERA_SDM_CMD_RECONFIG_STATUS);
		}

		if (ret == -EINPROGRESS) {
			LOG_ERR("Configuration did not complete");
			ret = -ETIMEDOUT;
		}
	}

	if (ret == 0) {
		ret = altera_fpga_switch_bridges(dev, true);
	}

	if (ret == 0) {
		altera_fpga_child_nodes(dev, true);
	}

	k_mutex_unlock(&data->lock);

	return ret;
}

/*
 * The bitstream is handed to the SDM in buffers it reads itself, so it has to
 * be in the first 4 GiB of DRAM, aligned to the cache line, and is written
 * back from the cache first. A call of exactly CONFIG_FPGA_LOAD_STREAM_SIZE
 * bytes starts or continues a stream, a shorter one ends it.
 */
static int altera_fpga_load(const struct device *dev, uint32_t *image_ptr, uint32_t img_size)
{
	struct fpga_bridge_data *data = dev->data;
	uintptr_t phys = (uintptr_t)image_ptr;
	bool stream = data->streaming || img_size == CONFIG_FPGA_LOAD_STREAM_SIZE;
	bool last = !stream || img_size < CONFIG_FPGA_LOAD_STREAM_SIZE;
	int ret;

	if (img_size > 0U &&
	    (image_ptr == NULL || (img_size % sizeof(uint32_t)) != 0U ||
	     !IS_ALIGNED(phys, FPGA_BUF_ALIGN) || phys < FPGA_SDM_DRAM_BASE ||
	     (uint64_t)(phys - FPGA_SDM_DRAM_BASE) + img_size > UINT32_MAX + 1ULL)) {
		LOG_ERR("Bitstream buffer out of reach of the SDM or misaligned");
		ret = -EINVAL;
	} else if (!data->streaming && img_size == 0U) {
		LOG_ERR("Not a bitstream");
		ret = -EINVAL;
	} else if (!data->streaming) {
		ret = altera_fpga_check_bitstream(image_ptr, img_size, last);
	} else {
		ret = 0;
	}

	if (ret != 0) {
		if (data->streaming) {
			return altera_fpga_stream_end(dev, ret);
		}
		return ret;
	}

	if (!data->streaming) {
		if (k_mutex_lock(&data->lock, K_NO_WAIT) != 0) {
			return -EBUSY;
		}

		ret = altera_fpga_stream_begin(dev);
		if (ret != 0) {
			k_mutex_unlock(&data->lock);
			return ret;
		}
	}

	if (img_size > 0U) {
		ret = altera_fpga_stream_data(dev, phys, img_size);
	}

	if (ret != 0 || last) {
		return altera_fpga_stream_end(dev, ret);
	}

	return 0;
}

static int altera_fpga_init(const struct device *dev)
{
	const struct fpga_bridge_config *config = dev->config;
	struct fpga_bridge_data *data = dev->data;

	if (!device_is_ready(config->sdm)) {
		LOG_ERR("Secure Device Manager not ready");
		return -ENODEV;
	}

	k_mutex_init(&data->lock);

	return 0;
}

static DEVICE_API(fpga, altera_fpga_api) = {
	.on = altera_fpga_on,
	.off = altera_fpga_off,
	.load = altera_fpga_load,
};

#define FPGA_BRIDGE_CHILD(node_id) DEVICE_DT_GET_OR_NULL(node_id),

#define CREATE_ALTERA_FPGA_BRIDGE_DEV(inst)                                                        \
	static const struct device *const fpga_bridge_children_##inst[] = {                        \
		DT_INST_FOREACH_CHILD_STATUS_OKAY(inst, FPGA_BRIDGE_CHILD) NULL,                   \
	};                                                                                         \
	static const struct fpga_bridge_config fpga_bridge_config_##inst = {                       \
		.sdm = DEVICE_DT_GET(DT_INST_PHANDLE(inst, firmware)),                             \
		.children = fpga_bridge_children_##inst,                                           \
	};                                                                                         \
	static struct fpga_bridge_data fpga_bridge_data_##inst;                                    \
	DEVICE_DT_INST_DEFINE(inst, altera_fpga_init, NULL, &fpga_bridge_data_##inst,              \
			      &fpga_bridge_config_##inst, POST_KERNEL, CONFIG_FPGA_INIT_PRIORITY,  \
			      &altera_fpga_api);

DT_INST_FOREACH_STATUS_OKAY(CREATE_ALTERA_FPGA_BRIDGE_DEV)
