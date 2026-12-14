/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT mediatek_mt7628_eth

#include <soc.h>
#include <zephyr/cache.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/phy.h>
#if defined(CONFIG_PINCTRL)
#include <zephyr/drivers/pinctrl.h>
#endif

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(eth_mt7628, CONFIG_ETHERNET_LOG_LEVEL);

/*
 * The PDMA reads and writes the network buffers in place. It puts a whole
 * frame into the single buffer of a receive descriptor, so a buffer must hold
 * the longest frame the switch forwards, and the buffers are invalidated
 * around the transfer, so they must not share cache lines with anything else.
 * Variable size buffers keep their reference count next to the data.
 */
#if defined(CONFIG_NET_BUF_VARIABLE_DATA_SIZE)
#error "CONFIG_NET_BUF_VARIABLE_DATA_SIZE=y is not supported"
#endif

#define RX_FRAG_SIZE CONFIG_NET_BUF_DATA_SIZE

/* Longest frame the switch forwards, see ESW_SGC */
#define ESW_MAX_FRAME_SIZE 1536

BUILD_ASSERT(RX_FRAG_SIZE >= ESW_MAX_FRAME_SIZE,
	     "CONFIG_NET_BUF_DATA_SIZE must hold a " STRINGIFY(ESW_MAX_FRAME_SIZE) " byte frame");
BUILD_ASSERT(RX_FRAG_SIZE % CONFIG_DCACHE_LINE_SIZE == 0 &&
		     CONFIG_NET_BUF_ALIGNMENT % CONFIG_DCACHE_LINE_SIZE == 0,
	     "Network buffers must start and end on cache line boundaries");
BUILD_ASSERT(CONFIG_NET_BUF_RX_COUNT > CONFIG_ETH_MT7628_RX_RING_SIZE,
	     "CONFIG_NET_BUF_RX_COUNT must exceed CONFIG_ETH_MT7628_RX_RING_SIZE");

/* Frame engine: PDMA ring 0 */
#define FE_TX_BASE_PTR0 0x800
#define FE_TX_MAX_CNT0  0x804
#define FE_TX_CTX_IDX0  0x808
#define FE_TX_DTX_IDX0  0x80c
#define FE_RX_BASE_PTR0 0x900
#define FE_RX_MAX_CNT0  0x904
#define FE_RX_CALC_IDX0 0x908
#define FE_RX_DRX_IDX0  0x90c

/* Frame engine: PDMA control */
#define FE_PDMA_GLO_CFG             0xa04
#define FE_PDMA_GLO_CFG_TX_DMA_EN   BIT(0)
#define FE_PDMA_GLO_CFG_TX_DMA_BUSY BIT(1)
#define FE_PDMA_GLO_CFG_RX_DMA_EN   BIT(2)
#define FE_PDMA_GLO_CFG_RX_DMA_BUSY BIT(3)
#define FE_PDMA_GLO_CFG_TX_WB_DDONE BIT(6)
#define FE_PDMA_GLO_CFG_HDR_SEG_LEN GENMASK(29, 16)
#define FE_PDMA_RST_IDX             0xa08
#define FE_PDMA_RST_IDX_DTX0        BIT(0)
#define FE_PDMA_RST_IDX_DRX0        BIT(16)
#define FE_DLY_INT_CFG              0xa0c
#define FE_INT_STATUS               0xa20
#define FE_INT_MASK                 0xa28
#define FE_INT_TX_DONE0             BIT(0)
#define FE_INT_RX_DONE0             BIT(16)

/* Frame engine: switch DMA */
#define FE_SDM_MAC_ADRL 0xc0c
#define FE_SDM_MAC_ADRH 0xc10

/* Ethernet switch */
#define ESW_FCT0     0x08
#define ESW_PFC1     0x14
#define ESW_FPA      0x84
#define ESW_SOCPC    0x8c
#define ESW_POC0     0x90
#define ESW_POC2     0x98
#define ESW_SGC      0x9c
#define ESW_FPA1     0xc8
#define ESW_FCT2     0xcc
#define ESW_SGC2     0xe4
#define ESW_BMU_CTRL 0x110

/* System controller reset control */
#define RSTCTL_ETH_RST  BIT(23)
#define RSTCTL_EPHY_RST BIT(24)

/* PDMA descriptor */
#define DESC_D2_DDONE        BIT(31)
#define DESC_D2_LS0          BIT(30)
#define DESC_D2_PLEN0        GENMASK(29, 16)
#define DESC_D2_LS1          BIT(14)
#define DESC_D2_PLEN1        GENMASK(13, 0)
#define DESC_D4_TX_PN        GENMASK(26, 24)
#define DESC_D4_TX_PN_SWITCH 1

#define DESC_D1 0x0
#define DESC_D2 0x4
#define DESC_D3 0x8
#define DESC_D4 0xc

#define DMA_STOP_TIMEOUT_US 100000

/*
 * Time for the oldest frame in the transmit ring to be sent and its
 * descriptor to be handed back, even at 10 Mbit/s.
 */
#define TX_AVAIL_WAIT K_MSEC(100)

struct mt7628_desc {
	uint32_t d[4];
};

struct eth_mt7628_config {
	mem_addr_t fe;
	mem_addr_t esw;
	mem_addr_t rstctl;
	struct mt7628_desc *tx_ring;
	struct mt7628_desc *rx_ring;
	const struct device *phy_dev;
	struct net_eth_mac_config mac_cfg;
	void (*irq_config)(const struct device *dev);
#if defined(CONFIG_PINCTRL)
	const struct pinctrl_dev_config *pincfg;
#endif
};

struct eth_mt7628_data {
	struct net_if *iface;
	struct k_sem rx_sem;
	/*
	 * Free transmit descriptors. One always stays free: with every
	 * descriptor in use the ring would look empty to the PDMA.
	 */
	struct k_sem tx_free;
	/* Buffer the PDMA fills through each receive descriptor */
	struct net_buf *rx_frags[CONFIG_ETH_MT7628_RX_RING_SIZE];
	/* Packet whose last fragment each transmit descriptor carries */
	struct net_pkt *tx_pkts[CONFIG_ETH_MT7628_TX_RING_SIZE];
	uint16_t rx_idx;
	uint16_t tx_head;
	uint16_t tx_tail;
	uint8_t mac_addr[NET_ETH_ADDR_LEN];

	K_KERNEL_STACK_MEMBER(rx_stack, CONFIG_ETH_MT7628_RX_THREAD_STACK_SIZE);
	struct k_thread rx_thread;
};

static inline uint32_t fe_read(const struct device *dev, uint32_t reg)
{
	const struct eth_mt7628_config *cfg = dev->config;

	return sys_read32(cfg->fe + reg);
}

static inline void fe_write(const struct device *dev, uint32_t reg, uint32_t val)
{
	const struct eth_mt7628_config *cfg = dev->config;

	sys_write32(val, cfg->fe + reg);
}

static inline void esw_write(const struct device *dev, uint32_t reg, uint32_t val)
{
	const struct eth_mt7628_config *cfg = dev->config;

	sys_write32(val, cfg->esw + reg);
}

/* The descriptors are shared with the PDMA, so they are accessed uncached. */
static inline mem_addr_t desc_addr(const struct mt7628_desc *ring, uint16_t idx)
{
	return KSEG1_ADDR(&ring[idx]);
}

static inline uint32_t desc_read(const struct mt7628_desc *ring, uint16_t idx, uint32_t field)
{
	return sys_read32(desc_addr(ring, idx) + field);
}

static inline void desc_write(const struct mt7628_desc *ring, uint16_t idx, uint32_t field,
			      uint32_t val)
{
	sys_write32(val, desc_addr(ring, idx) + field);
}

/* Release the frames whose descriptors the PDMA has handed back. */
static void eth_mt7628_tx_release(const struct device *dev)
{
	const struct eth_mt7628_config *cfg = dev->config;
	struct eth_mt7628_data *data = dev->data;
	uint16_t idx = data->tx_tail;

	while (idx != data->tx_head) {
		if ((desc_read(cfg->tx_ring, idx, DESC_D2) & DESC_D2_DDONE) == 0U) {
			break;
		}

		if (data->tx_pkts[idx] != NULL) {
			net_pkt_unref(data->tx_pkts[idx]);
			data->tx_pkts[idx] = NULL;
		}

		idx = (idx + 1U) % CONFIG_ETH_MT7628_TX_RING_SIZE;
		k_sem_give(&data->tx_free);
	}

	data->tx_tail = idx;
}

static int eth_mt7628_send(const struct device *dev, struct net_pkt *pkt)
{
	const struct eth_mt7628_config *cfg = dev->config;
	struct eth_mt7628_data *data = dev->data;
	uint16_t nfrags = 0;
	uint16_t ndescs;
	uint16_t idx;
	uint16_t i;
	uint32_t d2 = 0;
	bool second = false;

	/* A descriptor carries two fragments; empty ones are left out. */
	NET_PKT_FRAG_FOR_EACH(pkt, frag) {
		if (frag->len > 0U) {
			nfrags++;
		}
	}

	ndescs = DIV_ROUND_UP(nfrags, 2U);
	if (ndescs == 0U || ndescs >= CONFIG_ETH_MT7628_TX_RING_SIZE) {
		return -EMSGSIZE;
	}

	for (i = 0; i < ndescs; i++) {
		if (k_sem_take(&data->tx_free, TX_AVAIL_WAIT) != 0) {
			break;
		}
	}

	if (i < ndescs) {
		LOG_ERR("Transmit ring stalled");
		for (; i > 0U; i--) {
			k_sem_give(&data->tx_free);
		}
		return -ETIMEDOUT;
	}

	idx = data->tx_head;
	NET_PKT_FRAG_FOR_EACH(pkt, frag) {
		if (frag->len == 0U) {
			continue;
		}

		sys_cache_data_flush_range(frag->data, frag->len);
		nfrags--;

		if (!second) {
			desc_write(cfg->tx_ring, idx, DESC_D1, PHYS_ADDR(frag->data));
			d2 = FIELD_PREP(DESC_D2_PLEN0, frag->len);
			if (nfrags == 0U) {
				d2 |= DESC_D2_LS0;
			}
		} else {
			desc_write(cfg->tx_ring, idx, DESC_D3, PHYS_ADDR(frag->data));
			d2 |= FIELD_PREP(DESC_D2_PLEN1, frag->len);
			if (nfrags == 0U) {
				d2 |= DESC_D2_LS1;
			}
		}

		if (second || nfrags == 0U) {
			if (nfrags == 0U) {
				data->tx_pkts[idx] = pkt;
			}

			desc_write(cfg->tx_ring, idx, DESC_D4,
				   FIELD_PREP(DESC_D4_TX_PN, DESC_D4_TX_PN_SWITCH));
			desc_write(cfg->tx_ring, idx, DESC_D2, d2);
			idx = (idx + 1U) % CONFIG_ETH_MT7628_TX_RING_SIZE;
		}

		second = !second;
	}

	/* The fragments stay in place until the PDMA hands the descriptors back. */
	net_pkt_ref(pkt);
	data->tx_head = idx;
	barrier_dmem_fence_full();
	fe_write(dev, FE_TX_CTX_IDX0, idx);

	return 0;
}

static void eth_mt7628_rx_arm(const struct device *dev, uint16_t idx, struct net_buf *frag)
{
	const struct eth_mt7628_config *cfg = dev->config;
	struct eth_mt7628_data *data = dev->data;

	data->rx_frags[idx] = frag;

	/* Drop any line of the buffer held by the cache before the PDMA fills it. */
	sys_cache_data_invd_range(frag->data, frag->size);

	desc_write(cfg->rx_ring, idx, DESC_D1, PHYS_ADDR(frag->data));
	desc_write(cfg->rx_ring, idx, DESC_D3, 0);
	desc_write(cfg->rx_ring, idx, DESC_D4, 0);
	desc_write(cfg->rx_ring, idx, DESC_D2, DESC_D2_LS0);
}

static int eth_mt7628_rx_one(const struct device *dev)
{
	const struct eth_mt7628_config *cfg = dev->config;
	struct eth_mt7628_data *data = dev->data;
	uint16_t idx = data->rx_idx;
	struct net_buf *frag = data->rx_frags[idx];
	struct net_buf *next;
	struct net_pkt *pkt;
	uint32_t d2;
	size_t len;

	d2 = desc_read(cfg->rx_ring, idx, DESC_D2);
	if ((d2 & DESC_D2_DDONE) == 0U) {
		return -EAGAIN;
	}

	len = FIELD_GET(DESC_D2_PLEN0, d2);
	if (len == 0U || len > frag->size) {
		LOG_ERR("Invalid frame length %zu", len);
		goto rearm;
	}

	/* Without a packet and a replacement buffer the frame is dropped in place. */
	pkt = net_pkt_rx_alloc_on_iface(data->iface, K_NO_WAIT);
	if (pkt == NULL) {
		LOG_ERR("Failed to allocate a packet");
		goto rearm;
	}

	next = net_pkt_get_reserve_rx_data(RX_FRAG_SIZE, K_NO_WAIT);
	if (next == NULL) {
		LOG_ERR("Failed to allocate a receive buffer");
		net_pkt_unref(pkt);
		goto rearm;
	}

	/* Drop any line of the buffer the cache picked up while the PDMA filled it. */
	sys_cache_data_invd_range(frag->data, len);
	frag->len = len;
	net_pkt_frag_add(pkt, frag);
	frag = next;

	if (net_recv_data(data->iface, pkt) < 0) {
		LOG_ERR("Failed to queue a received frame");
		net_pkt_unref(pkt);
	}

rearm:
	eth_mt7628_rx_arm(dev, idx, frag);
	barrier_dmem_fence_full();
	fe_write(dev, FE_RX_CALC_IDX0, idx);

	data->rx_idx = (idx + 1U) % CONFIG_ETH_MT7628_RX_RING_SIZE;

	return 0;
}

static void eth_mt7628_rx_thread(void *arg1, void *arg2, void *arg3)
{
	const struct device *dev = arg1;
	struct eth_mt7628_data *data = dev->data;

	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	while (true) {
		k_sem_take(&data->rx_sem, K_FOREVER);

		while (eth_mt7628_rx_one(dev) == 0) {
		}

		fe_write(dev, FE_INT_MASK, fe_read(dev, FE_INT_MASK) | FE_INT_RX_DONE0);
	}
}

static void eth_mt7628_isr(const struct device *dev)
{
	struct eth_mt7628_data *data = dev->data;
	uint32_t status = fe_read(dev, FE_INT_STATUS);

	fe_write(dev, FE_INT_STATUS, status);

	if ((status & FE_INT_TX_DONE0) != 0U) {
		eth_mt7628_tx_release(dev);
	}

	if ((status & FE_INT_RX_DONE0) != 0U) {
		fe_write(dev, FE_INT_MASK, fe_read(dev, FE_INT_MASK) & ~FE_INT_RX_DONE0);
		k_sem_give(&data->rx_sem);
	}
}

static void eth_mt7628_dma_stop(const struct device *dev)
{
	uint32_t val = fe_read(dev, FE_PDMA_GLO_CFG);

	val &= ~(FE_PDMA_GLO_CFG_TX_DMA_EN | FE_PDMA_GLO_CFG_RX_DMA_EN |
		 FE_PDMA_GLO_CFG_TX_WB_DDONE);
	fe_write(dev, FE_PDMA_GLO_CFG, val);

	if (!WAIT_FOR((fe_read(dev, FE_PDMA_GLO_CFG) &
		       (FE_PDMA_GLO_CFG_TX_DMA_BUSY | FE_PDMA_GLO_CFG_RX_DMA_BUSY)) == 0U,
		      DMA_STOP_TIMEOUT_US, k_busy_wait(10))) {
		LOG_WRN("PDMA did not stop");
	}
}

static int eth_mt7628_stop(const struct device *dev, struct net_if *iface)
{
	ARG_UNUSED(iface);

	fe_write(dev, FE_INT_MASK, 0);
	eth_mt7628_dma_stop(dev);

	return 0;
}

static int eth_mt7628_start(const struct device *dev, struct net_if *iface)
{
	uint32_t val;

	ARG_UNUSED(iface);

	val = fe_read(dev, FE_PDMA_GLO_CFG);
	val |= FE_PDMA_GLO_CFG_TX_DMA_EN | FE_PDMA_GLO_CFG_RX_DMA_EN | FE_PDMA_GLO_CFG_TX_WB_DDONE;
	fe_write(dev, FE_PDMA_GLO_CFG, val);

	fe_write(dev, FE_INT_STATUS, UINT32_MAX);
	fe_write(dev, FE_INT_MASK, FE_INT_TX_DONE0 | FE_INT_RX_DONE0);

	return 0;
}

static const struct device *eth_mt7628_get_phy(const struct device *dev, struct net_if *iface)
{
	const struct eth_mt7628_config *cfg = dev->config;

	ARG_UNUSED(iface);

	return cfg->phy_dev;
}

static void eth_mt7628_set_mac_addr(const struct device *dev, const uint8_t *mac_addr)
{
	fe_write(dev, FE_SDM_MAC_ADRH, sys_get_be16(&mac_addr[0]));
	fe_write(dev, FE_SDM_MAC_ADRL, sys_get_be32(&mac_addr[2]));
}

static int eth_mt7628_set_config(const struct device *dev, struct net_if *iface,
				 enum ethernet_config_type type,
				 const struct ethernet_config *config)
{
	ARG_UNUSED(iface);

	switch (type) {
	case ETHERNET_CONFIG_TYPE_MAC_ADDRESS:
		eth_mt7628_set_mac_addr(dev, config->mac_address.addr);
		return 0;
	default:
		return -ENOTSUP;
	}
}

static enum ethernet_hw_caps eth_mt7628_get_caps(const struct device *dev, struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	return ETHERNET_LINK_10BASE | ETHERNET_LINK_100BASE;
}

static void eth_mt7628_phy_link_cb(const struct device *phy_dev, struct phy_link_state *state,
				   void *user_data)
{
	struct net_if *iface = user_data;

	ARG_UNUSED(phy_dev);

	net_eth_carrier_set(iface, state->is_up);
}

static void eth_mt7628_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	const struct eth_mt7628_config *cfg = dev->config;
	struct eth_mt7628_data *data = dev->data;
	const uint8_t *mac_addr = data->mac_addr;

	ethernet_init(iface);
	data->iface = iface;

	net_if_set_link_addr(iface, mac_addr, NET_ETH_ADDR_LEN, NET_LINK_ETHERNET);
	eth_mt7628_set_mac_addr(dev, mac_addr);

	LOG_INF("%s: MAC set to %02x:%02x:%02x:%02x:%02x:%02x", dev->name, mac_addr[0],
		mac_addr[1], mac_addr[2], mac_addr[3], mac_addr[4], mac_addr[5]);

	/* Without a PHY the interface is the CPU port, which is always up */
	if (cfg->phy_dev != NULL) {
		if (!device_is_ready(cfg->phy_dev)) {
			LOG_ERR_DEVICE_NOT_READY(cfg->phy_dev);
			return;
		}

		net_if_carrier_off(iface);
		phy_link_callback_set(cfg->phy_dev, eth_mt7628_phy_link_cb, (void *)iface);
	}

	k_thread_create(&data->rx_thread, data->rx_stack, K_KERNEL_STACK_SIZEOF(data->rx_stack),
			eth_mt7628_rx_thread, (void *)dev, NULL, NULL,
			K_PRIO_COOP(CONFIG_ETH_MT7628_RX_THREAD_PRIORITY), 0, K_NO_WAIT);
	k_thread_name_set(&data->rx_thread, "eth_mt7628_rx");
}

static DEVICE_API(ethernet, eth_mt7628_api) = {
	.iface_api.init = eth_mt7628_iface_init,
	.get_capabilities = eth_mt7628_get_caps,
	.set_config = eth_mt7628_set_config,
	.get_phy = eth_mt7628_get_phy,
	.start = eth_mt7628_start,
	.stop = eth_mt7628_stop,
	.send = eth_mt7628_send,
};

/* Switch configuration for a single interface on the CPU port */
static const struct {
	uint16_t reg;
	uint32_t val;
} esw_defaults[] = {
	/* Flow control thresholds: release 200, set 160; drop release 120, set 80 */
	{ESW_FCT0, 0xc8a07850},
	/* Priority 1 on every port, VLAN tag check on the CPU port */
	{ESW_PFC1, 0x00405555},
	{ESW_FPA, 0x00000000},
	/* CRC and padding added for the CPU port */
	{ESW_SOCPC, 0x02404040},
	/* Back pressure and flow control on every port */
	{ESW_POC0, 0x00007f7f},
	/* Aging and VLAN tag removal on every port */
	{ESW_POC2, 0x00007f7f},
	/* 300 s aging, 1536 byte frames, XOR48 hashing, no storm prevention */
	{ESW_SGC, 0x0008a301},
	/* Port 5 disabled, port 6 forced to gigabit full duplex with flow control */
	{ESW_FPA1, 0x3f502b28},
	{ESW_FCT2, 0x0002500c},
	{ESW_SGC2, 0x00000000},
	/* 125 cycles per microsecond at the 125 MHz frame engine clock */
	{ESW_BMU_CTRL, 0x7d000000},
};

static void eth_mt7628_switch_init(const struct device *dev)
{
	const struct eth_mt7628_config *cfg = dev->config;
	uint32_t val;

	/* Reset the switch and the embedded PHYs. */
	val = sys_read32(cfg->rstctl);
	sys_write32(val | RSTCTL_ETH_RST | RSTCTL_EPHY_RST, cfg->rstctl);
	k_busy_wait(100);
	sys_write32(val & ~(RSTCTL_ETH_RST | RSTCTL_EPHY_RST), cfg->rstctl);
	k_msleep(10);

	for (size_t i = 0; i < ARRAY_SIZE(esw_defaults); i++) {
		esw_write(dev, esw_defaults[i].reg, esw_defaults[i].val);
	}
}

static int eth_mt7628_rings_init(const struct device *dev)
{
	const struct eth_mt7628_config *cfg = dev->config;
	struct eth_mt7628_data *data = dev->data;

	/*
	 * The rings are only ever accessed through their uncached alias from
	 * here on; push out and drop whatever the cache holds for them first.
	 */
	sys_cache_data_flush_and_invd_range(cfg->tx_ring,
					    CONFIG_ETH_MT7628_TX_RING_SIZE * sizeof(*cfg->tx_ring));
	sys_cache_data_flush_and_invd_range(cfg->rx_ring,
					    CONFIG_ETH_MT7628_RX_RING_SIZE * sizeof(*cfg->rx_ring));

	for (uint16_t i = 0; i < CONFIG_ETH_MT7628_TX_RING_SIZE; i++) {
		desc_write(cfg->tx_ring, i, DESC_D1, 0);
		desc_write(cfg->tx_ring, i, DESC_D3, 0);
		desc_write(cfg->tx_ring, i, DESC_D4, 0);
		desc_write(cfg->tx_ring, i, DESC_D2, DESC_D2_DDONE | DESC_D2_LS0);
	}

	for (uint16_t i = 0; i < CONFIG_ETH_MT7628_RX_RING_SIZE; i++) {
		struct net_buf *frag = net_pkt_get_reserve_rx_data(RX_FRAG_SIZE, K_NO_WAIT);

		if (frag == NULL) {
			LOG_ERR("Failed to allocate the receive buffers");
			return -ENOMEM;
		}

		eth_mt7628_rx_arm(dev, i, frag);
	}

	barrier_dmem_fence_full();

	data->tx_head = 0;
	data->tx_tail = 0;
	data->rx_idx = 0;

	fe_write(dev, FE_TX_BASE_PTR0, PHYS_ADDR(cfg->tx_ring));
	fe_write(dev, FE_TX_MAX_CNT0, CONFIG_ETH_MT7628_TX_RING_SIZE);
	fe_write(dev, FE_TX_CTX_IDX0, 0);
	fe_write(dev, FE_PDMA_RST_IDX, FE_PDMA_RST_IDX_DTX0);

	fe_write(dev, FE_RX_BASE_PTR0, PHYS_ADDR(cfg->rx_ring));
	fe_write(dev, FE_RX_MAX_CNT0, CONFIG_ETH_MT7628_RX_RING_SIZE);
	fe_write(dev, FE_RX_CALC_IDX0, CONFIG_ETH_MT7628_RX_RING_SIZE - 1);
	fe_write(dev, FE_PDMA_RST_IDX, FE_PDMA_RST_IDX_DRX0);

	return 0;
}

static int eth_mt7628_init(const struct device *dev)
{
	const struct eth_mt7628_config *cfg = dev->config;
	struct eth_mt7628_data *data = dev->data;
	int ret;

	k_sem_init(&data->rx_sem, 0, 1);
	k_sem_init(&data->tx_free, CONFIG_ETH_MT7628_TX_RING_SIZE - 1,
		   CONFIG_ETH_MT7628_TX_RING_SIZE - 1);

#if defined(CONFIG_PINCTRL)
	if (cfg->pincfg != NULL) {
		ret = pinctrl_apply_state(cfg->pincfg, PINCTRL_STATE_DEFAULT);
		if (ret < 0) {
			return ret;
		}
	}
#endif

	eth_mt7628_dma_stop(dev);
	fe_write(dev, FE_INT_MASK, 0);
	fe_write(dev, FE_INT_STATUS, UINT32_MAX);
	fe_write(dev, FE_DLY_INT_CFG, 0);
	fe_write(dev, FE_PDMA_GLO_CFG,
		 fe_read(dev, FE_PDMA_GLO_CFG) & ~FE_PDMA_GLO_CFG_HDR_SEG_LEN);

	/* Initialize Switch */
	eth_mt7628_switch_init(dev);

	/* Initialize Rings */
	ret = eth_mt7628_rings_init(dev);
	if (ret != 0) {
		return ret;
	}

	/* Load MAC address */
	(void)net_eth_mac_load(&cfg->mac_cfg, data->mac_addr);

	cfg->irq_config(dev);

	return 0;
}

#if defined(CONFIG_PINCTRL)
#define ETH_MT7628_PINCTRL_DEFINE(n) PINCTRL_DT_INST_DEFINE(n);
#define ETH_MT7628_PINCTRL_INIT(n)   .pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),
#else
#define ETH_MT7628_PINCTRL_DEFINE(n)
#define ETH_MT7628_PINCTRL_INIT(n)
#endif

#define ETH_MT7628_INIT(n)                                                                         \
	ETH_MT7628_PINCTRL_DEFINE(n)                                                               \
                                                                                                   \
	static struct mt7628_desc eth_mt7628_tx_ring_##n[CONFIG_ETH_MT7628_TX_RING_SIZE]           \
		__aligned(CONFIG_DCACHE_LINE_SIZE);                                                \
	static struct mt7628_desc eth_mt7628_rx_ring_##n[CONFIG_ETH_MT7628_RX_RING_SIZE]           \
		__aligned(CONFIG_DCACHE_LINE_SIZE);                                                \
                                                                                                   \
	static void eth_mt7628_irq_config_##n(const struct device *dev)                            \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), 0, eth_mt7628_isr, DEVICE_DT_INST_GET(n), 0);         \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
                                                                                                   \
	static const struct eth_mt7628_config eth_mt7628_config_##n = {                            \
		.fe = DT_INST_REG_ADDR_BY_NAME(n, fe),                                             \
		.esw = DT_INST_REG_ADDR_BY_NAME(n, esw),                                           \
		.rstctl = DT_INST_REG_ADDR_BY_NAME(n, rstctl),                                     \
		.tx_ring = eth_mt7628_tx_ring_##n,                                                 \
		.rx_ring = eth_mt7628_rx_ring_##n,                                                 \
		.phy_dev = DEVICE_DT_GET_OR_NULL(DT_INST_PHANDLE(n, phy_handle)),                  \
		.mac_cfg = NET_ETH_MAC_DT_INST_CONFIG_INIT(n),                                     \
		.irq_config = eth_mt7628_irq_config_##n,                                           \
		ETH_MT7628_PINCTRL_INIT(n)};                                                       \
                                                                                                   \
	static struct eth_mt7628_data eth_mt7628_data_##n;                                         \
                                                                                                   \
	ETH_NET_DEVICE_DT_INST_DEFINE(n, eth_mt7628_init, NULL, &eth_mt7628_data_##n,              \
				      &eth_mt7628_config_##n, CONFIG_ETH_INIT_PRIORITY,            \
				      &eth_mt7628_api, NET_ETH_MTU);

DT_INST_FOREACH_STATUS_OKAY(ETH_MT7628_INIT)
