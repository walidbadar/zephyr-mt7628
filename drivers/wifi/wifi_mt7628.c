/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT mediatek_mt7628_wmac

#include <soc.h>
#include <string.h>
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "wifi_mt7628.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(wifi_mt7628, CONFIG_WIFI_LOG_LEVEL);

struct wmac_reg_val {
	uint32_t reg;
	uint32_t val;
};

struct wmac_reg_update {
	uint32_t reg;
	uint32_t clear;
	uint32_t set;
};

struct wmac_cal_span {
	uint16_t first;
	uint16_t count;
};

struct wmac_desc {
	uint32_t buf;
	uint32_t ctrl;
	uint32_t buf2;
	uint32_t info;
};

struct wmac_rx_ring {
	struct wmac_desc *desc;
	uint8_t *bufs;
	uint16_t count;
	uint16_t next;
};

struct wifi_mt7628_config {
	mem_addr_t base;
	const struct device *flash;
	off_t cal_offset;
	void (*irq_config)(void);
};

struct wifi_mt7628_data {
	struct wmac_rx_ring rx[RX_RINGS];
	struct k_sem rx_pending;
	struct k_sem mcu_reply;
	struct k_thread rx_thread;
	K_KERNEL_STACK_MEMBER(rx_stack, RX_STACK_SIZE);
	uint16_t mcu_tx_next;
	uint8_t seq;
	/* Sequence number of the reply being waited for, 0 for none */
	uint8_t reply_seq;
	uint32_t reply_status;
	bool fw_up;
	bool started;
	uint8_t streams;
	uint8_t cal[CAL_SIZE];
	uint8_t mac_addr[6];
};

static const uint8_t wmac_fw_e1[] = {
#include <mt7628_e1.bin.inc>
};

static const uint8_t wmac_fw_e2[] = {
#include <mt7628_e2.bin.inc>
};

/* Parts of the calibration data the firmware takes; it reads them by position. */
static const struct wmac_cal_span wmac_cal_spans[] = {
	{0x035, 3},  {0x048, 1}, {0x050, 1}, {0x053, 15}, {0x0a0, 14}, {0x0c0, 23},
	{0x0f4, 4},  {0x024, 2}, {0x034, 1}, {0x039, 1},  {0x03b, 1},  {0x042, 2},
	{0x09e, 2},  {0x0f2, 1}, {0x0f8, 3}, {0x12e, 1},  {0x130, 16},
};

/* Scheduler settings that do not depend on the size of the packet buffer */
static const struct wmac_reg_val wmac_sched_fixed[] = {
	{SCH_HIGH_PRIO_LO, 0x55555553},  {SCH_HIGH_PRIO_HI, 0x78555555},
	{SCH_QUEUE_PRIO_LO, 0x2b1a096e}, {SCH_QUEUE_PRIO_HI, 0x785f4d3c},
	{SCH_PRIO_MASK, 0xffffffff},     {SCH_GROUP_QUEUES(0), 0xffff},
};

#define REG_WRITE(reg, val) {reg, UINT32_MAX, val}

/* MAC settings that never change */
static const struct wmac_reg_update wmac_mac_fixed[] = {
	/* Aggregates of up to 24 frames, block ack windows of 4 to 32 */
	REG_WRITE(AGG_FRAME_LIMIT(0), 0x18181818),
	REG_WRITE(AGG_FRAME_LIMIT(1), 0x18181818),
	REG_WRITE(AGG_WINDOW_SIZE(0), 0x100c0804),
	REG_WRITE(AGG_WINDOW_SIZE(1), 0x201c1814),
	REG_WRITE(AGG_CTRL, 0x04b00692),
	REG_WRITE(AGG_RETRY, 0x1780),
	REG_WRITE(AGG_RATE_UP_LIMIT, 0x11112227),
	REG_WRITE(AGG_RATE_DN_LIMIT, 0x11111111),
	REG_WRITE(AGG_RATE_CTRL, 0x00490200),
	{AGG_RTS, AGG_RTS_FRAMES, FIELD_PREP(AGG_RTS_FRAMES, 3)},
	{AGG_QUIRKS, 0, GENMASK(4, 2)},

	{TMAC_CTRL, 0, TMAC_CTRL_SETUP},
	{TMAC_TX_REQ, TMAC_TX_REQ_CCA, FIELD_PREP(TMAC_TX_REQ_CCA, 2) | BIT(27)},
	{TMAC_PROTECT, 0, TMAC_PROTECT_SPE},
	REG_WRITE(TMAC_RX_REQ_DELAY, 4),

	/* Received frames go to the host, transmit status in batches */
	REG_WRITE(RXDMA_CTRL, RXDMA_CTRL_DROP_VEC | 4096),
	{RXDMA_VEC_DEST, BIT(0), BIT(13)},
	{RXDMA_TIMING_DEST, BIT(1) | BIT(0), BIT(13)},
	{RXDMA_MCU_INFO, 0, RXDMA_MCU_INFO_GROUPS},
	REG_WRITE(RXDMA_FRAME_DEST, RXDMA_FRAME_DEST_HOST),
	REG_WRITE(TXDMA_STATUS_MCU, 0x00011f00),
	REG_WRITE(TXDMA_STATUS_HOST, 0x00011f7f),
	{RXFIFO_INFO, 0, RXFIFO_INFO_GROUPS},

	{RMAC_TIMING_MEAS, RMAC_TIMING_MEAS_EN, 0},
	{RMAC_CTRL, RMAC_CTRL_BSS_MASK, RMAC_CTRL_LONG_LEN | FIELD_PREP(RMAC_CTRL_BSS_MASK, 2)},
	{RMAC_LEN_LIMIT, RMAC_LEN_LIMIT_MASK, RMAC_LEN_LIMIT_VALUE},
	REG_WRITE(RMAC_FILTER_EXT, 0),

	{STA_RX_MOVE, 0, STA_RX_MOVE_MODE},
	{SEC_CTRL, BIT(18) | GENMASK(1, 0), 0},
	{LPON_BSS_MODE, LPON_BSS_MODE_MASK, FIELD_PREP(LPON_BSS_MODE_MASK, 2)},
	{LPON_SUB_BEACON, LPON_SUB_BEACON_TIME, 5 * (20 + 4096)},

	/* Default transmit status request: 15 attempts, software power save */
	REG_WRITE(TX_STATUS_TEMPLATE + 0x0, 0),
	REG_WRITE(TX_STATUS_TEMPLATE + 0x4, 0xf << 11),
	REG_WRITE(TX_STATUS_TEMPLATE + 0x8, 0),
	REG_WRITE(TX_STATUS_TEMPLATE + 0xc, BIT(13)),
	REG_WRITE(TX_STATUS_TEMPLATE + 0x10, 0),
};

/* Bytes of the calibration data in the order the power request wants them */
static const struct wmac_cal_span wmac_power_spans[] = {
	{0x037, 1}, {0x036, 1}, {0x058, 1}, {0x05e, 1},  {0x0a0, 14},
	{0x050, 1}, {0x059, 3}, {0x05f, 3}, {0x0c6, 17},
};

static const uint8_t wmac_queue_pages[] = {
	[0] = PAGES_FRAME,  [1] = PAGES_FRAME, [2] = PAGES_FRAME,
	[3] = PAGES_FRAME,  [4] = PAGES_FRAME, [5] = PAGES_FRAME,
	[7] = PAGES_BEACON, [8] = PAGES_MCAST,
};

/* The DMA engine owns these; the CPU only uses their uncached alias. */
static struct wmac_desc mcu_tx_descs[MCU_TX_DESCS] __aligned(CONFIG_DCACHE_LINE_SIZE);
static struct wmac_desc mcu_rx_descs[MCU_RX_DESCS] __aligned(CONFIG_DCACHE_LINE_SIZE);
static struct wmac_desc data_rx_descs[DATA_RX_DESCS] __aligned(CONFIG_DCACHE_LINE_SIZE);
static uint8_t mcu_tx_msg[MSG_MAX] __aligned(CONFIG_DCACHE_LINE_SIZE);
static uint8_t mcu_rx_bufs[MCU_RX_DESCS * RX_BUF_SIZE] __aligned(CONFIG_DCACHE_LINE_SIZE);
static uint8_t data_rx_bufs[DATA_RX_DESCS * RX_BUF_SIZE] __aligned(CONFIG_DCACHE_LINE_SIZE);

static void *wmac_uncached(void *ptr, size_t size)
{
	sys_cache_data_flush_and_invd_range(ptr, size);

	return (void *)KSEG1_ADDR(ptr);
}

static mem_addr_t wmac_addr(const struct device *dev, uint32_t reg)
{
	const struct wifi_mt7628_config *cfg = dev->config;

	if (reg < DIRECT_LIMIT) {
		return cfg->base + reg;
	}

	sys_write32(ROUND_DOWN(reg, WINDOW_SIZE), cfg->base + WINDOW_SELECT);

	return cfg->base + WINDOW_START + reg % WINDOW_SIZE;
}

static uint32_t wmac_read(const struct device *dev, uint32_t reg)
{
	return sys_read32(wmac_addr(dev, reg));
}

static void wmac_write(const struct device *dev, uint32_t reg, uint32_t val)
{
	sys_write32(val, wmac_addr(dev, reg));
}

static void wmac_update(const struct device *dev, uint32_t reg, uint32_t clear, uint32_t set)
{
	mem_addr_t addr = wmac_addr(dev, reg);

	sys_write32((sys_read32(addr) & ~clear) | set, addr);
}

static bool wmac_wait(const struct device *dev, uint32_t reg, uint32_t mask, uint32_t val,
		      uint32_t timeout_us)
{
	return WAIT_FOR((wmac_read(dev, reg) & mask) == val, timeout_us, k_busy_wait(10));
}

static void wmac_rx_ring_setup(const struct device *dev, uint8_t ring, struct wmac_desc *descs,
			       uint8_t *bufs, uint16_t count)
{
	struct wifi_mt7628_data *data = dev->data;
	struct wmac_rx_ring *rx = &data->rx[ring];

	rx->desc = wmac_uncached(descs, count * sizeof(*descs));
	rx->bufs = wmac_uncached(bufs, count * RX_BUF_SIZE);
	rx->count = count;
	rx->next = 0U;

	for (uint16_t i = 0U; i < count; i++) {
		rx->desc[i] = (struct wmac_desc){
			.buf = PHYS_ADDR(&rx->bufs[i * RX_BUF_SIZE]),
			.ctrl = FIELD_PREP(DESC_LEN, RX_BUF_SIZE),
		};
	}

	wmac_write(dev, HIF_RX_RING(ring) + RING_BASE, PHYS_ADDR(rx->desc));
	wmac_write(dev, HIF_RX_RING(ring) + RING_COUNT, count);
	wmac_write(dev, HIF_RX_RING(ring) + RING_CPU_IDX, count - 1U);
}

static void wmac_rx_frame(const struct device *dev, const uint8_t *buf, size_t len)
{
	uint32_t status0 = sys_get_le32(&buf[0]);
	uint32_t status1 = sys_get_le32(&buf[4]);
	uint32_t status2 = sys_get_le32(&buf[8]);
	size_t ofs = RX_STATUS_SIZE;
	char ssid[DOT11_SSID_MAX + 1] = {0};
	const uint8_t *frame;
	const uint8_t *ies;

	ARG_UNUSED(dev);

	if ((status2 & (RX_FRAME_BAD_FCS | RX_FRAME_TOO_LONG)) != 0U) {
		return;
	}

	len = MIN(len, FIELD_GET(RX_FRAME_LEN, status0));
	ofs += (status0 & RX_FRAME_GROUP_ADDR) != 0U ? RX_GROUP_ADDR_SIZE : 0U;
	ofs += (status0 & RX_FRAME_GROUP_KEY) != 0U ? RX_GROUP_KEY_SIZE : 0U;
	ofs += (status0 & RX_FRAME_GROUP_TIME) != 0U ? RX_GROUP_TIME_SIZE : 0U;
	ofs += (status0 & RX_FRAME_GROUP_PHY) != 0U ? RX_GROUP_PHY_SIZE : 0U;
	ofs += (status1 & RX_FRAME_PADDED) != 0U ? 2U : 0U;

	if (len < ofs + DOT11_BEACON_IES + 2U) {
		return;
	}

	frame = &buf[ofs];
	ies = &frame[DOT11_BEACON_IES];

	/* Nothing takes frames yet; beacons are only reported. */
	if (FIELD_GET(DOT11_FC_TYPE_SUBTYPE, frame[0]) == DOT11_FC_BEACON &&
	    ies[0] == DOT11_IE_SSID && ies[1] <= DOT11_SSID_MAX &&
	    ofs + DOT11_BEACON_IES + 2U + ies[1] <= len) {
		memcpy(ssid, &ies[2], ies[1]);
		LOG_DBG("Beacon %02x:%02x:%02x:%02x:%02x:%02x ch %u \"%s\"",
			frame[DOT11_ADDR3], frame[DOT11_ADDR3 + 1], frame[DOT11_ADDR3 + 2],
			frame[DOT11_ADDR3 + 3], frame[DOT11_ADDR3 + 4], frame[DOT11_ADDR3 + 5],
			(uint32_t)FIELD_GET(RX_FRAME_CHANNEL, status1) + 1U, ssid);
	}
}

static void wmac_rx_ring_process(const struct device *dev, uint8_t ring)
{
	struct wifi_mt7628_data *data = dev->data;
	struct wmac_rx_ring *rx = &data->rx[ring];
	bool partial = false;

	while ((rx->desc[rx->next].ctrl & DESC_DONE) != 0U) {
		uint32_t ctrl = rx->desc[rx->next].ctrl;
		const uint8_t *buf = &rx->bufs[rx->next * RX_BUF_SIZE];
		size_t len = FIELD_GET(DESC_LEN, ctrl);

		/* A frame that needs more than one buffer is dropped. */
		if (!partial && (ctrl & DESC_LAST) != 0U && len >= RX_EVENT_SIZE) {
			switch (FIELD_GET(RX_TYPE, sys_get_le32(buf))) {
			case RX_TYPE_EVENT:
				if (data->reply_seq != 0U && buf[RX_EVENT_SEQ] == data->reply_seq) {
					data->reply_seq = 0U;
					data->reply_status = len >= RX_EVENT_RESULT_SIZE
						? sys_get_le32(&buf[RX_EVENT_STATUS]) : 0U;
					k_sem_give(&data->mcu_reply);
				}
				break;
			case RX_TYPE_FRAME:
				wmac_rx_frame(dev, buf, len);
				break;
			default:
				break;
			}
		}

		partial = (ctrl & DESC_LAST) == 0U;

		rx->desc[rx->next].ctrl = FIELD_PREP(DESC_LEN, RX_BUF_SIZE);
		wmac_write(dev, HIF_RX_RING(ring) + RING_CPU_IDX, rx->next);
		rx->next = (rx->next + 1U) % rx->count;
	}
}

static void wmac_rx_thread(void *p1, void *p2, void *p3)
{
	const struct device *dev = p1;
	const struct wifi_mt7628_config *cfg = dev->config;
	struct wifi_mt7628_data *data = dev->data;
	unsigned int key;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		k_sem_take(&data->rx_pending, K_FOREVER);

		for (uint8_t ring = 0U; ring < RX_RINGS; ring++) {
			wmac_rx_ring_process(dev, ring);
		}

		key = irq_lock();
		sys_write32(sys_read32(cfg->base + HIF_INT_ENABLE) | HIF_INT_RX_ALL,
			    cfg->base + HIF_INT_ENABLE);
		irq_unlock(key);
	}
}

static void wifi_mt7628_isr(const struct device *dev)
{
	const struct wifi_mt7628_config *cfg = dev->config;
	struct wifi_mt7628_data *data = dev->data;
	uint32_t status = sys_read32(cfg->base + HIF_INT_STATUS);

	sys_write32(status, cfg->base + HIF_INT_STATUS);

	if (!data->started) {
		sys_write32(0U, cfg->base + HIF_INT_ENABLE);
		return;
	}

	if ((status & HIF_INT_RX_ALL) != 0U) {
		sys_write32(sys_read32(cfg->base + HIF_INT_ENABLE) & ~HIF_INT_RX_ALL,
			    cfg->base + HIF_INT_ENABLE);
		k_sem_give(&data->rx_pending);
	}
}

static bool wmac_mcu_tx_drained(const struct device *dev)
{
	struct wifi_mt7628_data *data = dev->data;

	return wmac_read(dev, HIF_TX_RING(TX_RING_MCU) + RING_DMA_IDX) == data->mcu_tx_next;
}

static int wmac_mcu_send(const struct device *dev, uint8_t cmd, uint8_t ext_cmd,
			 const void *payload, size_t len, bool wait_reply)
{
	struct wifi_mt7628_data *data = dev->data;
	struct wmac_desc *desc = (void *)KSEG1_ADDR(&mcu_tx_descs[data->mcu_tx_next]);
	uint8_t *msg = (void *)KSEG1_ADDR(mcu_tx_msg);
	size_t hdr = data->fw_up ? MSG_FW_HDR : MSG_ROM_HDR;

	if (hdr + len > MSG_MAX) {
		return -EMSGSIZE;
	}

	/* One message buffer: the previous message must have left it. */
	if (!WAIT_FOR(wmac_mcu_tx_drained(dev), MCU_DRAIN_TIMEOUT_US, k_busy_wait(10))) {
		LOG_ERR("MCU queue stuck");
		return -ETIMEDOUT;
	}

	data->seq = data->seq % MSG_SEQ_MAX + 1U;

	memset(msg, 0, hdr);
	sys_put_le16(hdr + len, &msg[MSG_LEN]);
	sys_put_le16(cmd == CMD_DOWNLOAD_DATA ? MSG_PORT_DATA : MSG_PORT_CMD, &msg[MSG_PORT]);
	msg[MSG_CMD] = cmd;
	msg[MSG_TYPE] = MSG_TYPE_CMD;
	msg[MSG_MODE] = MSG_MODE_NONE;
	msg[MSG_SEQ] = data->seq;

	if (cmd == CMD_EXTENDED) {
		msg[MSG_MODE] = MSG_MODE_SET;
		msg[MSG_EXT_CMD] = ext_cmd;
		msg[MSG_EXT_ACK] = 1U;
	}

	if (len > 0U) {
		memcpy(&msg[hdr], payload, len);
	}

	*desc = (struct wmac_desc){
		.buf = PHYS_ADDR(msg),
		.ctrl = FIELD_PREP(DESC_LEN, hdr + len) | DESC_LAST,
	};

	if (wait_reply) {
		k_sem_reset(&data->mcu_reply);
		data->reply_seq = data->seq;
	}

	data->mcu_tx_next = (data->mcu_tx_next + 1U) % MCU_TX_DESCS;
	wmac_write(dev, HIF_TX_RING(TX_RING_MCU) + RING_CPU_IDX, data->mcu_tx_next);

	if (wait_reply && k_sem_take(&data->mcu_reply, MCU_REPLY_TIMEOUT) != 0) {
		data->reply_seq = 0U;
		LOG_ERR("No reply to MCU command %02x/%02x", cmd, ext_cmd);
		return -ETIMEDOUT;
	}

	if (wait_reply && data->reply_status != 0U) {
		LOG_ERR("MCU command %02x/%02x failed (%08x)", cmd, ext_cmd, data->reply_status);
		return -EIO;
	}

	return 0;
}

static int wmac_cal_load(const struct device *dev)
{
	const struct wifi_mt7628_config *cfg = dev->config;
	struct wifi_mt7628_data *data = dev->data;
	int ret;

	if (!device_is_ready(cfg->flash)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->flash);
		return -ENODEV;
	}

	ret = flash_read(cfg->flash, cfg->cal_offset, data->cal, sizeof(data->cal));
	if (ret != 0) {
		LOG_ERR("Failed to read the calibration data (%d)", ret);
		return ret;
	}

	if (sys_get_le16(&data->cal[CAL_CHIP_ID]) != 0x7628U) {
		LOG_ERR("No calibration data (chip ID %04x)",
			sys_get_le16(&data->cal[CAL_CHIP_ID]));
		return -EINVAL;
	}

	memcpy(data->mac_addr, &data->cal[CAL_MAC_ADDR], sizeof(data->mac_addr));

	/* Two spatial streams unless the board wires a single antenna path */
	data->streams = 2U;
	if ((data->cal[CAL_ANTENNAS] & 0x0fU) == 1U || (data->cal[CAL_ANTENNAS] >> 4) == 1U) {
		data->streams = 1U;
	}

	return 0;
}

/* Abort whatever the transmit FIFO still holds from an earlier run. */
static void wmac_txfifo_reset(const struct device *dev)
{
	wmac_update(dev, TXFIFO_RESET,
		    TXFIFO_ABORT | TXFIFO_FLUSH | TXFIFO_ABORT_DONE | TXFIFO_FLUSH_DONE, 0U);

	wmac_update(dev, HIF_DMA_CFG, 0U, HIF_DMA_TX_EOF);
	wmac_update(dev, TXFIFO_RESET, 0U, TXFIFO_ABORT);
	(void)wmac_wait(dev, TXFIFO_RESET, TXFIFO_ABORT_DONE, TXFIFO_ABORT_DONE, STATE_TIMEOUT_US);

	wmac_update(dev, TXFIFO_RESET, 0U, TXFIFO_FLUSH);
	wmac_update(dev, HIF_DMA_CFG, 0U, HIF_DMA_SW_RESET);
	(void)wmac_wait(dev, TXFIFO_RESET, TXFIFO_FLUSH_DONE, TXFIFO_FLUSH_DONE, STATE_TIMEOUT_US);

	wmac_update(dev, TXFIFO_RESET, TXFIFO_ABORT | TXFIFO_FLUSH, 0U);
}

static void wmac_dma_setup(const struct device *dev)
{
	struct wifi_mt7628_data *data = dev->data;
	struct wmac_desc *tx;

	wmac_update(dev, HIF_DMA_CFG,
		    HIF_DMA_TX_EN | HIF_DMA_RX_EN | HIF_DMA_BURST | HIF_DMA_TX_WB_DONE, 0U);
	wmac_write(dev, HIF_DMA_IDX_RESET, UINT32_MAX);
	wmac_txfifo_reset(dev);

	tx = wmac_uncached(mcu_tx_descs, sizeof(mcu_tx_descs));
	(void)wmac_uncached(mcu_tx_msg, sizeof(mcu_tx_msg));
	for (uint16_t i = 0U; i < MCU_TX_DESCS; i++) {
		tx[i] = (struct wmac_desc){.ctrl = DESC_DONE};
	}

	data->mcu_tx_next = 0U;
	wmac_write(dev, HIF_TX_RING(TX_RING_MCU) + RING_BASE, PHYS_ADDR(tx));
	wmac_write(dev, HIF_TX_RING(TX_RING_MCU) + RING_COUNT, MCU_TX_DESCS);
	wmac_write(dev, HIF_TX_RING(TX_RING_MCU) + RING_CPU_IDX, 0U);

	wmac_rx_ring_setup(dev, RX_RING_DATA, data_rx_descs, data_rx_bufs, DATA_RX_DESCS);
	wmac_rx_ring_setup(dev, RX_RING_MCU, mcu_rx_descs, mcu_rx_bufs, MCU_RX_DESCS);

	wmac_write(dev, HIF_INT_DELAY, 0U);
	wmac_write(dev, HIF_DMA_CFG, HIF_DMA_CFG_DEFAULT);
}

static void wmac_dma_enable(const struct device *dev)
{
	wmac_update(dev, ARB_CTRL, ARB_CTRL_TX_HALT | ARB_CTRL_RX_HALT, 0U);
	wmac_write(dev, ARB_TX_ENABLE, UINT32_MAX);
	wmac_update(dev, ARB_RX_CTRL, 0U, ARB_RX_ENABLE);

	(void)wmac_wait(dev, HIF_DMA_CFG, HIF_DMA_TX_BUSY | HIF_DMA_RX_BUSY, 0U, 1000U);
	k_busy_wait(100);

	wmac_update(dev, HIF_DMA_CFG, 0U,
		    HIF_DMA_TX_EN | HIF_DMA_RX_EN | HIF_DMA_BURST | HIF_DMA_TX_WB_DONE);

	/* Clear the redirection the packet buffer keeps per station entry */
	for (uint32_t tag = 0U; tag < PSE_REDIRECT_TAGS; tag++) {
		wmac_write(dev, PSE_REDIRECT,
			   PSE_REDIRECT_BUSY | PSE_REDIRECT_WRITE |
				   FIELD_PREP(PSE_REDIRECT_TAG, tag));
		(void)wmac_wait(dev, PSE_REDIRECT, PSE_REDIRECT_BUSY, 0U, 5000U);
	}
}

static int wmac_fw_download(const struct device *dev, const uint8_t *image, size_t len)
{
	uint8_t req[12];
	int ret;

	sys_put_le32(FW_LOAD_ADDR, &req[0]);
	sys_put_le32(len, &req[4]);
	sys_put_le32(FW_DOWNLOAD_ACK, &req[8]);
	ret = wmac_mcu_send(dev, CMD_DOWNLOAD_BEGIN, 0U, req, 12U, true);
	if (ret != 0) {
		return ret;
	}

	while (len > 0U) {
		size_t part = MIN(len, MSG_MAX - MSG_FW_HDR);

		ret = wmac_mcu_send(dev, CMD_DOWNLOAD_DATA, 0U, image, part, false);
		if (ret != 0) {
			return ret;
		}

		image += part;
		len -= part;
	}

	sys_put_le32(1U, &req[0]);
	sys_put_le32(FW_LOAD_ADDR, &req[4]);

	return wmac_mcu_send(dev, CMD_FW_START, 0U, req, 8U, true);
}

static int wmac_fw_start(const struct device *dev)
{
	struct wifi_mt7628_data *data = dev->data;
	bool e1 = (wmac_read(dev, TOP_HW_VERSION) & 0xffffU) == HW_VERSION_E1;
	const uint8_t *image = e1 ? wmac_fw_e1 : wmac_fw_e2;
	size_t size = e1 ? sizeof(wmac_fw_e1) : sizeof(wmac_fw_e2);
	const uint8_t *trailer = image + size - FW_TRAILER_SIZE;
	size_t len = sys_get_le32(&trailer[FW_TRAILER_LEN]) + FW_TRAILER_EXTRA;
	int ret;

	if (len > size) {
		LOG_ERR("Invalid firmware image");
		return -EINVAL;
	}

	LOG_INF("Firmware %.*s, built %.*s", FW_TRAILER_DATE, trailer,
		FW_TRAILER_LEN - FW_TRAILER_DATE, &trailer[FW_TRAILER_DATE]);

	wmac_write(dev, ROM_DOWNLOAD_CTRL, ROM_DOWNLOAD_ENABLE);
	wmac_write(dev, ROM_DOWNLOAD_CTRL, ROM_DOWNLOAD_ENABLE);
	k_busy_wait(1);

	/* The scheduler is not set up yet: send everything on the MCU queue. */
	wmac_update(dev, SCH_CTRL, SCH_CTRL_FORCE_QUEUE,
		    SCH_CTRL_BYPASS | FIELD_PREP(SCH_CTRL_FORCE_QUEUE, TX_RING_MCU));

	if ((wmac_read(dev, TOP_BOOT_STATE) & TOP_BOOT_FW_UP) == 0U) {
		if (!wmac_wait(dev, TOP_BOOT_STATE, TOP_BOOT_ROM_IDLE | TOP_BOOT_FW_UP,
			       TOP_BOOT_ROM_IDLE, STATE_TIMEOUT_US)) {
			LOG_ERR("ROM code not ready");
			return -EIO;
		}

		LOG_DBG("Downloading %zu bytes", len);

		ret = wmac_fw_download(dev, image, len);
		if (ret != 0) {
			LOG_ERR("Firmware download failed (%d)", ret);
			return ret;
		}

		if (!wmac_wait(dev, TOP_BOOT_STATE, TOP_BOOT_FW_UP, TOP_BOOT_FW_UP,
			       STATE_TIMEOUT_US)) {
			LOG_ERR("Firmware did not start");
			return -EIO;
		}
	}

	wmac_update(dev, SCH_CTRL, SCH_CTRL_FORCE_QUEUE | SCH_CTRL_BYPASS, 0U);
	wmac_update(dev, SCH_CTRL, 0U, SCH_CTRL_RESET);
	wmac_update(dev, SCH_CTRL, SCH_CTRL_RESET, 0U);

	data->fw_up = true;

	return 0;
}

/* Split the packet buffer between the transmit queues. */
static void wmac_sched_setup(const struct device *dev)
{
	uint32_t total = FIELD_GET(PSE_HIF_QUOTA_MAX, wmac_read(dev, PSE_HIF_QUOTA));
	uint32_t reserved = 0U;

	wmac_write(dev, SCH_CTRL, 0U);
	wmac_write(dev, PSE_FREE_PRIO, PSE_FREE_PRIO_VALUE);

	ARRAY_FOR_EACH_PTR(wmac_sched_fixed, entry) {
		wmac_write(dev, entry->reg, entry->val);
	}

	ARRAY_FOR_EACH(wmac_queue_pages, queue) {
		if (wmac_queue_pages[queue] != 0U) {
			wmac_write(dev, SCH_QUEUE_PAGES(queue), wmac_queue_pages[queue]);
			reserved += wmac_queue_pages[queue];
		}
	}

	wmac_write(dev, SCH_TOTAL_PAGES, total | SCH_TOTAL_PAGES_MODE);
	wmac_write(dev, SCH_MAX_FRAME_PAGES, PAGES_FRAME);
	wmac_write(dev, SCH_SHARED_PAGES, total - reserved);
	wmac_write(dev, SCH_GROUP_PAGES(0), total);

	for (uint32_t i = 0U; i < 16U; i++) {
		wmac_write(dev, SCH_AIRTIME_LIMIT(i), 0xfffffU);
	}

	wmac_update(dev, SCH_CTRL, 0U, SCH_CTRL_ENABLE);
}

/* Hand the firmware its calibration bytes as (offset, value) entries. */
static int wmac_cal_send(const struct device *dev)
{
	static uint8_t req[4 + CAL_MSG_ENTRIES * 4];
	struct wifi_mt7628_data *data = dev->data;
	uint8_t *entry = &req[4];
	uint32_t entries = 0U;

	memset(req, 0, sizeof(req));

	ARRAY_FOR_EACH_PTR(wmac_cal_spans, span) {
		for (uint16_t ofs = span->first; ofs < span->first + span->count; ofs++) {
			sys_put_le16(ofs, entry);
			entry[2] = data->cal[ofs];
			entry += 4;
			entries++;
		}
	}

	__ASSERT_NO_MSG(entries <= CAL_MSG_ENTRIES);

	req[0] = 1U;
	req[1] = entries - 1U;

	return wmac_mcu_send(dev, CMD_EXTENDED, EXT_CMD_CAL_DATA, req, sizeof(req), true);
}

static void wmac_mac_halt(const struct device *dev, bool halt)
{
	if (halt) {
		wmac_update(dev, ARB_CTRL, 0U, ARB_CTRL_TX_HALT | ARB_CTRL_RX_HALT);
		wmac_write(dev, ARB_TX_ENABLE, 0U);
		wmac_update(dev, ARB_RX_CTRL, ARB_RX_ENABLE, 0U);
	} else {
		wmac_update(dev, ARB_CTRL, ARB_CTRL_TX_HALT | ARB_CTRL_RX_HALT, 0U);
		wmac_write(dev, ARB_TX_ENABLE, UINT32_MAX);
		wmac_update(dev, ARB_RX_CTRL, 0U, ARB_RX_ENABLE);
	}
}

static void wmac_sta_commit(const struct device *dev, uint8_t idx, uint32_t what)
{
	wmac_update(dev, STA_UPDATE, STA_UPDATE_INDEX, idx | what);
	(void)wmac_wait(dev, STA_UPDATE, STA_UPDATE_BUSY, 0U, 5000U);
}

/* The transmit record of a station may only change while data queues are held. */
static void wmac_sta_tx_info_clear(const struct device *dev, uint8_t idx, uint8_t first,
				   uint8_t last)
{
	wmac_update(dev, ARB_TX_DISABLE, 0U, ARB_TX_DATA);

	for (uint32_t word = first; word <= last; word++) {
		wmac_write(dev, STA_TX_INFO(idx) + word * 4U, 0U);
	}

	wmac_sta_commit(dev, idx, STA_UPDATE_TX_INFO);
	wmac_update(dev, ARB_TX_ENABLE, 0U, ARB_TX_DATA);
}

/* Empty a station entry and link it to its records in the packet buffer. */
static void wmac_sta_reset(const struct device *dev, uint8_t idx)
{
	uint32_t tx_info = (STA_TX_INFO(idx) - TABLE_WINDOW_START) / STA_PAGE_SIZE;
	uint32_t key = (STA_KEY(idx) - TABLE_WINDOW_START) / STA_PAGE_SIZE;
	uint32_t stat = (STA_STAT(idx) - TABLE_WINDOW_START) / STA_PAGE_SIZE;

	(void)wmac_wait(dev, STA_UPDATE, STA_UPDATE_BUSY, 0U, 5000U);

	wmac_write(dev, STA_ENTRY(idx) + 0x0, STA_W0_MATCH_A1 | STA_W0_MATCH_A2 | STA_W0_VALID);
	wmac_write(dev, STA_ENTRY(idx) + 0x4, 0U);
	wmac_write(dev, STA_ENTRY(idx) + 0x8, 0U);

	wmac_update(dev, STA_PSM_UNLOCK, 0U, STA_PSM_UNLOCK_EN);
	wmac_write(dev, STA_ENTRY(idx) + 0xc,
		   FIELD_PREP(STA_W3_TX_PAGE, tx_info) |
			   FIELD_PREP(STA_W3_TX_SLOT, idx % (STA_PAGE_SIZE / STA_TX_INFO_SIZE)) |
			   FIELD_PREP(STA_W3_STAT_PAGE, stat) | STA_W3_KEEP_PSM);
	wmac_write(dev, STA_ENTRY(idx) + 0x10,
		   FIELD_PREP(STA_W4_KEY_PAGE, key) |
			   FIELD_PREP(STA_W4_KEY_SLOT,
				      2U * (idx % (STA_PAGE_SIZE / STA_KEY_SIZE))) |
			   FIELD_PREP(STA_W4_STAT_SLOT, idx % (STA_PAGE_SIZE / STA_STAT_SIZE)));
	wmac_update(dev, STA_PSM_UNLOCK, STA_PSM_UNLOCK_EN, 0U);

	/* Block ack state, then the rate words */
	wmac_write(dev, STA_TX_INFO(idx) + 15U * 4U, 0U);
	wmac_sta_tx_info_clear(dev, idx, 2U, 4U);

	wmac_sta_commit(dev, idx, STA_UPDATE_RX_CLEAR);
	wmac_sta_commit(dev, idx, STA_UPDATE_TX_CLEAR);
	wmac_sta_commit(dev, idx, STA_UPDATE_ADM_CLEAR);
}

/* Give a station entry its peer address. */
static void wmac_sta_assign(const struct device *dev, uint8_t idx, const uint8_t *addr)
{
	(void)wmac_wait(dev, STA_UPDATE, STA_UPDATE_BUSY, 0U, 5000U);

	wmac_update(dev, STA_ENTRY(idx) + 0x0, 0U,
		    FIELD_PREP(STA_W0_ADDR_HI, sys_get_le16(&addr[4])));
	wmac_update(dev, STA_ENTRY(idx) + 0x4, 0U, sys_get_le32(&addr[0]));
	wmac_update(dev, STA_ENTRY(idx) + 0x8, 0U, STA_W2_ADMISSION);

	wmac_sta_tx_info_clear(dev, idx, 0U, STA_TX_INFO_SIZE / 4U - 1U);

	for (uint32_t ofs = 0U; ofs < STA_KEY_SIZE; ofs += 4U) {
		wmac_write(dev, STA_KEY(idx) + ofs, 0U);
	}

	for (uint32_t ofs = 0U; ofs < STA_STAT_SIZE; ofs += 4U) {
		wmac_write(dev, STA_STAT(idx) + ofs, 0U);
	}

	wmac_sta_commit(dev, idx, STA_UPDATE_ADM_CLEAR);
}

static void wmac_mac_setup(const struct device *dev)
{
	static const uint8_t broadcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
	struct wifi_mt7628_data *data = dev->data;
	uint32_t filter;

	ARRAY_FOR_EACH_PTR(wmac_mac_fixed, entry) {
		wmac_update(dev, entry->reg, entry->clear, entry->set);
	}

	wmac_update(dev, RMAC_STREAMS, RMAC_STREAMS_SMPS | RMAC_STREAMS_RX,
		    FIELD_PREP(RMAC_STREAMS_SMPS, 3) |
			    FIELD_PREP(RMAC_STREAMS_RX, BIT_MASK(data->streams)));
	wmac_update(dev, TMAC_CTRL, TMAC_CTRL_TX_STREAMS,
		    FIELD_PREP(TMAC_CTRL_TX_STREAMS, data->streams - 1U));

	wmac_write(dev, TABLE_WINDOW_SELECT, TABLE_WINDOW_TARGET);
	for (uint32_t idx = 0U; idx < STA_COUNT; idx++) {
		wmac_sta_reset(dev, idx);
	}

	wmac_sta_assign(dev, STA_BROADCAST, broadcast);

	/* Take beacons and broadcasts of any network, but no control frames. */
	filter = wmac_read(dev, RMAC_FILTER);
	filter &= ~(RMAC_DROP_STBC_MULTI | RMAC_DROP_PROBE_REQ | RMAC_DROP_MCAST |
		    RMAC_DROP_BCAST | RMAC_DROP_MCAST_MISS | RMAC_DROP_A2_BSSID |
		    RMAC_DROP_BEACON | RMAC_DROP_REPORT | RMAC_DROP_DUPLICATE |
		    RMAC_DROP_OTHER_BSS | RMAC_DROP_CTL_UNKNOWN);
	filter |= RMAC_DROP_BAD_FCS | RMAC_DROP_A3_ADDR | RMAC_DROP_A3_BSSID |
		  RMAC_DROP_CTL_OTHER | RMAC_DROP_CTS | RMAC_DROP_RTS | RMAC_DROP_OTHER_TIM |
		  RMAC_DROP_NDPA;
	wmac_write(dev, RMAC_FILTER, filter);

	wmac_write(dev, RMAC_OWN_ADDR_LO(0), sys_get_le32(&data->mac_addr[0]));
	wmac_write(dev, RMAC_OWN_ADDR_HI(0),
		   sys_get_le16(&data->mac_addr[4]) | RMAC_OWN_ADDR_VALID);
}

/* Highest power the calibration data allows, in half dBm */
static uint8_t wmac_cal_max_power(const struct device *dev)
{
	struct wifi_mt7628_data *data = dev->data;
	int32_t power = data->cal[CAL_TARGET_PWR] & CAL_PWR_VALUE;
	int32_t boost = 0;

	if ((data->cal[CAL_TARGET_PWR] & CAL_TARGET_NEGATIVE) != 0U) {
		power = -power;
	}

	for (size_t i = 0U; i < CAL_RATE_PWR_LEN; i++) {
		uint8_t delta = data->cal[CAL_RATE_PWR + i];

		if ((delta & (CAL_PWR_VALID | CAL_PWR_POSITIVE)) ==
		    (CAL_PWR_VALID | CAL_PWR_POSITIVE)) {
			boost = MAX(boost, (int32_t)(delta & CAL_PWR_VALUE));
		}
	}

	return CLAMP(power + boost, 0, 127);
}

/* Tune to a 20 MHz channel of the 2.4 GHz band. */
static int wmac_set_channel(const struct device *dev, uint8_t channel)
{
	struct wifi_mt7628_data *data = dev->data;
	uint8_t chan_req[CHAN_REQ_SIZE] = {0};
	uint8_t power_req[POWER_REQ_SIZE] = {0};
	uint8_t *next = &power_req[1];
	int ret;

	chan_req[CHAN_REQ_PRIMARY] = channel;
	chan_req[CHAN_REQ_CENTER] = channel;
	chan_req[CHAN_REQ_TX_STREAMS] = data->streams;
	chan_req[CHAN_REQ_RX_STREAMS] = data->streams;
	memset(&chan_req[CHAN_REQ_POWER], wmac_cal_max_power(dev), CHAN_REQ_POWER_LEN);

	power_req[0] = channel;
	ARRAY_FOR_EACH_PTR(wmac_power_spans, span) {
		memcpy(next, &data->cal[span->first], span->count);
		next += span->count;
	}

	wmac_mac_halt(dev, true);
	wmac_update(dev, AGG_BANDWIDTH, AGG_BANDWIDTH_MODE, 0U);

	ret = wmac_mcu_send(dev, CMD_EXTENDED, EXT_CMD_CHANNEL, chan_req, sizeof(chan_req), true);
	if (ret == 0) {
		ret = wmac_mcu_send(dev, CMD_EXTENDED, EXT_CMD_TX_POWER, power_req,
				    sizeof(power_req), true);
	}

	if (ret == 0) {
		wmac_write(dev, RMAC_CHANNEL, (channel - 1U) << 1);
		wmac_write(dev, TMAC_TIMEOUT_CCK, TMAC_TIMEOUT(231U, 48U));
		wmac_write(dev, TMAC_TIMEOUT_OFDM, TMAC_TIMEOUT(60U, 24U));
		wmac_write(dev, TMAC_IFS, TMAC_IFS_VALUE(360U, 2U, SIFS_TIME_US, SLOT_TIME_US));
	}

	wmac_mac_halt(dev, false);

	return ret;
}

static int wifi_mt7628_init(const struct device *dev)
{
	const struct wifi_mt7628_config *cfg = dev->config;
	struct wifi_mt7628_data *data = dev->data;
	int ret;

	LOG_INF("ASIC revision %04x%04x", wmac_read(dev, TOP_CHIP_ID) & 0xffffU,
		wmac_read(dev, TOP_HW_VERSION) & 0xffffU);

	k_sem_init(&data->rx_pending, 0, 1);
	k_sem_init(&data->mcu_reply, 0, 1);

	wmac_write(dev, HIF_INT_ENABLE, 0U);
	wmac_write(dev, HIF_INT_STATUS, UINT32_MAX);

	ret = wmac_cal_load(dev);
	if (ret != 0) {
		return ret;
	}

	wmac_dma_setup(dev);
	wmac_dma_enable(dev);

	k_thread_create(&data->rx_thread, data->rx_stack, K_KERNEL_STACK_SIZEOF(data->rx_stack),
			wmac_rx_thread, (void *)dev, NULL, NULL, RX_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&data->rx_thread, "wifi_mt7628_rx");

	data->started = true;
	cfg->irq_config();
	wmac_write(dev, HIF_INT_ENABLE, HIF_INT_RX_ALL);

	ret = wmac_fw_start(dev);
	if (ret != 0) {
		return ret;
	}

	wmac_sched_setup(dev);

	ret = wmac_cal_send(dev);
	if (ret != 0) {
		LOG_ERR("Failed to send the calibration data (%d)", ret);
		return ret;
	}

	wmac_mac_setup(dev);

	ret = wmac_set_channel(dev, DEFAULT_CHANNEL);
	if (ret != 0) {
		LOG_ERR("Failed to set the channel (%d)", ret);
		return ret;
	}

	LOG_INF("MAC address %02x:%02x:%02x:%02x:%02x:%02x", data->mac_addr[0], data->mac_addr[1],
		data->mac_addr[2], data->mac_addr[3], data->mac_addr[4], data->mac_addr[5]);

	return 0;
}

#define WIFI_MT7628_CAL(n) DT_INST_PHANDLE(n, calibration_partition)

#define WIFI_MT7628_INIT(n)                                                                        \
	static void wifi_mt7628_irq_config_##n(void)                                               \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), 0, wifi_mt7628_isr, DEVICE_DT_INST_GET(n), 0);        \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
                                                                                                   \
	static const struct wifi_mt7628_config wifi_mt7628_config_##n = {                          \
		.base = DT_INST_REG_ADDR(n),                                                       \
		.flash = DEVICE_DT_GET(DT_MTD_FROM_FIXED_PARTITION(WIFI_MT7628_CAL(n))),           \
		.cal_offset = DT_REG_ADDR(WIFI_MT7628_CAL(n)),                                     \
		.irq_config = wifi_mt7628_irq_config_##n,                                          \
	};                                                                                         \
                                                                                                   \
	static struct wifi_mt7628_data wifi_mt7628_data_##n;                                       \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, wifi_mt7628_init, NULL, &wifi_mt7628_data_##n,                    \
			      &wifi_mt7628_config_##n, POST_KERNEL, CONFIG_WIFI_INIT_PRIORITY,     \
			      NULL);

DT_INST_FOREACH_STATUS_OKAY(WIFI_MT7628_INIT)
