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
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(wifi_mt7628, CONFIG_WIFI_LOG_LEVEL);

/* Chip identification and boot state */
#define TOP_HW_VERSION    0x1000
#define TOP_CHIP_ID       0x1008
#define TOP_BOOT_STATE    0x1134
#define TOP_BOOT_ROM_IDLE BIT(0)
#define TOP_BOOT_FW_UP    BIT(1)

/*
 * Only the first megabyte of the chip is mapped. A register above it is
 * reached by pointing this window at its 512 KiB block.
 */
#define WINDOW_SELECT 0x2504
#define WINDOW_START  0x80000
#define WINDOW_SIZE   0x80000
#define DIRECT_LIMIT  0x100000

/* Host interface */
#define HIF_INT_STATUS      0x4200
#define HIF_INT_ENABLE      0x4204
#define HIF_DMA_CFG         0x4208
#define HIF_DMA_TX_EN       BIT(0)
#define HIF_DMA_TX_BUSY     BIT(1)
#define HIF_DMA_RX_EN       BIT(2)
#define HIF_DMA_RX_BUSY     BIT(3)
#define HIF_DMA_BURST       GENMASK(5, 4)
#define HIF_DMA_TX_WB_DONE  BIT(6)
#define HIF_DMA_SW_RESET    BIT(24)
#define HIF_DMA_TX_EOF      BIT(25)
#define HIF_DMA_CFG_DEFAULT 0x52000850
#define HIF_DMA_IDX_RESET   0x420c
#define HIF_INT_DELAY       0x4210

/* Four registers per ring: descriptor base, count, CPU index, DMA index */
#define HIF_TX_RING(n) (0x4300 + (n) * 0x10)
#define HIF_RX_RING(n) (0x4400 + (n) * 0x10)
#define RING_BASE      0x0
#define RING_COUNT     0x4
#define RING_CPU_IDX   0x8
#define RING_DMA_IDX   0xc

/* Transmit scheduler of the host interface */
#define SCH_AIRTIME_LIMIT(n) (0x4500 + (n) * 4)
#define SCH_QUEUE_PAGES(n)   (0x4540 + (n) * 4)
#define SCH_QUEUE_PRIO_LO    0x4580
#define SCH_QUEUE_PRIO_HI    0x4584
#define SCH_TOTAL_PAGES      0x4588
#define SCH_TOTAL_PAGES_MODE (2U << 28)
#define SCH_MAX_FRAME_PAGES  0x458c
#define SCH_CTRL             0x4594
#define SCH_CTRL_FORCE_QUEUE GENMASK(4, 0)
#define SCH_CTRL_BYPASS      BIT(5)
#define SCH_CTRL_ENABLE      BIT(6)
#define SCH_CTRL_RESET       BIT(8)
#define SCH_GROUP_PAGES(n)   (0x4598 + (n) * 4)
#define SCH_GROUP_QUEUES(n)  (0x45b0 + (n) * 4)
#define SCH_HIGH_PRIO_LO     0x45bc
#define SCH_HIGH_PRIO_HI     0x45c0
#define SCH_PRIO_MASK        0x45c4
#define SCH_SHARED_PAGES     0x45c8

/* Packet buffer engine */
#define PSE_HIF_QUOTA       0x8120
#define PSE_HIF_QUOTA_MAX   GENMASK(27, 16)
#define PSE_FREE_PRIO       0x8138
#define PSE_FREE_PRIO_VALUE ((7U << 0) | (6U << 3) | (4U << 12))
#define PSE_REDIRECT        0x8194
#define PSE_REDIRECT_TAG    GENMASK(15, 8)
#define PSE_REDIRECT_WRITE  BIT(16)
#define PSE_REDIRECT_BUSY   BIT(31)
#define PSE_REDIRECT_TAGS   128

/* MAC arbiter */
#define ARB_RX_CTRL      0x21470
#define ARB_RX_ENABLE    BIT(0)
#define ARB_CTRL         0x21480
#define ARB_CTRL_TX_HALT BIT(8)
#define ARB_CTRL_RX_HALT BIT(9)
#define ARB_TX_ENABLE    0x21500

/* Registers behind the window */
#define ROM_DOWNLOAD_CTRL     0x50012498
#define ROM_DOWNLOAD_ENABLE   0x5
#define TXFIFO_RESET          0x800c0070
#define TXFIFO_ABORT          BIT(16)
#define TXFIFO_FLUSH          BIT(17)
#define TXFIFO_ABORT_DONE     BIT(20)
#define TXFIFO_FLUSH_DONE     BIT(21)

#define HW_VERSION_E1 0x8a00

#define TX_RING_MCU  5
#define RX_RING_DATA 0
#define RX_RING_MCU  1
#define RX_RINGS     2

/* Second word of a DMA descriptor */
#define DESC_LEN  GENMASK(29, 16)
#define DESC_LAST BIT(30)
#define DESC_DONE BIT(31)

/* A received buffer starts with its length and, in the top bits, its type */
#define RX_TYPE       GENMASK(31, 29)
#define RX_TYPE_EVENT 7
#define RX_EVENT_SEQ  5
#define RX_EVENT_SIZE 12

/*
 * MCU message: an 8 byte header, 4 more bytes when it goes to the ROM code
 * and 24 more when it goes to the firmware. An extended command travels
 * under one common command ID with its own ID at offset 9.
 */
#define MSG_LEN         0
#define MSG_PORT        2
#define MSG_CMD         4
#define MSG_TYPE        5
#define MSG_MODE        6
#define MSG_SEQ         7
#define MSG_EXT_CMD     9
#define MSG_EXT_ACK     11
#define MSG_ROM_HDR     12
#define MSG_FW_HDR      32
#define MSG_MAX         4096
#define MSG_TYPE_CMD    0xa0
#define MSG_PORT_CMD    0x8000
#define MSG_PORT_DATA   0xc000
#define MSG_MODE_SET    1
#define MSG_MODE_NONE   3
#define MSG_SEQ_MAX     15

#define CMD_DOWNLOAD_BEGIN 0x01
#define CMD_FW_START       0x02
#define CMD_EXTENDED       0xed
#define CMD_DOWNLOAD_DATA  0xee
#define EXT_CMD_CAL_DATA   0x21

#define FW_LOAD_ADDR      0x100000
#define FW_DOWNLOAD_ACK   BIT(31)
#define FW_TRAILER_SIZE   29
#define FW_TRAILER_DATE   10
#define FW_TRAILER_LEN    25
#define FW_TRAILER_EXTRA  4

/* Calibration data layout */
#define CAL_SIZE        1024
#define CAL_CHIP_ID     0x000
#define CAL_MAC_ADDR    0x004
#define CAL_MSG_ENTRIES 255

#define MCU_TX_DESCS  32
#define MCU_RX_DESCS  16
#define DATA_RX_DESCS 32
#define RX_BUF_SIZE   2048

#define MCU_REPLY_TIMEOUT_US 3000000
#define STATE_TIMEOUT_US     500000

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
};

struct wifi_mt7628_data {
	struct wmac_rx_ring rx[RX_RINGS];
	uint16_t mcu_tx_next;
	uint8_t seq;
	bool fw_up;
	uint8_t cal[CAL_SIZE];
	uint8_t mac_addr[6];
};

struct wmac_reg_val {
	uint16_t reg;
	uint32_t val;
};

struct wmac_cal_span {
	uint16_t first;
	uint16_t count;
};

static const uint8_t wmac_fw_e1[] = {
#include <mt7628_e1.bin.inc>
};

static const uint8_t wmac_fw_e2[] = {
#include <mt7628_e2.bin.inc>
};

/* Parts of the calibration data the firmware takes */
static const struct wmac_cal_span wmac_cal_spans[] = {
	{0x024, 2},  {0x034, 4},  {0x039, 1},  {0x03b, 1}, {0x042, 2},
	{0x048, 1},  {0x050, 1},  {0x053, 15}, {0x09e, 16}, {0x0c0, 23},
	{0x0f2, 1},  {0x0f4, 7},  {0x12e, 1},  {0x130, 16},
};

/* Scheduler settings that do not depend on the size of the packet buffer */
static const struct wmac_reg_val wmac_sched_fixed[] = {
	{SCH_HIGH_PRIO_LO, 0x55555553},  {SCH_HIGH_PRIO_HI, 0x78555555},
	{SCH_QUEUE_PRIO_LO, 0x2b1a096e}, {SCH_QUEUE_PRIO_HI, 0x785f4d3c},
	{SCH_PRIO_MASK, 0xffffffff},     {SCH_GROUP_QUEUES(0), 0xffff},
};

/* Pages of 128 bytes that each transmit queue may hold */
#define PAGES_FRAME  32
#define PAGES_BEACON 120
#define PAGES_MCAST  56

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

/* Take every pending buffer off the receive rings and look for the reply. */
static bool wmac_mcu_reply_seen(const struct device *dev, uint8_t seq)
{
	struct wifi_mt7628_data *data = dev->data;
	bool seen = false;

	ARRAY_FOR_EACH_PTR(data->rx, rx) {
		uint8_t ring = rx - data->rx;

		while ((rx->desc[rx->next].ctrl & DESC_DONE) != 0U) {
			const uint8_t *buf = &rx->bufs[rx->next * RX_BUF_SIZE];
			size_t len = FIELD_GET(DESC_LEN, rx->desc[rx->next].ctrl);

			if (len >= RX_EVENT_SIZE &&
			    FIELD_GET(RX_TYPE, sys_get_le32(buf)) == RX_TYPE_EVENT &&
			    buf[RX_EVENT_SEQ] == seq) {
				seen = true;
			}

			rx->desc[rx->next].ctrl = FIELD_PREP(DESC_LEN, RX_BUF_SIZE);
			wmac_write(dev, HIF_RX_RING(ring) + RING_CPU_IDX, rx->next);
			rx->next = (rx->next + 1U) % rx->count;
		}
	}

	return seen;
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
	if (!WAIT_FOR(wmac_mcu_tx_drained(dev), MCU_REPLY_TIMEOUT_US, k_busy_wait(10))) {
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

	data->mcu_tx_next = (data->mcu_tx_next + 1U) % MCU_TX_DESCS;
	wmac_write(dev, HIF_TX_RING(TX_RING_MCU) + RING_CPU_IDX, data->mcu_tx_next);

	if (wait_reply && !WAIT_FOR(wmac_mcu_reply_seen(dev, data->seq), MCU_REPLY_TIMEOUT_US,
				    k_busy_wait(50))) {
		LOG_ERR("No reply to MCU command %02x/%02x", cmd, ext_cmd);
		return -ETIMEDOUT;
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
		LOG_ERR("No calibration data (chip ID %04x)", sys_get_le16(&data->cal[CAL_CHIP_ID]));
		return -EINVAL;
	}

	memcpy(data->mac_addr, &data->cal[CAL_MAC_ADDR], sizeof(data->mac_addr));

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

static int wifi_mt7628_init(const struct device *dev)
{
	struct wifi_mt7628_data *data = dev->data;
	int ret;

	LOG_INF("ASIC revision %04x%04x", wmac_read(dev, TOP_CHIP_ID) & 0xffffU,
		wmac_read(dev, TOP_HW_VERSION) & 0xffffU);

	wmac_write(dev, HIF_INT_ENABLE, 0U);
	wmac_write(dev, HIF_INT_STATUS, UINT32_MAX);

	ret = wmac_cal_load(dev);
	if (ret != 0) {
		return ret;
	}

	wmac_dma_setup(dev);
	wmac_dma_enable(dev);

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

	LOG_INF("MAC address %02x:%02x:%02x:%02x:%02x:%02x", data->mac_addr[0], data->mac_addr[1],
		data->mac_addr[2], data->mac_addr[3], data->mac_addr[4], data->mac_addr[5]);

	return 0;
}

#define WIFI_MT7628_CAL(n) DT_INST_PHANDLE(n, calibration_partition)

#define WIFI_MT7628_INIT(n)                                                                        \
	static const struct wifi_mt7628_config wifi_mt7628_config_##n = {                          \
		.base = DT_INST_REG_ADDR(n),                                                       \
		.flash = DEVICE_DT_GET(DT_MTD_FROM_FIXED_PARTITION(WIFI_MT7628_CAL(n))),           \
		.cal_offset = DT_REG_ADDR(WIFI_MT7628_CAL(n)),                                     \
	};                                                                                         \
                                                                                                   \
	static struct wifi_mt7628_data wifi_mt7628_data_##n;                                       \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, wifi_mt7628_init, NULL, &wifi_mt7628_data_##n,                    \
			      &wifi_mt7628_config_##n, POST_KERNEL, CONFIG_WIFI_INIT_PRIORITY,     \
			      NULL);

DT_INST_FOREACH_STATUS_OKAY(WIFI_MT7628_INIT)
