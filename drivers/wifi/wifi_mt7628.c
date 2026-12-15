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
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "wifi_mt7628.h"

#ifdef CONFIG_WIFI_MT7628_AP
#include <zephyr/net/wifi_nm.h>
#endif

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
#include <drivers/driver_zephyr.h>
#endif

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(wifi_mt7628, CONFIG_WIFI_LOG_LEVEL);

#define MT_EVENT_MIN_SIZE offsetof(struct wifi_mt7628_event, ext_id)

struct wifi_mt7628_cal_span {
	uint16_t first;
	uint16_t count;
};

struct wifi_mt7628_desc {
	uint32_t buf;
	uint32_t ctrl;
	uint32_t buf2;
	uint32_t info;
};

/* Header of a message to the MCU; the ROM code takes only its first 12 bytes. */
struct wifi_mt7628_msg_hdr {
	uint16_t len;
	uint16_t port;
	uint8_t cmd;
	uint8_t type;
	uint8_t mode;
	uint8_t seq;
	uint8_t reserved0;
	/* An extended command travels under MT_CMD_EXTENDED with its own ID here */
	uint8_t ext_cmd;
	uint8_t reserved1;
	uint8_t ext_ack;
	uint8_t reserved2[20];
} __packed;

/* Message from the MCU; only the reply to an extended command has a status. */
struct wifi_mt7628_event {
	uint16_t len;
	uint16_t type;
	uint8_t id;
	uint8_t seq;
	uint8_t reserved0[6];
	uint8_t ext_id;
	uint8_t reserved1[3];
	uint32_t status;
} __packed;

struct wifi_mt7628_fw_trailer {
	char version[10];
	char build_date[15];
	uint32_t len;
} __packed;

struct wifi_mt7628_download_req {
	uint32_t addr;
	uint32_t len;
	uint32_t flags;
} __packed;

struct wifi_mt7628_start_req {
	uint32_t use_addr;
	uint32_t addr;
} __packed;

struct wifi_mt7628_cal_entry {
	uint16_t offset;
	uint8_t value;
	uint8_t reserved;
} __packed;

struct wifi_mt7628_cal_req {
	uint8_t mode;
	uint8_t last_entry;
	uint8_t reserved[2];
	struct wifi_mt7628_cal_entry entries[MT_CAL_MSG_ENTRIES];
} __packed;

struct wifi_mt7628_channel_req {
	uint8_t primary;
	uint8_t center;
	uint8_t bandwidth;
	uint8_t tx_streams;
	uint8_t rx_streams;
	uint8_t reserved0[7];
	/* Power limit of each rate, in half dBm */
	uint8_t power[21];
	uint8_t reserved1[3];
} __packed;

/* Everything but the channel is copied from the calibration data. */
struct wifi_mt7628_power_req {
	uint8_t channel;
	uint8_t tssi;
	uint8_t temp_comp;
	uint8_t target_power[2];
	uint8_t rate_delta[MT_CAL_RATE_PWR_LEN];
	uint8_t bw40_delta;
	uint8_t channel_delta[2][MT_CAL_CHAN_DELTA_LEN];
	uint8_t temp_steps[MT_CAL_TEMP_STEPS_LEN];
	uint8_t reserved;
} __packed;

/* Probe request for any network */
struct wifi_mt7628_probe_req {
	uint8_t frame_control[2];
	uint8_t duration[2];
	uint8_t receiver[6];
	uint8_t sender[6];
	uint8_t bssid[6];
	uint8_t sequence[2];
	uint8_t ssid_ie[MT_DOT11_IE_HDR_SIZE];
	uint8_t rates_ie[MT_DOT11_IE_HDR_SIZE];
	uint8_t rates[8];
	uint8_t ext_rates_ie[MT_DOT11_IE_HDR_SIZE];
	uint8_t ext_rates[4];
} __packed;

/* Header of management frames and of data frames without a QoS field */
struct wifi_mt7628_dot11_hdr {
	uint8_t frame_control[2];
	uint8_t duration[2];
	uint8_t receiver[6];
	uint8_t sender[6];
	/* The network in management frames, the far end in data frames */
	uint8_t addr3[6];
	uint8_t sequence[2];
} __packed;

struct wifi_mt7628_auth {
	struct wifi_mt7628_dot11_hdr hdr;
	uint16_t algorithm;
	uint16_t step;
	uint16_t status;
} __packed;

struct wifi_mt7628_assoc_req {
	struct wifi_mt7628_dot11_hdr hdr;
	uint16_t capability;
	uint16_t listen_interval;
	/* Network name, rates, extended rates and what the supplicant adds */
	uint8_t ies[3 * MT_DOT11_IE_HDR_SIZE + MT_DOT11_SSID_MAX + 8 + 4 + MT_ASSOC_EXTRA_IES_MAX];
} __packed;

struct wifi_mt7628_assoc_resp {
	struct wifi_mt7628_dot11_hdr hdr;
	uint16_t capability;
	uint16_t status;
	uint16_t association_id;
} __packed;

struct wifi_mt7628_deauth {
	struct wifi_mt7628_dot11_hdr hdr;
	uint16_t reason;
} __packed;

struct wifi_mt7628_llc_snap {
	uint8_t header[6];
	/* Big endian, as in an Ethernet frame */
	uint16_t ether_type;
} __packed;

enum wifi_mt7628_link_state {
	MT_LINK_IDLE,
	/* Scanning for the network to join */
	MT_LINK_SEARCHING,
	MT_LINK_AUTHENTICATING,
	MT_LINK_ASSOCIATING,
	MT_LINK_CONNECTED,
};

/* What the link work has to react to; a timer when nothing else happened */
enum wifi_mt7628_link_event {
	MT_LINK_EVENT_TIMER,
	MT_LINK_EVENT_AUTH_OK,
	MT_LINK_EVENT_ASSOC_OK,
	MT_LINK_EVENT_REFUSED,
	MT_LINK_EVENT_AP_LEFT,
	MT_LINK_EVENT_DISCONNECT,
};

/* What the supplicant wants to know about a network beyond a scan result */
struct wifi_mt7628_scan_extra {
	uint16_t beacon_interval;
	uint16_t capability;
	uint16_t ies_len;
	uint8_t ies[MT_SCAN_IES_MAX];
};

#ifdef CONFIG_WIFI_MT7628_AP
/* A station of the access point; its place in the table gives its association ID */
struct wifi_mt7628_ap_sta {
	bool used;
	/* Joined, not just authenticated */
	bool joined;
	bool asleep;
	uint8_t addr[WIFI_MAC_ADDR_LEN];
	/* When its last frame arrived */
	int64_t seen;
	/* Frames kept while it sleeps */
	struct k_fifo queue;
	uint8_t queued;
};

struct wifi_mt7628_ap {
	struct net_if *iface;
	/* Guards the stations and the queues */
	struct k_mutex lock;
	bool enabled;
	uint8_t ssid[MT_DOT11_SSID_MAX];
	uint8_t ssid_len;
	uint8_t channel;
	struct wifi_mt7628_ap_sta stations[CONFIG_WIFI_MT7628_AP_MAX_STATIONS];
	/* Frames to all stations, kept for the next beacon while a station sleeps */
	struct k_fifo group_queue;
	uint8_t group_queued;
	struct k_work beacon_work;
	struct k_work_delayable group_work;
	uint16_t beacon_tx_next;
	uint32_t beacon_count;
};
#endif

struct wifi_mt7628_rx_ring {
	struct wifi_mt7628_desc *desc;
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
	struct wifi_mt7628_rx_ring rx[MT_RX_RINGS];
	struct k_sem rx_pending;
	struct k_sem mcu_reply;
	struct k_thread rx_thread;
	K_KERNEL_STACK_MEMBER(rx_stack, MT_RX_STACK_SIZE);
	struct k_mutex tx_lock;
	uint16_t mcu_tx_next;
	uint16_t data_tx_next;
	uint8_t seq;
	/* Sequence number of the reply being waited for, 0 for none */
	uint8_t reply_seq;
	uint32_t reply_status;
	bool fw_up;
	bool started;
	uint8_t streams;
	uint8_t cal[MT_CAL_SIZE];
	uint8_t mac_addr[6];
	const struct device *dev;
	struct net_if *iface;
	struct k_work_delayable scan_work;
	/* Set while a scan runs */
	scan_result_cb_t scan_cb;
	bool scan_active;
	uint8_t scan_channel;
	uint8_t scan_count;
	struct wifi_scan_result scan_results[MT_SCAN_MAX_NETWORKS];
	/* Channel the radio returns to after a scan */
	uint8_t channel;
	struct k_work_delayable link_work;
	enum wifi_mt7628_link_state link_state;
	enum wifi_mt7628_link_event link_event;
	uint8_t link_attempts;
	/* Network being joined or joined; holds the wanted name while searching */
	struct wifi_scan_result bss;
	bool bss_found;
	int64_t beacon_time;
	/* The access point entry holds a key; data frames are encrypted */
	bool key_set;
	uint64_t tx_packet_number;
	/* Last association request, kept for the supplicant */
	struct wifi_mt7628_assoc_req assoc_req;
	size_t assoc_ies_len;
#ifdef CONFIG_WIFI_MT7628_AP
	struct wifi_mt7628_ap ap;
#endif
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
	/* Set while the supplicant manages the interface */
	struct zep_drv_if_ctx *supp_ctx;
	struct zep_wpa_supp_dev_callbk_fns supp_cb;
	struct wifi_mt7628_scan_extra scan_extra[MT_SCAN_MAX_NETWORKS];
	/* A scan result in the layout of the supplicant, followed by its elements */
	uint8_t supp_scan_res[sizeof(struct wpa_scan_res) + MT_SCAN_IES_MAX] __aligned(8);
#endif
};

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
static void wifi_mt7628_supp_scan_record(const struct device *dev, uint8_t index,
					 const uint8_t *frame, size_t len);
static void wifi_mt7628_supp_rx_link(const struct device *dev, const uint8_t *frame, size_t len);
static void wifi_mt7628_supp_link_lost(const struct device *dev, const uint8_t *frame,
				       uint16_t reason);
#endif

#ifdef CONFIG_WIFI_MT7628_AP
static bool wifi_mt7628_ap_rx(const struct device *dev, const uint8_t *frame, size_t len);
static void wifi_mt7628_ap_rx_ps_poll(const struct device *dev, const uint8_t *frame);
static uint8_t wifi_mt7628_ap_tx_station(const struct device *dev, const uint8_t *addr);
static void wifi_mt7628_ap_status(const struct device *dev, struct wifi_iface_status *status);
#endif

static const uint8_t wifi_mt7628_fw_e1[] = {
#include <mt7628_e1.bin.inc>
};

static const uint8_t wifi_mt7628_fw_e2[] = {
#include <mt7628_e2.bin.inc>
};

/* Parts of the calibration data the firmware takes; it reads them by position. */
static const struct wifi_mt7628_cal_span wifi_mt7628_cal_spans[] = {
	{0x035, 3}, {0x048, 1}, {0x050, 1}, {0x053, 15}, {0x0a0, 14}, {0x0c0, 23},
	{0x0f4, 4}, {0x024, 2}, {0x034, 1}, {0x039, 1},  {0x03b, 1},  {0x042, 2},
	{0x09e, 2}, {0x0f2, 1}, {0x0f8, 3}, {0x12e, 1},  {0x130, 16},
};

/* Pages of 128 bytes that each transmit queue may hold */
static const uint8_t wifi_mt7628_queue_pages[] = {
	[0] = MT_PAGES_FRAME, [1] = MT_PAGES_FRAME, [2] = MT_PAGES_FRAME,  [3] = MT_PAGES_FRAME,
	[4] = MT_PAGES_FRAME, [5] = MT_PAGES_FRAME, [7] = MT_PAGES_BEACON, [8] = MT_PAGES_MCAST,
};

/* The DMA engine owns these; the CPU only uses their uncached alias. */
static struct wifi_mt7628_desc mcu_tx_descs[MT_MCU_TX_DESCS] __aligned(CONFIG_DCACHE_LINE_SIZE);
static struct wifi_mt7628_desc mcu_rx_descs[MT_MCU_RX_DESCS] __aligned(CONFIG_DCACHE_LINE_SIZE);
static struct wifi_mt7628_desc data_rx_descs[MT_DATA_RX_DESCS] __aligned(CONFIG_DCACHE_LINE_SIZE);
static struct wifi_mt7628_desc data_tx_descs[MT_DATA_TX_DESCS] __aligned(CONFIG_DCACHE_LINE_SIZE);
static uint8_t mcu_tx_msg[MT_MSG_MAX] __aligned(CONFIG_DCACHE_LINE_SIZE);
static uint8_t data_tx_bufs[MT_DATA_TX_DESCS * MT_TX_BUF_SIZE] __aligned(CONFIG_DCACHE_LINE_SIZE);
static uint8_t mcu_rx_bufs[MT_MCU_RX_DESCS * MT_RX_BUF_SIZE] __aligned(CONFIG_DCACHE_LINE_SIZE);
static uint8_t data_rx_bufs[MT_DATA_RX_DESCS * MT_RX_BUF_SIZE] __aligned(CONFIG_DCACHE_LINE_SIZE);
#ifdef CONFIG_WIFI_MT7628_AP
static struct wifi_mt7628_desc beacon_tx_descs[MT_AP_BEACON_TX_DESCS]
	__aligned(CONFIG_DCACHE_LINE_SIZE);
static uint8_t beacon_tx_buf[MT_AP_BEACON_BUF_SIZE] __aligned(CONFIG_DCACHE_LINE_SIZE);
#endif

static void *wifi_mt7628_uncached(void *ptr, size_t size)
{
	sys_cache_data_flush_and_invd_range(ptr, size);

	return (void *)KSEG1_ADDR(ptr);
}

static mem_addr_t wifi_mt7628_addr(const struct device *dev, uint32_t reg)
{
	const struct wifi_mt7628_config *cfg = dev->config;

	if (reg < MT_DIRECT_LIMIT) {
		return cfg->base + reg;
	}

	sys_write32(ROUND_DOWN(reg, MT_WINDOW_SIZE), cfg->base + MT_WINDOW_SELECT);

	return cfg->base + MT_WINDOW_START + reg % MT_WINDOW_SIZE;
}

static uint32_t wifi_mt7628_read(const struct device *dev, uint32_t reg)
{
	return sys_read32(wifi_mt7628_addr(dev, reg));
}

static void wifi_mt7628_write(const struct device *dev, uint32_t reg, uint32_t val)
{
	sys_write32(val, wifi_mt7628_addr(dev, reg));
}

static void wifi_mt7628_update(const struct device *dev, uint32_t reg, uint32_t clear, uint32_t set)
{
	mem_addr_t addr = wifi_mt7628_addr(dev, reg);

	sys_write32((sys_read32(addr) & ~clear) | set, addr);
}

static bool wifi_mt7628_wait(const struct device *dev, uint32_t reg, uint32_t mask, uint32_t val,
			     uint32_t timeout_us)
{
	return WAIT_FOR((wifi_mt7628_read(dev, reg) & mask) == val, timeout_us, k_busy_wait(10));
}

static void wifi_mt7628_rx_ring_setup(const struct device *dev, uint8_t ring,
				      struct wifi_mt7628_desc *descs, uint8_t *bufs, uint16_t count)
{
	struct wifi_mt7628_data *data = dev->data;
	struct wifi_mt7628_rx_ring *rx = &data->rx[ring];

	rx->desc = wifi_mt7628_uncached(descs, count * sizeof(*descs));
	rx->bufs = wifi_mt7628_uncached(bufs, count * MT_RX_BUF_SIZE);
	rx->count = count;
	rx->next = 0U;

	for (uint16_t i = 0U; i < count; i++) {
		rx->desc[i] = (struct wifi_mt7628_desc){
			.buf = PHYS_ADDR(&rx->bufs[i * MT_RX_BUF_SIZE]),
			.ctrl = FIELD_PREP(MT_DESC_LEN, MT_RX_BUF_SIZE),
		};
	}

	wifi_mt7628_write(dev, MT_HIF_RX_RING(ring) + MT_RING_BASE, PHYS_ADDR(rx->desc));
	wifi_mt7628_write(dev, MT_HIF_RX_RING(ring) + MT_RING_COUNT, count);
	wifi_mt7628_write(dev, MT_HIF_RX_RING(ring) + MT_RING_CPU_IDX, count - 1U);
}

/* Tell from an RSN element how a network authenticates its stations. */
static void wifi_mt7628_scan_parse_rsn(struct wifi_scan_result *entry, const uint8_t *rsn,
				       size_t len)
{
	bool eap = false;
	bool sae = false;
	bool psk_sha256 = false;
	size_t ofs = MT_RSN_PAIRWISE_COUNT;
	uint16_t count;
	uint16_t caps;

	entry->security = WIFI_SECURITY_TYPE_PSK;

	ofs += MT_RSN_COUNT_SIZE + sys_get_le16(&rsn[ofs]) * MT_RSN_SUITE_SIZE;
	if (len < ofs + MT_RSN_COUNT_SIZE) {
		return;
	}

	count = sys_get_le16(&rsn[ofs]);
	ofs += MT_RSN_COUNT_SIZE;
	if (len < ofs + count * MT_RSN_SUITE_SIZE) {
		return;
	}

	for (uint16_t i = 0U; i < count; i++) {
		switch (rsn[ofs + i * MT_RSN_SUITE_SIZE + MT_RSN_SUITE_TYPE]) {
		case MT_RSN_AKM_EAP:
		case MT_RSN_AKM_EAP_SHA256:
			eap = true;
			break;
		case MT_RSN_AKM_SAE:
			sae = true;
			break;
		case MT_RSN_AKM_PSK_SHA256:
			psk_sha256 = true;
			break;
		default:
			break;
		}
	}

	if (eap) {
		entry->security = WIFI_SECURITY_TYPE_EAP;
	} else if (sae) {
		entry->security = WIFI_SECURITY_TYPE_SAE;
	} else if (psk_sha256) {
		entry->security = WIFI_SECURITY_TYPE_PSK_SHA256;
	}

	ofs += count * MT_RSN_SUITE_SIZE;
	if (len < ofs + sizeof(caps)) {
		return;
	}

	caps = sys_get_le16(&rsn[ofs]);
	if ((caps & MT_RSN_CAP_MFP_REQUIRED) != 0U) {
		entry->mfp = WIFI_MFP_REQUIRED;
	} else if ((caps & MT_RSN_CAP_MFP_CAPABLE) != 0U) {
		entry->mfp = WIFI_MFP_OPTIONAL;
	}
}

/* Fill a scan result from the elements of a beacon or probe response. */
static void wifi_mt7628_scan_parse_ies(struct wifi_scan_result *entry, const uint8_t *ies,
				       size_t len)
{
	static const uint8_t wpa_oui_type[] = MT_WPA_IE_OUI_TYPE;
	const uint8_t *rsn = NULL;
	size_t rsn_len = 0U;
	bool wpa = false;

	while (len >= MT_DOT11_IE_HDR_SIZE && len >= MT_DOT11_IE_HDR_SIZE + ies[1]) {
		const uint8_t *body = &ies[MT_DOT11_IE_HDR_SIZE];
		size_t body_len = ies[1];

		switch (ies[0]) {
		case MT_DOT11_IE_SSID:
			if (body_len <= MT_DOT11_SSID_MAX) {
				memcpy(entry->ssid, body, body_len);
				entry->ssid_length = body_len;
			}
			break;
		case MT_DOT11_IE_CHANNEL:
			if (body_len == 1U) {
				entry->channel = body[0];
			}
			break;
		case MT_DOT11_IE_RSN:
			if (body_len >= MT_RSN_MIN_SIZE) {
				rsn = body;
				rsn_len = body_len;
			}
			break;
		case MT_DOT11_IE_VENDOR:
			if (body_len < sizeof(wpa_oui_type)) {
				break;
			}

			if (memcmp(body, wpa_oui_type, sizeof(wpa_oui_type)) == 0) {
				wpa = true;
			}
			break;
		default:
			break;
		}

		ies += MT_DOT11_IE_HDR_SIZE + body_len;
		len -= MT_DOT11_IE_HDR_SIZE + body_len;
	}

	if (rsn != NULL) {
		wifi_mt7628_scan_parse_rsn(entry, rsn, rsn_len);
	} else if (wpa) {
		entry->security = WIFI_SECURITY_TYPE_WPA_PSK;
	}
}

static struct wifi_scan_result *wifi_mt7628_scan_find(const struct device *dev,
						      const uint8_t *bssid)
{
	struct wifi_mt7628_data *data = dev->data;

	for (uint8_t i = 0U; i < data->scan_count; i++) {
		if (memcmp(data->scan_results[i].mac, bssid, WIFI_MAC_ADDR_LEN) == 0) {
			return &data->scan_results[i];
		}
	}

	return NULL;
}

/* Remember a network heard during a scan, keeping its strongest sighting. */
static void wifi_mt7628_scan_record(const struct device *dev, const uint8_t *frame, size_t len,
				    uint8_t channel, int8_t rssi)
{
	struct wifi_mt7628_data *data = dev->data;
	const uint8_t *bssid = &frame[MT_DOT11_ADDR3];
	struct wifi_scan_result *entry = wifi_mt7628_scan_find(dev, bssid);

	if (entry != NULL && rssi <= entry->rssi) {
		return;
	}

	if (entry == NULL) {
		if (data->scan_count == MT_SCAN_MAX_NETWORKS) {
			return;
		}

		entry = &data->scan_results[data->scan_count];
		data->scan_count++;
	}

	*entry = (struct wifi_scan_result){
		.band = WIFI_FREQ_BAND_2_4_GHZ,
		.channel = channel,
		.rssi = rssi,
		.mac_length = WIFI_MAC_ADDR_LEN,
	};
	memcpy(entry->mac, bssid, WIFI_MAC_ADDR_LEN);

	if ((frame[MT_DOT11_CAPABILITY] & MT_DOT11_CAP_PRIVACY) != 0U) {
		entry->security = WIFI_SECURITY_TYPE_WEP;
	}

	wifi_mt7628_scan_parse_ies(entry, &frame[MT_DOT11_BEACON_IES], len - MT_DOT11_BEACON_IES);

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
	wifi_mt7628_supp_scan_record(dev, entry - data->scan_results, frame, len);
#endif
}

/* Signal strength of a frame in dBm, taken from its strongest antenna */
static int8_t wifi_mt7628_rx_rssi(const struct device *dev, const uint8_t *phy_group)
{
	struct wifi_mt7628_data *data = dev->data;
	uint32_t word = sys_get_le32(&phy_group[MT_RX_PHY_RSSI_WORD * 4U]);
	int8_t rssi = (int8_t)FIELD_GET(MT_RX_PHY_RSSI_0, word);

	if (data->streams > 1U) {
		rssi = MAX(rssi, (int8_t)FIELD_GET(MT_RX_PHY_RSSI_1, word));
	}

	return rssi;
}

/* Hand the payload of a data frame to the network stack as an Ethernet frame. */
static void wifi_mt7628_rx_deliver(struct net_if *iface, const uint8_t *dst, const uint8_t *src,
				   uint16_t ether_type, const uint8_t *payload, size_t payload_len)
{
	struct net_eth_hdr eth;
	struct net_pkt *pkt;
	int ret;

	memcpy(&eth.dst, dst, sizeof(eth.dst));
	memcpy(&eth.src, src, sizeof(eth.src));
	eth.type = ether_type;

	pkt = net_pkt_rx_alloc_with_buffer(iface, sizeof(eth) + payload_len, AF_UNSPEC, 0,
					   K_NO_WAIT);
	if (pkt == NULL) {
		return;
	}

	ret = net_pkt_write(pkt, &eth, sizeof(eth));
	if (ret == 0) {
		ret = net_pkt_write(pkt, payload, payload_len);
	}

	if (ret == 0) {
		ret = net_recv_data(iface, pkt);
	}

	if (ret < 0) {
		net_pkt_unref(pkt);
	}
}

/* Hand a data frame from the access point to the network stack. */
static void wifi_mt7628_rx_data(const struct device *dev, const uint8_t *frame, size_t len,
				bool decrypted)
{
	static const uint8_t snap_header[] = MT_LLC_SNAP_HEADER;
	struct wifi_mt7628_data *data = dev->data;
	const struct wifi_mt7628_dot11_hdr *hdr = (const void *)frame;
	const struct wifi_mt7628_llc_snap *snap;
	size_t hdr_size = sizeof(*hdr);
	bool from_bss = memcmp(hdr->sender, data->bss.mac, sizeof(hdr->sender)) == 0;
	bool no_data = (hdr->frame_control[0] & MT_DOT11_FC_NO_DATA) != 0U;
	bool to_ap = (hdr->frame_control[1] & MT_DOT11_FC_TO_AP) != 0U;
	bool from_ap = (hdr->frame_control[1] & MT_DOT11_FC_FROM_AP) != 0U;
	bool protected = (hdr->frame_control[1] & MT_DOT11_FC_PROTECTED) != 0U;
	const uint8_t *payload;
	size_t payload_len;
	bool eapol;

	if (data->link_state != MT_LINK_CONNECTED || !from_bss) {
		return;
	}

	if (no_data || to_ap || !from_ap) {
		return;
	}

	/* The radio removes the CCMP header and check from frames it decrypts. */
	if (protected && !decrypted) {
		return;
	}

	if ((hdr->frame_control[0] & MT_DOT11_FC_QOS) != 0U) {
		hdr_size += MT_DOT11_QOS_SIZE;
	}

	if (len < hdr_size + sizeof(*snap)) {
		return;
	}

	snap = (const void *)&frame[hdr_size];
	if (memcmp(snap->header, snap_header, sizeof(snap_header)) != 0) {
		return;
	}

	/* With a key in place only the key handshake may arrive in the clear. */
	eapol = snap->ether_type == htons(NET_ETH_PTYPE_EAPOL);
	if (data->key_set && !protected && !eapol) {
		return;
	}

	payload = &frame[hdr_size + sizeof(*snap)];
	payload_len = len - hdr_size - sizeof(*snap);

	wifi_mt7628_rx_deliver(data->iface, hdr->receiver, hdr->addr3, snap->ether_type, payload,
			       payload_len);
}

/* Tell the link work what the access point answered. */
static void wifi_mt7628_rx_link(const struct device *dev, const uint8_t *frame, size_t len)
{
	struct wifi_mt7628_data *data = dev->data;
	const struct wifi_mt7628_dot11_hdr *hdr = (const void *)frame;
	const struct wifi_mt7628_auth *auth = (const void *)frame;
	const struct wifi_mt7628_assoc_resp *assoc = (const void *)frame;
	bool from_bss = memcmp(hdr->sender, data->bss.mac, sizeof(hdr->sender)) == 0;
	enum wifi_mt7628_link_event event;
	uint16_t status;

	if (data->link_state < MT_LINK_AUTHENTICATING || !from_bss) {
		return;
	}

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
	if (data->supp_ctx != NULL) {
		wifi_mt7628_supp_rx_link(dev, frame, len);
		return;
	}
#endif

	switch (FIELD_GET(MT_DOT11_FC_TYPE_SUBTYPE, hdr->frame_control[0])) {
	case MT_DOT11_FC_AUTH:
		if (data->link_state != MT_LINK_AUTHENTICATING || len < sizeof(*auth)) {
			return;
		}

		if (sys_le16_to_cpu(auth->step) != MT_DOT11_AUTH_REPLY) {
			return;
		}

		status = sys_le16_to_cpu(auth->status);
		event = status == MT_DOT11_STATUS_OK ? MT_LINK_EVENT_AUTH_OK
						     : MT_LINK_EVENT_REFUSED;
		break;
	case MT_DOT11_FC_ASSOC_RESP:
		if (data->link_state != MT_LINK_ASSOCIATING || len < sizeof(*assoc)) {
			return;
		}

		status = sys_le16_to_cpu(assoc->status);
		event = status == MT_DOT11_STATUS_OK ? MT_LINK_EVENT_ASSOC_OK
						     : MT_LINK_EVENT_REFUSED;
		break;
	case MT_DOT11_FC_DEAUTH:
	case MT_DOT11_FC_DISASSOC:
		event = MT_LINK_EVENT_AP_LEFT;
		break;
	default:
		return;
	}

	data->link_event = event;
	k_work_reschedule(&data->link_work, K_NO_WAIT);
}

static void wifi_mt7628_rx_frame(const struct device *dev, const uint8_t *buf, size_t len)
{
	struct wifi_mt7628_data *data = dev->data;
	uint32_t status0 = sys_get_le32(&buf[0]);
	uint32_t status1 = sys_get_le32(&buf[4]);
	uint32_t status2 = sys_get_le32(&buf[8]);
	size_t ofs = MT_RX_STATUS_SIZE;
	size_t phy_ofs = 0U;
	uint32_t cipher = FIELD_GET(MT_RX_FRAME_CIPHER, status2);
	bool decrypted = cipher != MT_CIPHER_NONE && (status2 & MT_RX_FRAME_BAD_CIPHER) == 0U;
	const uint8_t *frame;
	uint8_t subtype;
	uint8_t channel;
	int8_t rssi = 0;
	bool from_bss;

	if ((status2 & (MT_RX_FRAME_BAD_FCS | MT_RX_FRAME_TOO_LONG)) != 0U) {
		return;
	}

	len = MIN(len, FIELD_GET(MT_RX_FRAME_LEN, status0));
	ofs += (status0 & MT_RX_FRAME_GROUP_ADDR) != 0U ? MT_RX_GROUP_ADDR_SIZE : 0U;
	ofs += (status0 & MT_RX_FRAME_GROUP_KEY) != 0U ? MT_RX_GROUP_KEY_SIZE : 0U;
	ofs += (status0 & MT_RX_FRAME_GROUP_TIME) != 0U ? MT_RX_GROUP_TIME_SIZE : 0U;
	if ((status0 & MT_RX_FRAME_GROUP_PHY) != 0U) {
		phy_ofs = ofs;
		ofs += MT_RX_GROUP_PHY_SIZE;
	}
	ofs += (status1 & MT_RX_FRAME_PADDED) != 0U ? 2U : 0U;

#ifdef CONFIG_WIFI_MT7628_AP
	/* The only control frame of interest, and shorter than the other frames */
	if (data->ap.enabled && len >= ofs + MT_DOT11_PS_POLL_SIZE &&
	    FIELD_GET(MT_DOT11_FC_TYPE_SUBTYPE, buf[ofs]) == MT_DOT11_FC_PS_POLL) {
		wifi_mt7628_ap_rx_ps_poll(dev, &buf[ofs]);
		return;
	}
#endif

	if (len < ofs + MT_DOT11_HDR_SIZE) {
		return;
	}

	if (phy_ofs != 0U) {
		rssi = wifi_mt7628_rx_rssi(dev, &buf[phy_ofs]);
	}

	frame = &buf[ofs];
	len -= ofs;

#ifdef CONFIG_WIFI_MT7628_AP
	if (data->ap.enabled && wifi_mt7628_ap_rx(dev, frame, len)) {
		return;
	}
#endif

	if (FIELD_GET(MT_DOT11_FC_TYPE, frame[0]) == MT_DOT11_TYPE_DATA) {
		wifi_mt7628_rx_data(dev, frame, len, decrypted);
		return;
	}

	subtype = FIELD_GET(MT_DOT11_FC_TYPE_SUBTYPE, frame[0]);
	if (subtype != MT_DOT11_FC_BEACON && subtype != MT_DOT11_FC_PROBE_RESP) {
		wifi_mt7628_rx_link(dev, frame, len);
		return;
	}

	if (len < MT_DOT11_BEACON_IES) {
		return;
	}

	if (data->scan_cb != NULL) {
		channel = FIELD_GET(MT_RX_FRAME_CHANNEL, status1) + 1U;
		wifi_mt7628_scan_record(dev, frame, len, channel, rssi);
	}

	/* Beacons of the joined network show that it is still in reach. */
	from_bss = memcmp(&frame[MT_DOT11_ADDR3], data->bss.mac, WIFI_MAC_ADDR_LEN) == 0;
	if (data->link_state == MT_LINK_CONNECTED && subtype == MT_DOT11_FC_BEACON && from_bss) {
		data->beacon_time = k_uptime_get();
		data->bss.rssi = rssi;
	}
}

static void wifi_mt7628_rx_event(const struct device *dev, const struct wifi_mt7628_event *event,
				 size_t len)
{
	struct wifi_mt7628_data *data = dev->data;

	if (data->reply_seq == 0U || event->seq != data->reply_seq) {
		return;
	}

	data->reply_status = 0U;
	if (len >= sizeof(*event)) {
		data->reply_status = sys_le32_to_cpu(event->status);
	}

	data->reply_seq = 0U;
	k_sem_give(&data->mcu_reply);
}

static void wifi_mt7628_rx_ring_process(const struct device *dev, uint8_t ring)
{
	struct wifi_mt7628_data *data = dev->data;
	struct wifi_mt7628_rx_ring *rx = &data->rx[ring];
	bool partial = false;

	while ((rx->desc[rx->next].ctrl & MT_DESC_DONE) != 0U) {
		uint32_t ctrl = rx->desc[rx->next].ctrl;
		const uint8_t *buf = &rx->bufs[rx->next * MT_RX_BUF_SIZE];
		size_t len = FIELD_GET(MT_DESC_LEN, ctrl);

		/* A frame that needs more than one buffer is dropped. */
		if (!partial && (ctrl & MT_DESC_LAST) != 0U && len >= MT_EVENT_MIN_SIZE) {
			switch (FIELD_GET(MT_RX_TYPE, sys_get_le32(buf))) {
			case MT_RX_TYPE_EVENT:
				wifi_mt7628_rx_event(dev, (const struct wifi_mt7628_event *)buf,
						     len);
				break;
			case MT_RX_TYPE_FRAME:
				wifi_mt7628_rx_frame(dev, buf, len);
				break;
			default:
				break;
			}
		}

		partial = (ctrl & MT_DESC_LAST) == 0U;

		rx->desc[rx->next].ctrl = FIELD_PREP(MT_DESC_LEN, MT_RX_BUF_SIZE);
		wifi_mt7628_write(dev, MT_HIF_RX_RING(ring) + MT_RING_CPU_IDX, rx->next);
		rx->next = (rx->next + 1U) % rx->count;
	}
}

static void wifi_mt7628_rx_thread(void *p1, void *p2, void *p3)
{
	const struct device *dev = p1;
	const struct wifi_mt7628_config *cfg = dev->config;
	struct wifi_mt7628_data *data = dev->data;
	unsigned int key;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		k_sem_take(&data->rx_pending, K_FOREVER);

		for (uint8_t ring = 0U; ring < MT_RX_RINGS; ring++) {
			wifi_mt7628_rx_ring_process(dev, ring);
		}

		key = irq_lock();
		sys_write32(sys_read32(cfg->base + MT_HIF_INT_ENABLE) | MT_HIF_INT_RX_ALL,
			    cfg->base + MT_HIF_INT_ENABLE);
		irq_unlock(key);
	}
}

static void wifi_mt7628_isr(const struct device *dev)
{
	const struct wifi_mt7628_config *cfg = dev->config;
	struct wifi_mt7628_data *data = dev->data;
	uint32_t status = sys_read32(cfg->base + MT_HIF_INT_STATUS);

	sys_write32(status, cfg->base + MT_HIF_INT_STATUS);

	if (!data->started) {
		sys_write32(0U, cfg->base + MT_HIF_INT_ENABLE);
		return;
	}

	if ((status & MT_HIF_INT_RX_ALL) != 0U) {
		sys_write32(sys_read32(cfg->base + MT_HIF_INT_ENABLE) & ~MT_HIF_INT_RX_ALL,
			    cfg->base + MT_HIF_INT_ENABLE);
		k_sem_give(&data->rx_pending);
	}

	if ((status & MT_HIF_INT_MAC_EVENT) != 0U) {
		uint32_t events = sys_read32(cfg->base + MT_MAC_INT_STATUS);

		sys_write32(events, cfg->base + MT_MAC_INT_STATUS);
#ifdef CONFIG_WIFI_MT7628_AP
		if ((events & MT_MAC_INT_PRE_TBTT) != 0U) {
			k_work_submit(&data->ap.beacon_work);
		}
#endif
	}
}

/*
 * Take the next transmit buffer. The caller writes an 802.11 frame to the
 * returned address and then ends or cancels the transmission.
 */
static uint8_t *wifi_mt7628_tx_begin(const struct device *dev)
{
	struct wifi_mt7628_data *data = dev->data;
	uint16_t next = (data->data_tx_next + 1U) % MT_DATA_TX_DESCS;
	uint8_t *buf;

	k_mutex_lock(&data->tx_lock, K_FOREVER);

	/* A buffer is free again once the DMA index has moved past it. */
	if (next == wifi_mt7628_read(dev, MT_HIF_TX_RING(MT_TX_RING_VOICE) + MT_RING_DMA_IDX)) {
		k_mutex_unlock(&data->tx_lock);
		return NULL;
	}

	buf = (void *)KSEG1_ADDR(&data_tx_bufs[data->data_tx_next * MT_TX_BUF_SIZE]);

	return &buf[MT_TXD_SIZE];
}

static void wifi_mt7628_tx_cancel(const struct device *dev)
{
	struct wifi_mt7628_data *data = dev->data;

	k_mutex_unlock(&data->tx_lock);
}

/* Write the transmit descriptor in front of the frame of a transmit buffer. */
static void wifi_mt7628_txd_write(uint8_t *buf, size_t len, uint8_t queue, uint8_t station,
				  uint8_t rate, uint8_t attempts, uint64_t packet_number)
{
	const struct wifi_mt7628_dot11_hdr *hdr = (const void *)&buf[MT_TXD_SIZE];
	uint8_t type = FIELD_GET(MT_DOT11_FC_TYPE, hdr->frame_control[0]);
	uint8_t subtype = FIELD_GET(MT_DOT11_FC_SUBTYPE, hdr->frame_control[0]);
	bool group_addr = (hdr->receiver[0] & 1U) != 0U;
	uint32_t txd[MT_TXD_SIZE / 4] = {0};

	txd[0] = FIELD_PREP(MT_TXD0_LEN, MT_TXD_SIZE + len) | FIELD_PREP(MT_TXD0_QUEUE, queue);
	txd[1] = MT_TXD1_LONG | MT_TXD1_HDR_DOT11;
	txd[1] |= FIELD_PREP(MT_TXD1_HDR_WORDS, MT_DOT11_HDR_SIZE / 2U);
	txd[1] |= FIELD_PREP(MT_TXD1_STATION, station);
	txd[2] = MT_TXD2_FIXED_RATE | MT_TXD2_NO_AGGREGATION;
	txd[2] |= FIELD_PREP(MT_TXD2_TYPE, type);
	txd[2] |= FIELD_PREP(MT_TXD2_SUBTYPE, subtype);
	if (group_addr) {
		txd[2] |= MT_TXD2_GROUP_ADDR;
	}
	txd[3] = FIELD_PREP(MT_TXD3_ATTEMPTS, attempts);
	txd[5] = MT_TXD5_SW_POWER_SAVE;

	/* The radio adds the CCMP header and check with this packet number. */
	if ((hdr->frame_control[1] & MT_DOT11_FC_PROTECTED) != 0U) {
		txd[1] |= MT_TXD1_PROTECTED;
		txd[3] |= MT_TXD3_PN_VALID;
		txd[4] = packet_number & UINT32_MAX;
		txd[5] |= FIELD_PREP(MT_TXD5_PN_HIGH, packet_number >> 32);
	}
	txd[6] = MT_TXD6_FIXED_BW | FIELD_PREP(MT_TXD6_RATE, rate);

	for (size_t i = 0U; i < ARRAY_SIZE(txd); i++) {
		sys_put_le32(txd[i], &buf[i * 4U]);
	}
}

/*
 * Queue the frame written to the transmit buffer. Data frames go to their
 * station at 11 Mbit/s, anything else through the broadcast station entry
 * at 1 Mbit/s.
 */
static void wifi_mt7628_tx_end(const struct device *dev, size_t len)
{
	struct wifi_mt7628_data *data = dev->data;
	uint8_t *buf = (void *)KSEG1_ADDR(&data_tx_bufs[data->data_tx_next * MT_TX_BUF_SIZE]);
	const struct wifi_mt7628_dot11_hdr *hdr = (const void *)&buf[MT_TXD_SIZE];
	uint8_t station = MT_STA_BROADCAST;
	struct wifi_mt7628_desc *desc;

	if (FIELD_GET(MT_DOT11_FC_TYPE, hdr->frame_control[0]) == MT_DOT11_TYPE_DATA) {
		station = MT_STA_AP;
#ifdef CONFIG_WIFI_MT7628_AP
		if ((hdr->frame_control[1] & MT_DOT11_FC_FROM_AP) != 0U) {
			station = wifi_mt7628_ap_tx_station(dev, hdr->receiver);
		}
#endif
	}

	wifi_mt7628_txd_write(buf, len, MT_TX_RING_VOICE, station,
			      station == MT_STA_BROADCAST ? MT_RATE_CODE_CCK_1M
							  : MT_RATE_CODE_CCK_11M,
			      MT_TX_ATTEMPTS, data->tx_packet_number);

	desc = (void *)KSEG1_ADDR(&data_tx_descs[data->data_tx_next]);
	*desc = (struct wifi_mt7628_desc){
		.buf = PHYS_ADDR(buf),
		.ctrl = FIELD_PREP(MT_DESC_LEN, MT_TXD_SIZE + len) | MT_DESC_LAST,
	};

	data->data_tx_next = (data->data_tx_next + 1U) % MT_DATA_TX_DESCS;
	wifi_mt7628_write(dev, MT_HIF_TX_RING(MT_TX_RING_VOICE) + MT_RING_CPU_IDX,
			  data->data_tx_next);

	k_mutex_unlock(&data->tx_lock);
}

/* Send a complete 802.11 frame. */
static int wifi_mt7628_tx_frame(const struct device *dev, const void *frame, size_t len)
{
	uint8_t *buf;

	if (len < MT_DOT11_HDR_SIZE || len > MT_TX_FRAME_MAX) {
		return -EMSGSIZE;
	}

	buf = wifi_mt7628_tx_begin(dev);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	memcpy(buf, frame, len);
	wifi_mt7628_tx_end(dev, len);

	return 0;
}

static bool wifi_mt7628_mcu_tx_drained(const struct device *dev)
{
	struct wifi_mt7628_data *data = dev->data;

	return wifi_mt7628_read(dev, MT_HIF_TX_RING(MT_TX_RING_MCU) + MT_RING_DMA_IDX) ==
	       data->mcu_tx_next;
}

static int wifi_mt7628_mcu_send(const struct device *dev, uint8_t cmd, uint8_t ext_cmd,
				const void *payload, size_t len, bool wait_reply)
{
	struct wifi_mt7628_data *data = dev->data;
	struct wifi_mt7628_desc *desc = (void *)KSEG1_ADDR(&mcu_tx_descs[data->mcu_tx_next]);
	uint8_t *msg = (void *)KSEG1_ADDR(mcu_tx_msg);
	size_t hdr_len = data->fw_up ? sizeof(struct wifi_mt7628_msg_hdr) : MT_MSG_ROM_HDR_SIZE;
	struct wifi_mt7628_msg_hdr hdr = {
		.len = sys_cpu_to_le16(hdr_len + len),
		.port = sys_cpu_to_le16(MT_MSG_PORT_CMD),
		.cmd = cmd,
		.type = MT_MSG_TYPE_CMD,
		.mode = MT_MSG_MODE_NONE,
	};

	if (hdr_len + len > MT_MSG_MAX) {
		return -EMSGSIZE;
	}

	if (cmd == MT_CMD_DOWNLOAD_DATA) {
		hdr.port = sys_cpu_to_le16(MT_MSG_PORT_DATA);
	}

	if (cmd == MT_CMD_EXTENDED) {
		hdr.mode = MT_MSG_MODE_SET;
		hdr.ext_cmd = ext_cmd;
		hdr.ext_ack = 1U;
	}

	/* One message buffer: the previous message must have left it. */
	if (!WAIT_FOR(wifi_mt7628_mcu_tx_drained(dev), MT_MCU_DRAIN_TIMEOUT_US, k_busy_wait(10))) {
		LOG_ERR("MCU queue stuck");
		return -ETIMEDOUT;
	}

	data->seq = data->seq % MT_MSG_SEQ_MAX + 1U;
	hdr.seq = data->seq;

	memcpy(msg, &hdr, hdr_len);
	if (len > 0U) {
		memcpy(&msg[hdr_len], payload, len);
	}

	*desc = (struct wifi_mt7628_desc){
		.buf = PHYS_ADDR(msg),
		.ctrl = FIELD_PREP(MT_DESC_LEN, hdr_len + len) | MT_DESC_LAST,
	};

	if (wait_reply) {
		k_sem_reset(&data->mcu_reply);
		data->reply_seq = data->seq;
	}

	data->mcu_tx_next = (data->mcu_tx_next + 1U) % MT_MCU_TX_DESCS;
	wifi_mt7628_write(dev, MT_HIF_TX_RING(MT_TX_RING_MCU) + MT_RING_CPU_IDX, data->mcu_tx_next);

	if (wait_reply && k_sem_take(&data->mcu_reply, MT_MCU_REPLY_TIMEOUT) != 0) {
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

static int wifi_mt7628_cal_load(const struct device *dev)
{
	const struct wifi_mt7628_config *cfg = dev->config;
	struct wifi_mt7628_data *data = dev->data;
	uint8_t antennas;
	uint8_t rx_paths;
	uint8_t tx_paths;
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

	if (sys_get_le16(&data->cal[MT_CAL_CHIP_ID]) != 0x7628U) {
		LOG_ERR("No calibration data (chip ID %04x)",
			sys_get_le16(&data->cal[MT_CAL_CHIP_ID]));
		return -EINVAL;
	}

	memcpy(data->mac_addr, &data->cal[MT_CAL_MAC_ADDR], sizeof(data->mac_addr));

	/* Two spatial streams unless the board wires a single antenna path */
	data->streams = 2U;
	antennas = data->cal[MT_CAL_ANTENNAS];
	rx_paths = FIELD_GET(MT_CAL_ANTENNAS_RX, antennas);
	tx_paths = FIELD_GET(MT_CAL_ANTENNAS_TX, antennas);
	if (rx_paths == 1U || tx_paths == 1U) {
		data->streams = 1U;
	}

	return 0;
}

/* Abort whatever the transmit FIFO still holds from an earlier run. */
static void wifi_mt7628_txfifo_reset(const struct device *dev)
{
	wifi_mt7628_update(dev, MT_TXFIFO_RESET,
			   MT_TXFIFO_ABORT | MT_TXFIFO_FLUSH | MT_TXFIFO_ABORT_DONE |
				   MT_TXFIFO_FLUSH_DONE,
			   0U);

	wifi_mt7628_update(dev, MT_HIF_DMA_CFG, 0U, MT_HIF_DMA_TX_EOF);
	wifi_mt7628_update(dev, MT_TXFIFO_RESET, 0U, MT_TXFIFO_ABORT);
	(void)wifi_mt7628_wait(dev, MT_TXFIFO_RESET, MT_TXFIFO_ABORT_DONE, MT_TXFIFO_ABORT_DONE,
			       MT_STATE_TIMEOUT_US);

	wifi_mt7628_update(dev, MT_TXFIFO_RESET, 0U, MT_TXFIFO_FLUSH);
	wifi_mt7628_update(dev, MT_HIF_DMA_CFG, 0U, MT_HIF_DMA_SW_RESET);
	(void)wifi_mt7628_wait(dev, MT_TXFIFO_RESET, MT_TXFIFO_FLUSH_DONE, MT_TXFIFO_FLUSH_DONE,
			       MT_STATE_TIMEOUT_US);

	wifi_mt7628_update(dev, MT_TXFIFO_RESET, MT_TXFIFO_ABORT | MT_TXFIFO_FLUSH, 0U);
}

static void wifi_mt7628_dma_setup(const struct device *dev)
{
	struct wifi_mt7628_data *data = dev->data;
	struct wifi_mt7628_desc *tx;

	wifi_mt7628_update(
		dev, MT_HIF_DMA_CFG,
		MT_HIF_DMA_TX_EN | MT_HIF_DMA_RX_EN | MT_HIF_DMA_BURST | MT_HIF_DMA_TX_WB_DONE, 0U);
	wifi_mt7628_write(dev, MT_HIF_DMA_IDX_RESET, UINT32_MAX);
	wifi_mt7628_txfifo_reset(dev);

	tx = wifi_mt7628_uncached(mcu_tx_descs, sizeof(mcu_tx_descs));
	(void)wifi_mt7628_uncached(mcu_tx_msg, sizeof(mcu_tx_msg));
	for (uint16_t i = 0U; i < MT_MCU_TX_DESCS; i++) {
		tx[i] = (struct wifi_mt7628_desc){.ctrl = MT_DESC_DONE};
	}

	data->mcu_tx_next = 0U;
	wifi_mt7628_write(dev, MT_HIF_TX_RING(MT_TX_RING_MCU) + MT_RING_BASE, PHYS_ADDR(tx));
	wifi_mt7628_write(dev, MT_HIF_TX_RING(MT_TX_RING_MCU) + MT_RING_COUNT, MT_MCU_TX_DESCS);
	wifi_mt7628_write(dev, MT_HIF_TX_RING(MT_TX_RING_MCU) + MT_RING_CPU_IDX, 0U);

	tx = wifi_mt7628_uncached(data_tx_descs, sizeof(data_tx_descs));
	(void)wifi_mt7628_uncached(data_tx_bufs, sizeof(data_tx_bufs));
	for (uint16_t i = 0U; i < MT_DATA_TX_DESCS; i++) {
		tx[i] = (struct wifi_mt7628_desc){.ctrl = MT_DESC_DONE};
	}

	data->data_tx_next = 0U;
	wifi_mt7628_write(dev, MT_HIF_TX_RING(MT_TX_RING_VOICE) + MT_RING_BASE, PHYS_ADDR(tx));
	wifi_mt7628_write(dev, MT_HIF_TX_RING(MT_TX_RING_VOICE) + MT_RING_COUNT, MT_DATA_TX_DESCS);
	wifi_mt7628_write(dev, MT_HIF_TX_RING(MT_TX_RING_VOICE) + MT_RING_CPU_IDX, 0U);

#ifdef CONFIG_WIFI_MT7628_AP
	tx = wifi_mt7628_uncached(beacon_tx_descs, sizeof(beacon_tx_descs));
	(void)wifi_mt7628_uncached(beacon_tx_buf, sizeof(beacon_tx_buf));
	for (uint16_t i = 0U; i < MT_AP_BEACON_TX_DESCS; i++) {
		tx[i] = (struct wifi_mt7628_desc){.ctrl = MT_DESC_DONE};
	}

	data->ap.beacon_tx_next = 0U;
	wifi_mt7628_write(dev, MT_HIF_TX_RING(MT_TX_RING_BEACON) + MT_RING_BASE, PHYS_ADDR(tx));
	wifi_mt7628_write(dev, MT_HIF_TX_RING(MT_TX_RING_BEACON) + MT_RING_COUNT,
			  MT_AP_BEACON_TX_DESCS);
	wifi_mt7628_write(dev, MT_HIF_TX_RING(MT_TX_RING_BEACON) + MT_RING_CPU_IDX, 0U);
#endif

	wifi_mt7628_rx_ring_setup(dev, MT_RX_RING_DATA, data_rx_descs, data_rx_bufs,
				  MT_DATA_RX_DESCS);
	wifi_mt7628_rx_ring_setup(dev, MT_RX_RING_MCU, mcu_rx_descs, mcu_rx_bufs, MT_MCU_RX_DESCS);

	wifi_mt7628_write(dev, MT_HIF_INT_DELAY, 0U);
	wifi_mt7628_write(dev, MT_HIF_DMA_CFG, MT_HIF_DMA_CFG_DEFAULT);
}

static void wifi_mt7628_dma_enable(const struct device *dev)
{
	wifi_mt7628_update(dev, MT_ARB_CTRL, MT_ARB_CTRL_TX_HALT | MT_ARB_CTRL_RX_HALT, 0U);
	wifi_mt7628_write(dev, MT_ARB_TX_ENABLE, UINT32_MAX);
	wifi_mt7628_update(dev, MT_ARB_RX_CTRL, 0U, MT_ARB_RX_ENABLE);

	(void)wifi_mt7628_wait(dev, MT_HIF_DMA_CFG, MT_HIF_DMA_TX_BUSY | MT_HIF_DMA_RX_BUSY, 0U,
			       1000U);
	k_busy_wait(100);

	wifi_mt7628_update(dev, MT_HIF_DMA_CFG, 0U,
			   MT_HIF_DMA_TX_EN | MT_HIF_DMA_RX_EN | MT_HIF_DMA_BURST |
				   MT_HIF_DMA_TX_WB_DONE);

	/* Clear the redirection the packet buffer keeps per station entry */
	for (uint32_t tag = 0U; tag < MT_PSE_REDIRECT_TAGS; tag++) {
		uint32_t request = MT_PSE_REDIRECT_BUSY | MT_PSE_REDIRECT_WRITE;

		request |= FIELD_PREP(MT_PSE_REDIRECT_TAG, tag);
		wifi_mt7628_write(dev, MT_PSE_REDIRECT, request);
		(void)wifi_mt7628_wait(dev, MT_PSE_REDIRECT, MT_PSE_REDIRECT_BUSY, 0U, 5000U);
	}
}

static int wifi_mt7628_fw_download(const struct device *dev, const uint8_t *image, size_t len)
{
	const struct wifi_mt7628_download_req begin = {
		.addr = sys_cpu_to_le32(MT_FW_LOAD_ADDR),
		.len = sys_cpu_to_le32(len),
		.flags = sys_cpu_to_le32(MT_FW_DOWNLOAD_ACK),
	};
	const struct wifi_mt7628_start_req start = {
		.use_addr = sys_cpu_to_le32(1U),
		.addr = sys_cpu_to_le32(MT_FW_LOAD_ADDR),
	};
	int ret;

	ret = wifi_mt7628_mcu_send(dev, MT_CMD_DOWNLOAD_BEGIN, 0U, &begin, sizeof(begin), true);
	if (ret != 0) {
		return ret;
	}

	while (len > 0U) {
		size_t part = MIN(len, MT_MSG_MAX - sizeof(struct wifi_mt7628_msg_hdr));

		ret = wifi_mt7628_mcu_send(dev, MT_CMD_DOWNLOAD_DATA, 0U, image, part, false);
		if (ret != 0) {
			return ret;
		}

		image += part;
		len -= part;
	}

	return wifi_mt7628_mcu_send(dev, MT_CMD_FW_START, 0U, &start, sizeof(start), true);
}

static int wifi_mt7628_fw_start(const struct device *dev)
{
	struct wifi_mt7628_data *data = dev->data;
	bool e1 = (wifi_mt7628_read(dev, MT_TOP_HW_VERSION) & 0xffffU) == MT_HW_VERSION_E1;
	const uint8_t *image = e1 ? wifi_mt7628_fw_e1 : wifi_mt7628_fw_e2;
	size_t size = e1 ? sizeof(wifi_mt7628_fw_e1) : sizeof(wifi_mt7628_fw_e2);
	const struct wifi_mt7628_fw_trailer *trailer =
		(const void *)(image + size - sizeof(struct wifi_mt7628_fw_trailer));
	size_t len = sys_le32_to_cpu(trailer->len) + MT_FW_CHECKSUM_SIZE;
	int ret;

	if (len > size) {
		LOG_ERR("Invalid firmware image");
		return -EINVAL;
	}

	LOG_INF("Firmware %.*s, built %.*s", (int)sizeof(trailer->version), trailer->version,
		(int)sizeof(trailer->build_date), trailer->build_date);

	wifi_mt7628_write(dev, MT_ROM_DOWNLOAD_CTRL, MT_ROM_DOWNLOAD_ENABLE);
	wifi_mt7628_write(dev, MT_ROM_DOWNLOAD_CTRL, MT_ROM_DOWNLOAD_ENABLE);
	k_busy_wait(1);

	/* The scheduler is not set up yet: send everything on the MCU queue. */
	wifi_mt7628_update(dev, MT_SCH_CTRL, MT_SCH_CTRL_FORCE_QUEUE,
			   MT_SCH_CTRL_BYPASS |
				   FIELD_PREP(MT_SCH_CTRL_FORCE_QUEUE, MT_TX_RING_MCU));

	if ((wifi_mt7628_read(dev, MT_TOP_BOOT_STATE) & MT_TOP_BOOT_FW_UP) == 0U) {
		if (!wifi_mt7628_wait(dev, MT_TOP_BOOT_STATE,
				      MT_TOP_BOOT_ROM_IDLE | MT_TOP_BOOT_FW_UP,
				      MT_TOP_BOOT_ROM_IDLE, MT_STATE_TIMEOUT_US)) {
			LOG_ERR("ROM code not ready");
			return -EIO;
		}

		LOG_DBG("Downloading %zu bytes", len);

		ret = wifi_mt7628_fw_download(dev, image, len);
		if (ret != 0) {
			LOG_ERR("Firmware download failed (%d)", ret);
			return ret;
		}

		if (!wifi_mt7628_wait(dev, MT_TOP_BOOT_STATE, MT_TOP_BOOT_FW_UP, MT_TOP_BOOT_FW_UP,
				      MT_STATE_TIMEOUT_US)) {
			LOG_ERR("Firmware did not start");
			return -EIO;
		}
	}

	wifi_mt7628_update(dev, MT_SCH_CTRL, MT_SCH_CTRL_FORCE_QUEUE | MT_SCH_CTRL_BYPASS, 0U);
	wifi_mt7628_update(dev, MT_SCH_CTRL, 0U, MT_SCH_CTRL_RESET);
	wifi_mt7628_update(dev, MT_SCH_CTRL, MT_SCH_CTRL_RESET, 0U);

	data->fw_up = true;

	return 0;
}

/* Split the packet buffer between the transmit queues. */
static void wifi_mt7628_sched_setup(const struct device *dev)
{
	uint32_t total = FIELD_GET(MT_PSE_HIF_QUOTA_MAX, wifi_mt7628_read(dev, MT_PSE_HIF_QUOTA));
	uint32_t reserved = 0U;

	wifi_mt7628_write(dev, MT_SCH_CTRL, 0U);
	wifi_mt7628_write(dev, MT_PSE_FREE_PRIO, MT_PSE_FREE_PRIO_VALUE);

	wifi_mt7628_write(dev, MT_SCH_HIGH_PRIO_LO, MT_SCH_HIGH_PRIO_LO_DEFAULT);
	wifi_mt7628_write(dev, MT_SCH_HIGH_PRIO_HI, MT_SCH_HIGH_PRIO_HI_DEFAULT);
	wifi_mt7628_write(dev, MT_SCH_QUEUE_PRIO_LO, MT_SCH_QUEUE_PRIO_LO_DEFAULT);
	wifi_mt7628_write(dev, MT_SCH_QUEUE_PRIO_HI, MT_SCH_QUEUE_PRIO_HI_DEFAULT);
	wifi_mt7628_write(dev, MT_SCH_PRIO_MASK, UINT32_MAX);

	/* Pages a queue may always use; the rest is shared by all queues. */
	ARRAY_FOR_EACH(wifi_mt7628_queue_pages, queue) {
		if (wifi_mt7628_queue_pages[queue] != 0U) {
			wifi_mt7628_write(dev, MT_SCH_QUEUE_PAGES(queue),
					  wifi_mt7628_queue_pages[queue]);
			reserved += wifi_mt7628_queue_pages[queue];
		}
	}

	wifi_mt7628_write(dev, MT_SCH_TOTAL_PAGES, total | MT_SCH_TOTAL_PAGES_MODE);
	wifi_mt7628_write(dev, MT_SCH_MAX_FRAME_PAGES, MT_PAGES_FRAME);
	wifi_mt7628_write(dev, MT_SCH_SHARED_PAGES, total - reserved);

	/* A single group that holds every queue */
	wifi_mt7628_write(dev, MT_SCH_GROUP_PAGES(0), total);
	wifi_mt7628_write(dev, MT_SCH_GROUP_QUEUES(0), GENMASK(15, 0));

	for (uint32_t i = 0U; i < MT_SCH_AIRTIME_LIMITS; i++) {
		wifi_mt7628_write(dev, MT_SCH_AIRTIME_LIMIT(i), MT_SCH_AIRTIME_UNLIMITED);
	}

	wifi_mt7628_update(dev, MT_SCH_CTRL, 0U, MT_SCH_CTRL_ENABLE);
}

/* Hand the firmware its calibration bytes as (offset, value) entries. */
static int wifi_mt7628_cal_send(const struct device *dev)
{
	static struct wifi_mt7628_cal_req req;
	struct wifi_mt7628_data *data = dev->data;
	uint32_t count = 0U;

	memset(&req, 0, sizeof(req));

	ARRAY_FOR_EACH_PTR(wifi_mt7628_cal_spans, span) {
		for (uint16_t offset = span->first; offset < span->first + span->count; offset++) {
			__ASSERT_NO_MSG(count < MT_CAL_MSG_ENTRIES);

			req.entries[count].offset = sys_cpu_to_le16(offset);
			req.entries[count].value = data->cal[offset];
			count++;
		}
	}

	req.mode = 1U;
	req.last_entry = count - 1U;

	return wifi_mt7628_mcu_send(dev, MT_CMD_EXTENDED, MT_EXT_CMD_CAL_DATA, &req, sizeof(req),
				    true);
}

static void wifi_mt7628_mac_halt(const struct device *dev, bool halt)
{
	if (halt) {
		wifi_mt7628_update(dev, MT_ARB_CTRL, 0U, MT_ARB_CTRL_TX_HALT | MT_ARB_CTRL_RX_HALT);
		wifi_mt7628_write(dev, MT_ARB_TX_ENABLE, 0U);
		wifi_mt7628_update(dev, MT_ARB_RX_CTRL, MT_ARB_RX_ENABLE, 0U);
	} else {
		wifi_mt7628_update(dev, MT_ARB_CTRL, MT_ARB_CTRL_TX_HALT | MT_ARB_CTRL_RX_HALT, 0U);
		wifi_mt7628_write(dev, MT_ARB_TX_ENABLE, UINT32_MAX);
		wifi_mt7628_update(dev, MT_ARB_RX_CTRL, 0U, MT_ARB_RX_ENABLE);
	}
}

static void wifi_mt7628_sta_commit(const struct device *dev, uint8_t idx, uint32_t what)
{
	wifi_mt7628_update(dev, MT_STA_UPDATE, MT_STA_UPDATE_INDEX, idx | what);
	(void)wifi_mt7628_wait(dev, MT_STA_UPDATE, MT_STA_UPDATE_BUSY, 0U, 5000U);
}

/* The transmit record of a station may only change while data queues are held. */
static void wifi_mt7628_sta_tx_info_clear(const struct device *dev, uint8_t idx, uint8_t first,
					  uint8_t last)
{
	wifi_mt7628_update(dev, MT_ARB_TX_DISABLE, 0U, MT_ARB_TX_DATA);

	for (uint32_t word = first; word <= last; word++) {
		wifi_mt7628_write(dev, MT_STA_TX_INFO(idx) + word * 4U, 0U);
	}

	wifi_mt7628_sta_commit(dev, idx, MT_STA_UPDATE_TX_INFO);
	wifi_mt7628_update(dev, MT_ARB_TX_ENABLE, 0U, MT_ARB_TX_DATA);
}

/* Empty a station entry and link it to its records in the packet buffer. */
static void wifi_mt7628_sta_reset(const struct device *dev, uint8_t idx)
{
	uint32_t tx_info = (MT_STA_TX_INFO(idx) - MT_TABLE_WINDOW_START) / MT_STA_PAGE_SIZE;
	uint32_t key = (MT_STA_KEY(idx) - MT_TABLE_WINDOW_START) / MT_STA_PAGE_SIZE;
	uint32_t stat = (MT_STA_STAT(idx) - MT_TABLE_WINDOW_START) / MT_STA_PAGE_SIZE;
	uint32_t tx_slot = idx % (MT_STA_PAGE_SIZE / MT_STA_TX_INFO_SIZE);
	uint32_t key_slot = 2U * (idx % (MT_STA_PAGE_SIZE / MT_STA_KEY_SIZE));
	uint32_t stat_slot = idx % (MT_STA_PAGE_SIZE / MT_STA_STAT_SIZE);
	uint32_t word0 = MT_STA_W0_MATCH_A1 | MT_STA_W0_MATCH_A2 | MT_STA_W0_VALID;
	uint32_t word3 = MT_STA_W3_KEEP_PSM;
	uint32_t word4 = 0U;

	word3 |= FIELD_PREP(MT_STA_W3_TX_PAGE, tx_info);
	word3 |= FIELD_PREP(MT_STA_W3_TX_SLOT, tx_slot);
	word3 |= FIELD_PREP(MT_STA_W3_STAT_PAGE, stat);

	word4 |= FIELD_PREP(MT_STA_W4_KEY_PAGE, key);
	word4 |= FIELD_PREP(MT_STA_W4_KEY_SLOT, key_slot);
	word4 |= FIELD_PREP(MT_STA_W4_STAT_SLOT, stat_slot);

	(void)wifi_mt7628_wait(dev, MT_STA_UPDATE, MT_STA_UPDATE_BUSY, 0U, 5000U);

	wifi_mt7628_write(dev, MT_STA_ENTRY(idx) + 0x0, word0);
	wifi_mt7628_write(dev, MT_STA_ENTRY(idx) + 0x4, 0U);
	wifi_mt7628_write(dev, MT_STA_ENTRY(idx) + 0x8, 0U);

	wifi_mt7628_update(dev, MT_STA_PSM_UNLOCK, 0U, MT_STA_PSM_UNLOCK_EN);
	wifi_mt7628_write(dev, MT_STA_ENTRY(idx) + 0xc, word3);
	wifi_mt7628_write(dev, MT_STA_ENTRY(idx) + 0x10, word4);
	wifi_mt7628_update(dev, MT_STA_PSM_UNLOCK, MT_STA_PSM_UNLOCK_EN, 0U);

	/* Block ack state, then the rate words */
	wifi_mt7628_write(dev, MT_STA_TX_INFO(idx) + 15U * 4U, 0U);
	wifi_mt7628_sta_tx_info_clear(dev, idx, 2U, 4U);

	wifi_mt7628_sta_commit(dev, idx, MT_STA_UPDATE_RX_CLEAR);
	wifi_mt7628_sta_commit(dev, idx, MT_STA_UPDATE_TX_CLEAR);
	wifi_mt7628_sta_commit(dev, idx, MT_STA_UPDATE_ADM_CLEAR);
}

/* Give a station entry its peer address. */
static void wifi_mt7628_sta_assign(const struct device *dev, uint8_t idx, const uint8_t *addr)
{
	(void)wifi_mt7628_wait(dev, MT_STA_UPDATE, MT_STA_UPDATE_BUSY, 0U, 5000U);

	wifi_mt7628_update(dev, MT_STA_ENTRY(idx) + 0x0, 0U,
			   FIELD_PREP(MT_STA_W0_ADDR_HI, sys_get_le16(&addr[4])));
	wifi_mt7628_update(dev, MT_STA_ENTRY(idx) + 0x4, 0U, sys_get_le32(&addr[0]));
	wifi_mt7628_update(dev, MT_STA_ENTRY(idx) + 0x8, 0U, MT_STA_W2_ADMISSION);

	wifi_mt7628_sta_tx_info_clear(dev, idx, 0U, MT_STA_TX_INFO_SIZE / 4U - 1U);

	for (uint32_t ofs = 0U; ofs < MT_STA_KEY_SIZE; ofs += 4U) {
		wifi_mt7628_write(dev, MT_STA_KEY(idx) + ofs, 0U);
	}

	for (uint32_t ofs = 0U; ofs < MT_STA_STAT_SIZE; ofs += 4U) {
		wifi_mt7628_write(dev, MT_STA_STAT(idx) + ofs, 0U);
	}

	wifi_mt7628_sta_commit(dev, idx, MT_STA_UPDATE_ADM_CLEAR);
}

/* Give a station entry a CCMP key, or take its key away with NULL. */
static void wifi_mt7628_sta_set_key(const struct device *dev, uint8_t idx, uint8_t key_index,
				    uint32_t cipher, const uint8_t *key)
{
	uint8_t record[MT_STA_KEY_DATA_SIZE] = {0};
	uint32_t valid = 0U;

	if (cipher != MT_CIPHER_NONE) {
		memcpy(record, key, MT_CIPHER_KEY_SIZE);
		valid = MT_STA_W0_KEY_VALID | FIELD_PREP(MT_STA_W0_KEY_INDEX, key_index);
	}

	/* The radio wants the receive MIC key of TKIP before the transmit one. */
	if (cipher == MT_CIPHER_TKIP) {
		memcpy(&record[MT_TKIP_RECORD_RX_MIC], &key[MT_TKIP_KEY_RX_MIC],
		       MT_TKIP_MIC_KEY_SIZE);
		memcpy(&record[MT_TKIP_RECORD_TX_MIC], &key[MT_TKIP_KEY_TX_MIC],
		       MT_TKIP_MIC_KEY_SIZE);
	}

	for (uint32_t ofs = 0U; ofs < sizeof(record); ofs += 4U) {
		wifi_mt7628_write(dev, MT_STA_KEY(idx) + ofs, sys_get_le32(&record[ofs]));
	}

	wifi_mt7628_update(dev, MT_STA_ENTRY(idx) + 0x8, MT_STA_W2_CIPHER,
			   FIELD_PREP(MT_STA_W2_CIPHER, cipher));
	wifi_mt7628_update(dev, MT_STA_ENTRY(idx) + 0x0, MT_STA_W0_KEY_VALID | MT_STA_W0_KEY_INDEX,
			   valid);
}

/* Aggregation and automatic rate fallback */
static void wifi_mt7628_agg_setup(const struct device *dev)
{
	uint32_t ctrl = MT_AGG_CTRL_NO_BA_RULE;
	uint32_t retry = 0U;
	uint32_t rate_ctrl = MT_AGG_RATE_CTRL_DN_EN;

	ctrl |= FIELD_PREP(MT_AGG_CTRL_BAR_RATE, MT_RATE_CODE_OFDM_6M);
	ctrl |= FIELD_PREP(MT_AGG_CTRL_CFEND_RATE, MT_RATE_CODE_OFDM_24M);

	retry |= FIELD_PREP(MT_AGG_RETRY_BAR_LIMIT, 1);
	retry |= FIELD_PREP(MT_AGG_RETRY_RTS_LIMIT, 15);

	rate_ctrl |= FIELD_PREP(MT_AGG_RATE_CTRL_DN_RATIO, 1);
	rate_ctrl |= FIELD_PREP(MT_AGG_RATE_CTRL_RTS_STEP, 2);
	rate_ctrl |= FIELD_PREP(MT_AGG_RATE_CTRL_UP_EXTRA, 4);
	wifi_mt7628_write(dev, MT_AGG_FRAME_LIMIT(0), MT_AGG_FRAMES_PER_AC(24U));
	wifi_mt7628_write(dev, MT_AGG_FRAME_LIMIT(1), MT_AGG_FRAMES_PER_AC(24U));
	wifi_mt7628_write(dev, MT_AGG_WINDOW_SIZE(0), MT_AGG_WINDOWS(4U, 8U, 12U, 16U));
	wifi_mt7628_write(dev, MT_AGG_WINDOW_SIZE(1), MT_AGG_WINDOWS(20U, 24U, 28U, 32U));

	wifi_mt7628_write(dev, MT_AGG_CTRL, ctrl);
	wifi_mt7628_write(dev, MT_AGG_RETRY, retry);
	wifi_mt7628_update(dev, MT_AGG_RTS, MT_AGG_RTS_FRAMES, FIELD_PREP(MT_AGG_RTS_FRAMES, 3));
	wifi_mt7628_update(dev, MT_AGG_QUIRKS, 0U, MT_AGG_QUIRKS_MT7628);

	wifi_mt7628_write(dev, MT_AGG_RATE_UP_LIMIT,
			  MT_AGG_RATE_STEPS(7U, 2U, 2U, 2U, 1U, 1U, 1U, 1U));
	wifi_mt7628_write(dev, MT_AGG_RATE_DN_LIMIT,
			  MT_AGG_RATE_STEPS(1U, 1U, 1U, 1U, 1U, 1U, 1U, 1U));
	wifi_mt7628_write(dev, MT_AGG_RATE_CTRL, rate_ctrl);
}

static void wifi_mt7628_tx_setup(const struct device *dev)
{
	uint32_t status_batch = FIELD_PREP(MT_TXDMA_STATUS_TIMEOUT, 1) | MT_TXDMA_STATUS_COUNT;
	uint32_t tx_req = MT_TMAC_TX_REQ_MT7628;

	tx_req |= FIELD_PREP(MT_TMAC_TX_REQ_CCA, MT_TMAC_TX_REQ_CCA_PREAMBLE);

	wifi_mt7628_update(dev, MT_TMAC_CTRL, 0U, MT_TMAC_CTRL_SETUP);
	wifi_mt7628_update(dev, MT_TMAC_TX_REQ, MT_TMAC_TX_REQ_CCA, tx_req);
	wifi_mt7628_update(dev, MT_TMAC_PROTECT, 0U, MT_TMAC_PROTECT_SPE);

	wifi_mt7628_write(dev, MT_TXDMA_STATUS_MCU, status_batch);
	wifi_mt7628_write(dev, MT_TXDMA_STATUS_HOST, status_batch | MT_TXDMA_STATUS_QUEUES);

	wifi_mt7628_write(dev, MT_TX_TEMPLATE(1), 0U);
	wifi_mt7628_write(dev, MT_TX_TEMPLATE(2), 0U);
	wifi_mt7628_write(dev, MT_TX_TEMPLATE(3),
			  FIELD_PREP(MT_TXD3_ATTEMPTS, MT_TXD3_ATTEMPTS_MAX));
	wifi_mt7628_write(dev, MT_TX_TEMPLATE(4), 0U);
	wifi_mt7628_write(dev, MT_TX_TEMPLATE(5), MT_TXD5_SW_POWER_SAVE);
}

/* Received frames go to the host with all their status groups. */
static void wifi_mt7628_rx_setup(const struct device *dev)
{
	wifi_mt7628_write(dev, MT_RXDMA_CTRL,
			  MT_RXDMA_CTRL_DROP_VEC | FIELD_PREP(MT_RXDMA_CTRL_MAX_LEN, 4096));
	wifi_mt7628_update(dev, MT_RXDMA_VEC_DEST, BIT(0), BIT(13));
	wifi_mt7628_update(dev, MT_RXDMA_TIMING_DEST, BIT(1) | BIT(0), BIT(13));
	wifi_mt7628_update(dev, MT_RXDMA_MCU_INFO, 0U, MT_RXDMA_MCU_INFO_GROUPS);
	wifi_mt7628_write(dev, MT_RXDMA_FRAME_DEST, MT_RXDMA_FRAME_DEST_HOST);
	wifi_mt7628_update(dev, MT_RXFIFO_INFO, 0U, MT_RXFIFO_INFO_GROUPS);

	wifi_mt7628_update(dev, MT_RMAC_TIMING_MEAS, MT_RMAC_TIMING_MEAS_EN, 0U);
	wifi_mt7628_update(dev, MT_RMAC_CTRL, MT_RMAC_CTRL_BSS_MASK,
			   MT_RMAC_CTRL_LONG_LEN | FIELD_PREP(MT_RMAC_CTRL_BSS_MASK, 2));
	wifi_mt7628_update(dev, MT_RMAC_LEN_LIMIT, MT_RMAC_LEN_LIMIT_MASK, MT_RMAC_LEN_LIMIT_VALUE);
	wifi_mt7628_write(dev, MT_RMAC_FILTER_EXT, 0U);
	wifi_mt7628_write(dev, MT_TMAC_RX_REQ_DELAY, 4U);
}

static void wifi_mt7628_mac_setup(const struct device *dev)
{
	static const uint8_t broadcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
	struct wifi_mt7628_data *data = dev->data;
	uint32_t rx_streams;
	uint32_t accept;
	uint32_t drop;

	wifi_mt7628_agg_setup(dev);
	wifi_mt7628_tx_setup(dev);
	wifi_mt7628_rx_setup(dev);

	wifi_mt7628_update(dev, MT_STA_RX_MOVE, 0U, MT_STA_RX_MOVE_MODE);
	wifi_mt7628_update(dev, MT_SEC_CTRL, MT_SEC_CTRL_RESET, 0U);
	wifi_mt7628_update(dev, MT_LPON_BSS_MODE, MT_LPON_BSS_MODE_MASK,
			   FIELD_PREP(MT_LPON_BSS_MODE_MASK, 2));
	wifi_mt7628_update(dev, MT_LPON_SUB_BEACON, MT_LPON_SUB_BEACON_TIME, 5U * (20U + 4096U));

	rx_streams = FIELD_PREP(MT_RMAC_STREAMS_SMPS, 3);
	rx_streams |= FIELD_PREP(MT_RMAC_STREAMS_RX, BIT_MASK(data->streams));
	wifi_mt7628_update(dev, MT_RMAC_STREAMS, MT_RMAC_STREAMS_SMPS | MT_RMAC_STREAMS_RX,
			   rx_streams);
	wifi_mt7628_update(dev, MT_TMAC_CTRL, MT_TMAC_CTRL_TX_STREAMS,
			   FIELD_PREP(MT_TMAC_CTRL_TX_STREAMS, data->streams - 1U));

	wifi_mt7628_write(dev, MT_TABLE_WINDOW_SELECT, MT_TABLE_WINDOW_TARGET);
	for (uint32_t idx = 0U; idx < MT_STA_COUNT; idx++) {
		wifi_mt7628_sta_reset(dev, idx);
	}

	wifi_mt7628_sta_assign(dev, MT_STA_BROADCAST, broadcast);

	/* Take beacons and broadcasts of any network, but no control frames. */
	accept = MT_RMAC_DROP_STBC_MULTI | MT_RMAC_DROP_PROBE_REQ | MT_RMAC_DROP_MCAST |
		 MT_RMAC_DROP_BCAST;
	accept |= MT_RMAC_DROP_MCAST_MISS | MT_RMAC_DROP_A2_BSSID | MT_RMAC_DROP_BEACON |
		  MT_RMAC_DROP_REPORT;
	accept |= MT_RMAC_DROP_DUPLICATE | MT_RMAC_DROP_OTHER_BSS | MT_RMAC_DROP_CTL_UNKNOWN;

	drop = MT_RMAC_DROP_BAD_FCS | MT_RMAC_DROP_A3_ADDR | MT_RMAC_DROP_A3_BSSID |
	       MT_RMAC_DROP_CTL_OTHER;
	drop |= MT_RMAC_DROP_CTS | MT_RMAC_DROP_RTS | MT_RMAC_DROP_OTHER_TIM | MT_RMAC_DROP_NDPA;

	wifi_mt7628_update(dev, MT_RMAC_FILTER, accept, drop);

	wifi_mt7628_write(dev, MT_RMAC_OWN_ADDR_LO(0), sys_get_le32(&data->mac_addr[0]));
	wifi_mt7628_write(dev, MT_RMAC_OWN_ADDR_HI(0),
			  sys_get_le16(&data->mac_addr[4]) | MT_RMAC_OWN_ADDR_VALID);
}

/* Highest power the calibration data allows, in half dBm */
static uint8_t wifi_mt7628_cal_max_power(const struct device *dev)
{
	struct wifi_mt7628_data *data = dev->data;
	int32_t power = data->cal[MT_CAL_TARGET_PWR] & MT_CAL_PWR_VALUE;
	int32_t boost = 0;
	uint8_t boosted = MT_CAL_PWR_VALID | MT_CAL_PWR_POSITIVE;

	if ((data->cal[MT_CAL_TARGET_PWR] & MT_CAL_TARGET_NEGATIVE) != 0U) {
		power = -power;
	}

	for (size_t i = 0U; i < MT_CAL_RATE_PWR_LEN; i++) {
		uint8_t delta = data->cal[MT_CAL_RATE_PWR + i];

		if ((delta & boosted) == boosted) {
			boost = MAX(boost, (int32_t)(delta & MT_CAL_PWR_VALUE));
		}
	}

	return CLAMP(power + boost, 0, 127);
}

/* Tune to a 20 MHz channel of the 2.4 GHz band. */
static int wifi_mt7628_set_channel(const struct device *dev, uint8_t channel)
{
	struct wifi_mt7628_data *data = dev->data;
	struct wifi_mt7628_channel_req chan_req = {
		.primary = channel,
		.center = channel,
		.tx_streams = data->streams,
		.rx_streams = data->streams,
	};
	struct wifi_mt7628_power_req power_req = {
		.channel = channel,
		.tssi = data->cal[MT_CAL_TSSI],
		.temp_comp = data->cal[MT_CAL_TEMP_COMP],
		.target_power = {data->cal[MT_CAL_TARGET_PWR], data->cal[MT_CAL_TARGET_PWR_1]},
		.bw40_delta = data->cal[MT_CAL_BW40_DELTA],
	};
	int ret;

	memset(chan_req.power, wifi_mt7628_cal_max_power(dev), sizeof(chan_req.power));

	memcpy(power_req.rate_delta, &data->cal[MT_CAL_RATE_PWR], sizeof(power_req.rate_delta));
	memcpy(power_req.channel_delta[0], &data->cal[MT_CAL_CHAN_DELTA_0], MT_CAL_CHAN_DELTA_LEN);
	memcpy(power_req.channel_delta[1], &data->cal[MT_CAL_CHAN_DELTA_1], MT_CAL_CHAN_DELTA_LEN);
	memcpy(power_req.temp_steps, &data->cal[MT_CAL_TEMP_STEPS], sizeof(power_req.temp_steps));

	wifi_mt7628_mac_halt(dev, true);
	wifi_mt7628_update(dev, MT_AGG_BANDWIDTH, MT_AGG_BANDWIDTH_MODE, 0U);

	ret = wifi_mt7628_mcu_send(dev, MT_CMD_EXTENDED, MT_EXT_CMD_CHANNEL, &chan_req,
				   sizeof(chan_req), true);
	if (ret == 0) {
		ret = wifi_mt7628_mcu_send(dev, MT_CMD_EXTENDED, MT_EXT_CMD_TX_POWER, &power_req,
					   sizeof(power_req), true);
	}

	if (ret == 0) {
		wifi_mt7628_write(dev, MT_RMAC_CHANNEL, (channel - 1U) << 1);
		wifi_mt7628_write(dev, MT_TMAC_TIMEOUT_CCK, MT_TMAC_TIMEOUT(231U, 48U));
		wifi_mt7628_write(dev, MT_TMAC_TIMEOUT_OFDM, MT_TMAC_TIMEOUT(60U, 24U));
		wifi_mt7628_write(dev, MT_TMAC_IFS,
				  MT_TMAC_IFS_VALUE(360U, 2U, MT_SIFS_TIME_US, MT_SLOT_TIME_US));
	}

	wifi_mt7628_mac_halt(dev, false);

	return ret;
}

static int wifi_mt7628_scan_probe(const struct device *dev)
{
	struct wifi_mt7628_data *data = dev->data;
	struct wifi_mt7628_probe_req req = {
		.frame_control = {FIELD_PREP(MT_DOT11_FC_TYPE_SUBTYPE, MT_DOT11_FC_PROBE_REQ)},
		.receiver = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff},
		.bssid = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff},
		.ssid_ie = {MT_DOT11_IE_SSID, 0},
		.rates_ie = {MT_DOT11_IE_RATES, sizeof(req.rates)},
		.rates = MT_DOT11_RATES,
		.ext_rates_ie = {MT_DOT11_IE_EXT_RATES, sizeof(req.ext_rates)},
		.ext_rates = MT_DOT11_EXT_RATES,
	};

	memcpy(req.sender, data->mac_addr, sizeof(req.sender));

	return wifi_mt7628_tx_frame(dev, &req, sizeof(req));
}

static void wifi_mt7628_scan_finish(const struct device *dev, int status)
{
	struct wifi_mt7628_data *data = dev->data;
	scan_result_cb_t cb = data->scan_cb;

	/* The receive thread adds no more results from here on. */
	data->scan_cb = NULL;

	if (wifi_mt7628_set_channel(dev, data->channel) != 0) {
		LOG_ERR("Failed to leave the last scanned channel");
	}

	for (uint8_t i = 0U; i < data->scan_count; i++) {
		cb(data->iface, 0, &data->scan_results[i]);
	}

	cb(data->iface, status, NULL);
}

/* Move to the next channel, ask its networks to answer and listen for a while. */
static void wifi_mt7628_scan_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct wifi_mt7628_data *data = CONTAINER_OF(dwork, struct wifi_mt7628_data, scan_work);
	const struct device *dev = data->dev;
	int ret;

	if (data->scan_channel == MT_SCAN_LAST_CHANNEL) {
		wifi_mt7628_scan_finish(dev, 0);
		return;
	}

	data->scan_channel++;

	ret = wifi_mt7628_set_channel(dev, data->scan_channel);
	if (ret != 0) {
		wifi_mt7628_scan_finish(dev, ret);
		return;
	}

	if (data->scan_active) {
		ret = wifi_mt7628_scan_probe(dev);
		if (ret != 0) {
			LOG_WRN("No probe request on channel %u (%d)", data->scan_channel, ret);
		}
	}

	k_work_schedule(&data->scan_work, MT_SCAN_DWELL);
}

static int wifi_mt7628_scan(const struct device *dev, struct net_if *iface,
			    struct wifi_scan_params *params, scan_result_cb_t cb)
{
	struct wifi_mt7628_data *data = dev->data;

	ARG_UNUSED(iface);

	if (data->scan_cb != NULL) {
		return -EINPROGRESS;
	}

	data->scan_active = params == NULL || params->scan_type == WIFI_SCAN_TYPE_ACTIVE;
	data->scan_channel = 0U;
	data->scan_count = 0U;
	data->scan_cb = cb;

	k_work_schedule(&data->scan_work, K_NO_WAIT);

	return 0;
}

/* Write an information element and return the address after it. */
static uint8_t *wifi_mt7628_ie_put(uint8_t *ie, uint8_t id, const void *body, size_t len)
{
	ie[0] = id;
	ie[1] = len;
	memcpy(&ie[MT_DOT11_IE_HDR_SIZE], body, len);

	return &ie[MT_DOT11_IE_HDR_SIZE + len];
}

/* Fill the header of a management frame for the access point. */
static void wifi_mt7628_link_hdr(const struct device *dev, struct wifi_mt7628_dot11_hdr *hdr,
				 uint8_t subtype)
{
	struct wifi_mt7628_data *data = dev->data;

	*hdr = (struct wifi_mt7628_dot11_hdr){
		.frame_control = {FIELD_PREP(MT_DOT11_FC_TYPE_SUBTYPE, subtype)},
	};
	memcpy(hdr->receiver, data->bss.mac, sizeof(hdr->receiver));
	memcpy(hdr->sender, data->mac_addr, sizeof(hdr->sender));
	memcpy(hdr->addr3, data->bss.mac, sizeof(hdr->addr3));
}

static int wifi_mt7628_link_auth(const struct device *dev)
{
	struct wifi_mt7628_auth auth = {
		.algorithm = sys_cpu_to_le16(MT_DOT11_AUTH_OPEN),
		.step = sys_cpu_to_le16(1),
	};

	wifi_mt7628_link_hdr(dev, &auth.hdr, MT_DOT11_FC_AUTH);

	return wifi_mt7628_tx_frame(dev, &auth, sizeof(auth));
}

/* Ask to join the network; extra_ies are complete elements to append, if any. */
static int wifi_mt7628_link_assoc(const struct device *dev, const uint8_t *extra_ies,
				  size_t extra_len)
{
	static const uint8_t rates[] = MT_DOT11_RATES;
	static const uint8_t ext_rates[] = MT_DOT11_EXT_RATES;
	struct wifi_mt7628_data *data = dev->data;
	struct wifi_mt7628_assoc_req *req = &data->assoc_req;
	uint16_t capability = MT_DOT11_CAP_ESS | MT_DOT11_CAP_SHORT_SLOT;
	uint8_t *ie = req->ies;

	if (extra_len > MT_ASSOC_EXTRA_IES_MAX) {
		return -EMSGSIZE;
	}

	if (data->bss.security != WIFI_SECURITY_TYPE_NONE) {
		capability |= MT_DOT11_CAP_PRIVACY;
	}

	wifi_mt7628_link_hdr(dev, &req->hdr, MT_DOT11_FC_ASSOC_REQ);
	req->capability = sys_cpu_to_le16(capability);
	req->listen_interval = sys_cpu_to_le16(1);

	ie = wifi_mt7628_ie_put(ie, MT_DOT11_IE_SSID, data->bss.ssid, data->bss.ssid_length);
	ie = wifi_mt7628_ie_put(ie, MT_DOT11_IE_RATES, rates, sizeof(rates));
	ie = wifi_mt7628_ie_put(ie, MT_DOT11_IE_EXT_RATES, ext_rates, sizeof(ext_rates));

	if (extra_len > 0U) {
		memcpy(ie, extra_ies, extra_len);
		ie += extra_len;
	}

	data->assoc_ies_len = ie - req->ies;

	return wifi_mt7628_tx_frame(dev, req, ie - (uint8_t *)req);
}

static int wifi_mt7628_link_deauth(const struct device *dev, uint16_t reason)
{
	struct wifi_mt7628_deauth deauth = {
		.reason = sys_cpu_to_le16(reason),
	};

	wifi_mt7628_link_hdr(dev, &deauth.hdr, MT_DOT11_FC_DEAUTH);

	return wifi_mt7628_tx_frame(dev, &deauth, sizeof(deauth));
}

/* Tell the radio which network it belongs to, or none with a NULL address. */
static void wifi_mt7628_set_bssid(const struct device *dev, const uint8_t *bssid)
{
	if (bssid == NULL) {
		wifi_mt7628_write(dev, MT_RMAC_BSSID_LO(0), 0U);
		wifi_mt7628_write(dev, MT_RMAC_BSSID_HI(0), 0U);
		return;
	}

	wifi_mt7628_write(dev, MT_RMAC_BSSID_LO(0), sys_get_le32(&bssid[0]));
	wifi_mt7628_write(dev, MT_RMAC_BSSID_HI(0), sys_get_le16(&bssid[4]) | MT_RMAC_BSSID_VALID);
}

/* Forget the network and its keys. Returns whether the network had been joined. */
static bool wifi_mt7628_link_reset(const struct device *dev)
{
	struct wifi_mt7628_data *data = dev->data;
	bool was_connected = data->link_state == MT_LINK_CONNECTED;

	data->link_state = MT_LINK_IDLE;
	data->key_set = false;

#ifdef CONFIG_WIFI_MT7628_AP
	/* The radio is the access point: nothing of a link to forget */
	if (data->ap.enabled) {
		return false;
	}
#endif

	wifi_mt7628_set_bssid(dev, NULL);
	wifi_mt7628_sta_set_key(dev, MT_STA_AP, 0U, MT_CIPHER_NONE, NULL);
	wifi_mt7628_sta_set_key(dev, MT_STA_BROADCAST, 0U, MT_CIPHER_NONE, NULL);

	if (was_connected) {
		net_if_carrier_off(data->iface);
	}

	return was_connected;
}

/* Give up the network; a failed attempt to join is reported as such. */
static void wifi_mt7628_link_down(const struct device *dev, enum wifi_disconn_reason reason)
{
	struct wifi_mt7628_data *data = dev->data;

	if (wifi_mt7628_link_reset(dev)) {
		wifi_mgmt_raise_disconnect_result_event(data->iface, reason);
	} else {
		wifi_mgmt_raise_connect_result_event(data->iface, WIFI_STATUS_CONN_FAIL);
	}
}

/*
 * Every change of the link state happens here: on a reply of the access
 * point, on a request to disconnect, and on a timer that repeats unanswered
 * requests and checks that a joined network still sends beacons.
 */
static void wifi_mt7628_link_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct wifi_mt7628_data *data = CONTAINER_OF(dwork, struct wifi_mt7628_data, link_work);
	const struct device *dev = data->dev;
	enum wifi_mt7628_link_event event = data->link_event;
	int ret;

	data->link_event = MT_LINK_EVENT_TIMER;

	switch (event) {
	case MT_LINK_EVENT_DISCONNECT:
		if (data->link_state >= MT_LINK_AUTHENTICATING) {
			(void)wifi_mt7628_link_deauth(dev, MT_DOT11_REASON_LEAVING);
		}

		wifi_mt7628_link_down(dev, WIFI_REASON_DISCONN_SUCCESS);
		return;
	case MT_LINK_EVENT_REFUSED:
	case MT_LINK_EVENT_AP_LEFT:
		wifi_mt7628_link_down(dev, WIFI_REASON_DISCONN_AP_LEAVING);
		return;
	case MT_LINK_EVENT_AUTH_OK:
		data->link_state = MT_LINK_ASSOCIATING;
		data->link_attempts = 0U;
		break;
	case MT_LINK_EVENT_ASSOC_OK:
		data->link_state = MT_LINK_CONNECTED;
		data->beacon_time = k_uptime_get();
		net_if_carrier_on(data->iface);
		wifi_mgmt_raise_connect_result_event(data->iface, WIFI_STATUS_CONN_SUCCESS);
		break;
	default:
		break;
	}

	switch (data->link_state) {
	case MT_LINK_AUTHENTICATING:
	case MT_LINK_ASSOCIATING:
		if (data->link_attempts == MT_LINK_ATTEMPTS) {
			wifi_mt7628_link_down(dev, WIFI_REASON_DISCONN_UNSPECIFIED);
			return;
		}

		data->link_attempts++;

		if (data->link_state == MT_LINK_AUTHENTICATING) {
			ret = wifi_mt7628_link_auth(dev);
		} else {
			ret = wifi_mt7628_link_assoc(dev, NULL, 0U);
		}

		if (ret != 0) {
			LOG_WRN("Request to the access point not sent (%d)", ret);
		}

		k_work_reschedule(&data->link_work, MT_LINK_REPLY_TIMEOUT);
		break;
	case MT_LINK_CONNECTED:
		if (k_uptime_get() - data->beacon_time > MT_LINK_BEACON_TIMEOUT_MS) {
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
			if (data->supp_ctx != NULL) {
				wifi_mt7628_supp_link_lost(dev, NULL, MT_DOT11_REASON_LEAVING);
				return;
			}
#endif
			wifi_mt7628_link_down(dev, WIFI_REASON_DISCONN_INACTIVITY);
			return;
		}

		k_work_reschedule(&data->link_work, MT_LINK_CHECK_PERIOD);
		break;
	default:
		break;
	}
}

/* Tune to the network to join and give the access point its station entry. */
static int wifi_mt7628_link_tune(const struct device *dev)
{
	struct wifi_mt7628_data *data = dev->data;
	int ret;

	ret = wifi_mt7628_set_channel(dev, data->bss.channel);
	if (ret != 0) {
		return ret;
	}

	data->channel = data->bss.channel;

	wifi_mt7628_set_bssid(dev, data->bss.mac);
	wifi_mt7628_sta_reset(dev, MT_STA_AP);
	wifi_mt7628_sta_assign(dev, MT_STA_AP, data->bss.mac);

	return 0;
}

/* Start to join the network that the search found. */
static void wifi_mt7628_link_join(const struct device *dev)
{
	struct wifi_mt7628_data *data = dev->data;

	if (wifi_mt7628_link_tune(dev) != 0) {
		wifi_mt7628_link_down(dev, WIFI_REASON_DISCONN_UNSPECIFIED);
		return;
	}

	data->link_state = MT_LINK_AUTHENTICATING;
	data->link_attempts = 0U;
	data->link_event = MT_LINK_EVENT_TIMER;
	k_work_reschedule(&data->link_work, K_NO_WAIT);
}

/* Scan result callback of a search: keep the strongest open network with the wanted name. */
static void wifi_mt7628_link_candidate(struct net_if *iface, int status,
				       struct wifi_scan_result *entry)
{
	const struct device *dev = net_if_get_device(iface);
	struct wifi_mt7628_data *data = dev->data;

	ARG_UNUSED(status);

	if (data->link_state != MT_LINK_SEARCHING) {
		return;
	}

	if (entry != NULL) {
		if (entry->security != WIFI_SECURITY_TYPE_NONE) {
			return;
		}

		if (entry->ssid_length != data->bss.ssid_length) {
			return;
		}

		if (memcmp(entry->ssid, data->bss.ssid, entry->ssid_length) != 0) {
			return;
		}

		if (data->bss_found && entry->rssi <= data->bss.rssi) {
			return;
		}

		data->bss = *entry;
		data->bss_found = true;
		return;
	}

	if (!data->bss_found) {
		data->link_state = MT_LINK_IDLE;
		wifi_mgmt_raise_connect_result_event(iface, WIFI_STATUS_CONN_AP_NOT_FOUND);
		return;
	}

	wifi_mt7628_link_join(dev);
}

static int wifi_mt7628_connect(const struct device *dev, struct net_if *iface,
			       struct wifi_connect_req_params *params)
{
	struct wifi_mt7628_data *data = dev->data;

	if (params->security != WIFI_SECURITY_TYPE_NONE) {
		return -ENOTSUP;
	}

	if (params->ssid_length == 0U || params->ssid_length > MT_DOT11_SSID_MAX) {
		return -EINVAL;
	}

	if (data->link_state != MT_LINK_IDLE || data->scan_cb != NULL) {
		return -EBUSY;
	}

#ifdef CONFIG_WIFI_MT7628_AP
	if (data->ap.enabled) {
		return -EBUSY;
	}
#endif

	data->bss = (struct wifi_scan_result){.ssid_length = params->ssid_length};
	memcpy(data->bss.ssid, params->ssid, params->ssid_length);
	data->bss_found = false;
	data->link_state = MT_LINK_SEARCHING;

	return wifi_mt7628_scan(dev, iface, NULL, wifi_mt7628_link_candidate);
}

static int wifi_mt7628_disconnect(const struct device *dev, struct net_if *iface)
{
	struct wifi_mt7628_data *data = dev->data;

	ARG_UNUSED(iface);

	if (data->link_state == MT_LINK_IDLE) {
		return -EALREADY;
	}

	data->link_event = MT_LINK_EVENT_DISCONNECT;
	k_work_reschedule(&data->link_work, K_NO_WAIT);

	return 0;
}

static int wifi_mt7628_iface_status(const struct device *dev, struct net_if *iface,
				    struct wifi_iface_status *status)
{
	struct wifi_mt7628_data *data = dev->data;

	status->band = WIFI_FREQ_BAND_2_4_GHZ;

#ifdef CONFIG_WIFI_MT7628_AP
	if (iface == data->ap.iface) {
		wifi_mt7628_ap_status(dev, status);
		return 0;
	}
#endif

	status->iface_mode = WIFI_MODE_INFRA;

	switch (data->link_state) {
	case MT_LINK_SEARCHING:
		status->state = WIFI_STATE_SCANNING;
		break;
	case MT_LINK_AUTHENTICATING:
		status->state = WIFI_STATE_AUTHENTICATING;
		break;
	case MT_LINK_ASSOCIATING:
		status->state = WIFI_STATE_ASSOCIATING;
		break;
	case MT_LINK_CONNECTED:
		status->state = WIFI_STATE_COMPLETED;
		status->ssid_len = data->bss.ssid_length;
		memcpy(status->ssid, data->bss.ssid, data->bss.ssid_length);
		memcpy(status->bssid, data->bss.mac, WIFI_MAC_ADDR_LEN);
		status->channel = data->bss.channel;
		status->rssi = data->bss.rssi;
		status->security = WIFI_SECURITY_TYPE_NONE;
		/* Frames are sent at 802.11b rates. */
		status->link_mode = WIFI_1;
		break;
	default:
		status->state = WIFI_STATE_DISCONNECTED;
		break;
	}

	return 0;
}

/*
 * Send an Ethernet frame as an 802.11 data frame: to the access point, or as
 * the access point to one of its stations.
 */
static int wifi_mt7628_tx_eth(const struct device *dev, struct net_pkt *pkt, bool from_ap,
			      bool more_data)
{
	static const uint8_t snap_header[] = MT_LLC_SNAP_HEADER;
	struct wifi_mt7628_data *data = dev->data;
	size_t len = net_pkt_get_len(pkt);
	struct wifi_mt7628_dot11_hdr *hdr;
	struct wifi_mt7628_llc_snap *snap;
	struct net_eth_hdr eth;
	size_t payload_len;
	size_t hdr_size = sizeof(*hdr);
	uint8_t *frame;
	int ret;

	if (len < sizeof(eth) || len - sizeof(eth) > NET_ETH_MTU) {
		return -EMSGSIZE;
	}

	payload_len = len - sizeof(eth);

	frame = wifi_mt7628_tx_begin(dev);
	if (frame == NULL) {
		return -ENOBUFS;
	}

	hdr = (void *)frame;
	snap = (void *)&frame[hdr_size];

	net_pkt_cursor_init(pkt);
	ret = net_pkt_read(pkt, &eth, sizeof(eth));
	if (ret == 0) {
		ret = net_pkt_read(pkt, &frame[hdr_size + sizeof(*snap)], payload_len);
	}

	if (ret != 0) {
		wifi_mt7628_tx_cancel(dev);
		return -EIO;
	}

	*hdr = (struct wifi_mt7628_dot11_hdr){
		.frame_control = {FIELD_PREP(MT_DOT11_FC_TYPE, MT_DOT11_TYPE_DATA)},
	};

	if (from_ap) {
		hdr->frame_control[1] =
			MT_DOT11_FC_FROM_AP | (more_data ? MT_DOT11_FC_MORE_DATA : 0U);
		memcpy(hdr->receiver, &eth.dst, sizeof(hdr->receiver));
		memcpy(hdr->sender, data->mac_addr, sizeof(hdr->sender));
		memcpy(hdr->addr3, &eth.src, sizeof(hdr->addr3));
	} else {
		hdr->frame_control[1] = MT_DOT11_FC_TO_AP;
		memcpy(hdr->receiver, data->bss.mac, sizeof(hdr->receiver));
		memcpy(hdr->sender, &eth.src, sizeof(hdr->sender));
		memcpy(hdr->addr3, &eth.dst, sizeof(hdr->addr3));

		if (data->key_set) {
			hdr->frame_control[1] |= MT_DOT11_FC_PROTECTED;
			data->tx_packet_number++;
		}
	}

	memcpy(snap->header, snap_header, sizeof(snap->header));
	snap->ether_type = eth.type;

	wifi_mt7628_tx_end(dev, hdr_size + sizeof(*snap) + payload_len);

	return 0;
}

#ifdef CONFIG_WIFI_MT7628_AP

static const uint8_t wifi_mt7628_broadcast[WIFI_MAC_ADDR_LEN] = {0xff, 0xff, 0xff,
								 0xff, 0xff, 0xff};

static struct wifi_mt7628_ap_sta *wifi_mt7628_ap_sta_find(const struct device *dev,
							  const uint8_t *addr)
{
	struct wifi_mt7628_data *data = dev->data;

	ARRAY_FOR_EACH_PTR(data->ap.stations, sta) {
		if (sta->used && memcmp(sta->addr, addr, sizeof(sta->addr)) == 0) {
			return sta;
		}
	}

	return NULL;
}

static uint8_t wifi_mt7628_ap_sta_index(const struct device *dev,
					const struct wifi_mt7628_ap_sta *sta)
{
	struct wifi_mt7628_data *data = dev->data;

	return sta - data->ap.stations;
}

/* Station entry that a data frame of the access point is sent through. */
static uint8_t wifi_mt7628_ap_tx_station(const struct device *dev, const uint8_t *addr)
{
	const struct wifi_mt7628_ap_sta *sta = wifi_mt7628_ap_sta_find(dev, addr);

	if (sta == NULL || !sta->joined) {
		return MT_STA_BROADCAST;
	}

	return MT_AP_STA_FIRST + wifi_mt7628_ap_sta_index(dev, sta);
}

static bool wifi_mt7628_ap_any_asleep(const struct device *dev)
{
	struct wifi_mt7628_data *data = dev->data;

	ARRAY_FOR_EACH_PTR(data->ap.stations, sta) {
		if (sta->used && sta->joined && sta->asleep) {
			return true;
		}
	}

	return false;
}

/* Keep a frame of the network stack until its receiver listens. */
static int wifi_mt7628_ap_queue_put(struct k_fifo *queue, uint8_t *queued, struct net_pkt *pkt)
{
	if (*queued == MT_AP_QUEUE_MAX) {
		return -ENOBUFS;
	}

	net_pkt_ref(pkt);
	k_fifo_put(queue, pkt);
	(*queued)++;

	return 0;
}

/* Send up to count kept frames; a negative count drops them instead. */
static void wifi_mt7628_ap_queue_send(const struct device *dev, struct k_fifo *queue,
				      uint8_t *queued, int count)
{
	struct net_pkt *pkt;

	while (count != 0 && *queued > 0U) {
		pkt = k_fifo_get(queue, K_NO_WAIT);
		if (pkt == NULL) {
			*queued = 0U;
			break;
		}

		(*queued)--;

		if (count > 0) {
			/* More frames follow unless the queue is sent whole */
			(void)wifi_mt7628_tx_eth(dev, pkt, true, count == 1 && *queued > 0U);
			count--;
		}

		net_pkt_unref(pkt);
	}
}

/* Fill the header of a management frame of the access point. */
static void wifi_mt7628_ap_hdr(const struct device *dev, struct wifi_mt7628_dot11_hdr *hdr,
			       uint8_t subtype, const uint8_t *receiver)
{
	struct wifi_mt7628_data *data = dev->data;

	*hdr = (struct wifi_mt7628_dot11_hdr){
		.frame_control = {FIELD_PREP(MT_DOT11_FC_TYPE_SUBTYPE, subtype)},
	};
	memcpy(hdr->receiver, receiver, sizeof(hdr->receiver));
	memcpy(hdr->sender, data->mac_addr, sizeof(hdr->sender));
	memcpy(hdr->addr3, data->mac_addr, sizeof(hdr->addr3));
}

/* Element that tells sleeping stations which of them have frames waiting. */
static uint8_t *wifi_mt7628_ap_tim_put(const struct device *dev, uint8_t *ie)
{
	struct wifi_mt7628_data *data = dev->data;
	/* Beacons until the next one with frames to all, its period, flags, stations */
	uint8_t tim[4] = {0U, 1U, data->ap.group_queued > 0U ? 1U : 0U, 0U};

	ARRAY_FOR_EACH_PTR(data->ap.stations, sta) {
		if (sta->used && sta->joined && sta->asleep && sta->queued > 0U) {
			tim[3] |= BIT(wifi_mt7628_ap_sta_index(dev, sta) + 1U);
		}
	}

	return wifi_mt7628_ie_put(ie, MT_DOT11_IE_TIM, tim, sizeof(tim));
}

/* Write a beacon, or the same as a reply to a probe request. Returns its length. */
static size_t wifi_mt7628_ap_beacon_fill(const struct device *dev, uint8_t *frame, uint8_t subtype,
					 const uint8_t *receiver)
{
	static const uint8_t rates[] = MT_DOT11_AP_RATES;
	static const uint8_t ext_rates[] = MT_DOT11_EXT_RATES;
	struct wifi_mt7628_data *data = dev->data;
	uint8_t erp = 0U;
	uint8_t *ie = &frame[MT_DOT11_BEACON_IES];

	wifi_mt7628_ap_hdr(dev, (void *)frame, subtype, receiver);

	/* The radio writes the time of the frame over these zeros */
	memset(&frame[MT_DOT11_HDR_SIZE], 0, MT_DOT11_BEACON_INTERVAL - MT_DOT11_HDR_SIZE);
	sys_put_le16(MT_AP_BEACON_INTERVAL, &frame[MT_DOT11_BEACON_INTERVAL]);
	sys_put_le16(MT_DOT11_CAP_ESS | MT_DOT11_CAP_SHORT_SLOT, &frame[MT_DOT11_CAPABILITY]);

	ie = wifi_mt7628_ie_put(ie, MT_DOT11_IE_SSID, data->ap.ssid, data->ap.ssid_len);
	ie = wifi_mt7628_ie_put(ie, MT_DOT11_IE_RATES, rates, sizeof(rates));
	ie = wifi_mt7628_ie_put(ie, MT_DOT11_IE_CHANNEL, &data->ap.channel, 1U);
	if (subtype == MT_DOT11_FC_BEACON) {
		ie = wifi_mt7628_ap_tim_put(dev, ie);
	}
	ie = wifi_mt7628_ie_put(ie, MT_DOT11_IE_ERP, &erp, sizeof(erp));
	ie = wifi_mt7628_ie_put(ie, MT_DOT11_IE_EXT_RATES, ext_rates, sizeof(ext_rates));

	return ie - frame;
}

static void wifi_mt7628_ap_deauth(const struct device *dev, const uint8_t *receiver,
				  uint16_t reason)
{
	struct wifi_mt7628_deauth deauth = {
		.reason = sys_cpu_to_le16(reason),
	};

	wifi_mt7628_ap_hdr(dev, &deauth.hdr, MT_DOT11_FC_DEAUTH, receiver);
	(void)wifi_mt7628_tx_frame(dev, &deauth, sizeof(deauth));
}

/* Forget a station and tell the application if it had joined. */
static void wifi_mt7628_ap_sta_remove(const struct device *dev, struct wifi_mt7628_ap_sta *sta)
{
	struct wifi_mt7628_data *data = dev->data;
	struct wifi_ap_sta_info info = {
		.link_mode = WIFI_1,
		.mac_length = WIFI_MAC_ADDR_LEN,
	};

	wifi_mt7628_ap_queue_send(dev, &sta->queue, &sta->queued, -1);

	if (sta->joined) {
		wifi_mt7628_sta_reset(dev, MT_AP_STA_FIRST + wifi_mt7628_ap_sta_index(dev, sta));

		memcpy(info.mac, sta->addr, sizeof(info.mac));
		wifi_mgmt_raise_ap_sta_disconnected_event(data->ap.iface, &info);
	}

	sta->used = false;
	sta->joined = false;
}

/* Note a frame of a station and whether the station sleeps after it. */
static void wifi_mt7628_ap_sta_seen(const struct device *dev, struct wifi_mt7628_ap_sta *sta,
				    const struct wifi_mt7628_dot11_hdr *hdr)
{
	sta->seen = k_uptime_get();
	sta->asleep = (hdr->frame_control[1] & MT_DOT11_FC_POWER_SAVE) != 0U;

	if (!sta->asleep) {
		wifi_mt7628_ap_queue_send(dev, &sta->queue, &sta->queued, MT_AP_QUEUE_MAX);
	}
}

/* A sleeping station asks for one of the frames kept for it. */
static void wifi_mt7628_ap_rx_ps_poll(const struct device *dev, const uint8_t *frame)
{
	struct wifi_mt7628_data *data = dev->data;
	struct wifi_mt7628_ap_sta *sta;

	if (memcmp(&frame[MT_DOT11_ADDR1], data->mac_addr, WIFI_MAC_ADDR_LEN) != 0) {
		return;
	}

	k_mutex_lock(&data->ap.lock, K_FOREVER);

	sta = wifi_mt7628_ap_sta_find(dev, &frame[MT_DOT11_PS_POLL_SENDER]);
	if (sta != NULL && sta->joined) {
		sta->seen = k_uptime_get();
		wifi_mt7628_ap_queue_send(dev, &sta->queue, &sta->queued, 1);
	}

	k_mutex_unlock(&data->ap.lock);
}

/* Answer a probe request for any network or for this one. */
static void wifi_mt7628_ap_rx_probe(const struct device *dev, const uint8_t *frame, size_t len)
{
	struct wifi_mt7628_data *data = dev->data;
	const struct wifi_mt7628_dot11_hdr *hdr = (const void *)frame;
	const uint8_t *ie = &frame[MT_DOT11_HDR_SIZE];
	const uint8_t *end = &frame[len];
	uint8_t *reply;

	if (memcmp(hdr->addr3, wifi_mt7628_broadcast, sizeof(hdr->addr3)) != 0 &&
	    memcmp(hdr->addr3, data->mac_addr, sizeof(hdr->addr3)) != 0) {
		return;
	}

	/* The network name comes first; an empty one asks for every network */
	if (end - ie >= MT_DOT11_IE_HDR_SIZE && ie[0] == MT_DOT11_IE_SSID && ie[1] != 0U) {
		if (ie[1] != data->ap.ssid_len || end - ie < MT_DOT11_IE_HDR_SIZE + ie[1] ||
		    memcmp(&ie[MT_DOT11_IE_HDR_SIZE], data->ap.ssid, ie[1]) != 0) {
			return;
		}
	}

	reply = wifi_mt7628_tx_begin(dev);
	if (reply == NULL) {
		return;
	}

	wifi_mt7628_tx_end(
		dev, wifi_mt7628_ap_beacon_fill(dev, reply, MT_DOT11_FC_PROBE_RESP, hdr->sender));
}

/* First step of joining: give the station a place in the table. */
static void wifi_mt7628_ap_rx_auth(const struct device *dev, const uint8_t *frame, size_t len)
{
	struct wifi_mt7628_data *data = dev->data;
	const struct wifi_mt7628_auth *auth = (const void *)frame;
	struct wifi_mt7628_ap_sta *sta = wifi_mt7628_ap_sta_find(dev, auth->hdr.sender);
	struct wifi_mt7628_auth reply = {
		.algorithm = auth->algorithm,
		.step = sys_cpu_to_le16(MT_DOT11_AUTH_REPLY),
		.status = sys_cpu_to_le16(MT_DOT11_STATUS_OK),
	};

	if (len < sizeof(*auth) || sys_le16_to_cpu(auth->step) != 1U) {
		return;
	}

	/* A station that joins again starts from the beginning */
	if (sta != NULL) {
		wifi_mt7628_ap_sta_remove(dev, sta);
	}

	if (sys_le16_to_cpu(auth->algorithm) != MT_DOT11_AUTH_OPEN) {
		reply.status = sys_cpu_to_le16(MT_DOT11_STATUS_AUTH_UNSUPPORTED);
	} else {
		sta = NULL;
		ARRAY_FOR_EACH_PTR(data->ap.stations, entry) {
			if (!entry->used) {
				sta = entry;
				break;
			}
		}

		if (sta == NULL) {
			reply.status = sys_cpu_to_le16(MT_DOT11_STATUS_AP_FULL);
		} else {
			sta->used = true;
			sta->joined = false;
			sta->asleep = false;
			sta->seen = k_uptime_get();
			memcpy(sta->addr, auth->hdr.sender, sizeof(sta->addr));
		}
	}

	wifi_mt7628_ap_hdr(dev, &reply.hdr, MT_DOT11_FC_AUTH, auth->hdr.sender);
	(void)wifi_mt7628_tx_frame(dev, &reply, sizeof(reply));
}

/* Second step of joining: the station gets its association ID and its station entry. */
static void wifi_mt7628_ap_rx_assoc(const struct device *dev, const uint8_t *frame, size_t len)
{
	static const uint8_t rates[] = MT_DOT11_AP_RATES;
	static const uint8_t ext_rates[] = MT_DOT11_EXT_RATES;
	struct wifi_mt7628_data *data = dev->data;
	const struct wifi_mt7628_dot11_hdr *hdr = (const void *)frame;
	struct wifi_mt7628_ap_sta *sta = wifi_mt7628_ap_sta_find(dev, hdr->sender);
	struct wifi_ap_sta_info info = {
		.link_mode = WIFI_1,
		.mac_length = WIFI_MAC_ADDR_LEN,
	};
	uint8_t reply[sizeof(struct wifi_mt7628_assoc_resp) + 2 * MT_DOT11_IE_HDR_SIZE +
		      sizeof(rates) + sizeof(ext_rates)];
	struct wifi_mt7628_assoc_resp *resp = (void *)reply;
	uint8_t subtype = FIELD_GET(MT_DOT11_FC_TYPE_SUBTYPE, hdr->frame_control[0]);
	uint8_t index;
	uint8_t *ie = &reply[sizeof(*resp)];

	ARG_UNUSED(len);

	if (sta == NULL) {
		wifi_mt7628_ap_deauth(dev, hdr->sender, MT_DOT11_REASON_NOT_JOINED);
		return;
	}

	index = wifi_mt7628_ap_sta_index(dev, sta);

	if (!sta->joined) {
		wifi_mt7628_sta_reset(dev, MT_AP_STA_FIRST + index);
		wifi_mt7628_sta_assign(dev, MT_AP_STA_FIRST + index, sta->addr);
	}

	/* The reply to a request to join again is the subtype after the request */
	wifi_mt7628_ap_hdr(dev, &resp->hdr,
			   subtype == MT_DOT11_FC_ASSOC_REQ ? MT_DOT11_FC_ASSOC_RESP
							    : MT_DOT11_FC_REASSOC_REQ + 4U,
			   hdr->sender);
	resp->capability = sys_cpu_to_le16(MT_DOT11_CAP_ESS | MT_DOT11_CAP_SHORT_SLOT);
	resp->status = sys_cpu_to_le16(MT_DOT11_STATUS_OK);
	resp->association_id = sys_cpu_to_le16(MT_DOT11_AID_FLAGS | (index + 1U));

	ie = wifi_mt7628_ie_put(ie, MT_DOT11_IE_RATES, rates, sizeof(rates));
	ie = wifi_mt7628_ie_put(ie, MT_DOT11_IE_EXT_RATES, ext_rates, sizeof(ext_rates));

	(void)wifi_mt7628_tx_frame(dev, reply, ie - reply);

	if (!sta->joined) {
		sta->joined = true;

		memcpy(info.mac, sta->addr, sizeof(info.mac));
		wifi_mgmt_raise_ap_sta_connected_event(data->ap.iface, &info);
	}
}

/* Hand a data frame of a station to the network stack. */
static void wifi_mt7628_ap_rx_data(const struct device *dev, const uint8_t *frame, size_t len)
{
	static const uint8_t snap_header[] = MT_LLC_SNAP_HEADER;
	struct wifi_mt7628_data *data = dev->data;
	const struct wifi_mt7628_dot11_hdr *hdr = (const void *)frame;
	struct wifi_mt7628_ap_sta *sta = wifi_mt7628_ap_sta_find(dev, hdr->sender);
	const struct wifi_mt7628_llc_snap *snap;
	size_t hdr_size = sizeof(*hdr);
	bool for_all = (hdr->addr3[0] & 1U) != 0U;
	bool for_us = memcmp(hdr->addr3, data->mac_addr, sizeof(hdr->addr3)) == 0;

	/* A station that believes it has joined must learn that it has not */
	if (sta == NULL || !sta->joined) {
		wifi_mt7628_ap_deauth(dev, hdr->sender, MT_DOT11_REASON_NOT_JOINED);
		return;
	}

	wifi_mt7628_ap_sta_seen(dev, sta, hdr);

	if ((hdr->frame_control[0] & MT_DOT11_FC_NO_DATA) != 0U) {
		return;
	}

	if ((hdr->frame_control[0] & MT_DOT11_FC_QOS) != 0U) {
		hdr_size += MT_DOT11_QOS_SIZE;
	}

	if (len < hdr_size + sizeof(*snap)) {
		return;
	}

	snap = (const void *)&frame[hdr_size];
	if (memcmp(snap->header, snap_header, sizeof(snap_header)) != 0) {
		return;
	}

	/* Frames from one station to another are not passed on */
	if (!for_all && !for_us) {
		return;
	}

	wifi_mt7628_rx_deliver(data->ap.iface, hdr->addr3, hdr->sender, snap->ether_type,
			       &frame[hdr_size + sizeof(*snap)], len - hdr_size - sizeof(*snap));
}

/* Take the frames that stations send to the access point. Returns whether this was one. */
static bool wifi_mt7628_ap_rx(const struct device *dev, const uint8_t *frame, size_t len)
{
	struct wifi_mt7628_data *data = dev->data;
	const struct wifi_mt7628_dot11_hdr *hdr = (const void *)frame;
	uint8_t subtype = FIELD_GET(MT_DOT11_FC_TYPE_SUBTYPE, hdr->frame_control[0]);
	bool to_us = memcmp(hdr->receiver, data->mac_addr, sizeof(hdr->receiver)) == 0;
	bool to_ap = (hdr->frame_control[1] & MT_DOT11_FC_TO_AP) != 0U;
	bool from_ap = (hdr->frame_control[1] & MT_DOT11_FC_FROM_AP) != 0U;
	struct wifi_mt7628_ap_sta *sta;
	bool taken = true;

	k_mutex_lock(&data->ap.lock, K_FOREVER);

	if (FIELD_GET(MT_DOT11_FC_TYPE, hdr->frame_control[0]) == MT_DOT11_TYPE_DATA) {
		taken = to_us && to_ap && !from_ap;
		if (taken) {
			wifi_mt7628_ap_rx_data(dev, frame, len);
		}
	} else if (subtype == MT_DOT11_FC_PROBE_REQ) {
		wifi_mt7628_ap_rx_probe(dev, frame, len);
	} else if (!to_us) {
		taken = false;
	} else if (subtype == MT_DOT11_FC_AUTH) {
		wifi_mt7628_ap_rx_auth(dev, frame, len);
	} else if (subtype == MT_DOT11_FC_ASSOC_REQ || subtype == MT_DOT11_FC_REASSOC_REQ) {
		wifi_mt7628_ap_rx_assoc(dev, frame, len);
	} else if (subtype == MT_DOT11_FC_DEAUTH || subtype == MT_DOT11_FC_DISASSOC) {
		sta = wifi_mt7628_ap_sta_find(dev, hdr->sender);
		if (sta != NULL) {
			wifi_mt7628_ap_sta_remove(dev, sta);
		}
	} else {
		taken = false;
	}

	k_mutex_unlock(&data->ap.lock);

	return taken;
}

/* Send an Ethernet frame of the network stack to its station, or keep it while that sleeps. */
static int wifi_mt7628_ap_send(const struct device *dev, struct net_pkt *pkt)
{
	struct wifi_mt7628_data *data = dev->data;
	struct wifi_mt7628_ap *ap = &data->ap;
	const struct net_eth_hdr *eth = NET_ETH_HDR(pkt);
	struct wifi_mt7628_ap_sta *sta;
	int ret;

	k_mutex_lock(&ap->lock, K_FOREVER);

	if (!ap->enabled) {
		ret = -ENETDOWN;
	} else if ((eth->dst.addr[0] & 1U) != 0U) {
		/* Sleeping stations listen for frames to all after a beacon only */
		if (wifi_mt7628_ap_any_asleep(dev)) {
			ret = wifi_mt7628_ap_queue_put(&ap->group_queue, &ap->group_queued, pkt);
		} else {
			ret = wifi_mt7628_tx_eth(dev, pkt, true, false);
		}
	} else {
		sta = wifi_mt7628_ap_sta_find(dev, eth->dst.addr);
		if (sta == NULL || !sta->joined) {
			ret = -EHOSTUNREACH;
		} else if (sta->asleep) {
			ret = wifi_mt7628_ap_queue_put(&sta->queue, &sta->queued, pkt);
		} else {
			ret = wifi_mt7628_tx_eth(dev, pkt, true, false);
		}
	}

	k_mutex_unlock(&ap->lock);

	return ret;
}

/* Send the frames to all stations that the last beacon announced. */
static void wifi_mt7628_ap_group_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct wifi_mt7628_ap *ap = CONTAINER_OF(dwork, struct wifi_mt7628_ap, group_work);
	struct wifi_mt7628_data *data = CONTAINER_OF(ap, struct wifi_mt7628_data, ap);

	k_mutex_lock(&ap->lock, K_FOREVER);
	wifi_mt7628_ap_queue_send(data->dev, &ap->group_queue, &ap->group_queued, MT_AP_QUEUE_MAX);
	k_mutex_unlock(&ap->lock);
}

/* Drop the stations that did not finish joining or have been silent for long. */
static void wifi_mt7628_ap_check(const struct device *dev)
{
	struct wifi_mt7628_data *data = dev->data;
	int64_t now = k_uptime_get();

	ARRAY_FOR_EACH_PTR(data->ap.stations, sta) {
		int64_t timeout = sta->joined ? MT_AP_IDLE_TIMEOUT_MS : MT_AP_JOIN_TIMEOUT_MS;

		if (sta->used && now - sta->seen > timeout) {
			wifi_mt7628_ap_deauth(dev, sta->addr, MT_DOT11_REASON_INACTIVE);
			wifi_mt7628_ap_sta_remove(dev, sta);
		}
	}
}

/* Take a beacon that was not sent out of the beacon queue. */
static bool wifi_mt7628_ap_beacon_flush(const struct device *dev)
{
	uint32_t move = MT_TXDMA_MOVE_BUSY | MT_TXDMA_MOVE_BY_BSS;

	move |= FIELD_PREP(MT_TXDMA_MOVE_QUEUE, MT_TX_RING_BEACON);
	move |= FIELD_PREP(MT_TXDMA_MOVE_TO_PORT, MT_PSE_PORT_FREE);
	move |= FIELD_PREP(MT_TXDMA_MOVE_TO_QUEUE, MT_PSE_QUEUE_FREE);

	wifi_mt7628_write(dev, MT_TXDMA_MOVE, move);

	return wifi_mt7628_wait(dev, MT_TXDMA_MOVE, MT_TXDMA_MOVE_BUSY, 0U, 5000U);
}

/* Shortly before each beacon time: hand the radio the beacon to send. */
static void wifi_mt7628_ap_beacon_work(struct k_work *work)
{
	struct wifi_mt7628_ap *ap = CONTAINER_OF(work, struct wifi_mt7628_ap, beacon_work);
	struct wifi_mt7628_data *data = CONTAINER_OF(ap, struct wifi_mt7628_data, ap);
	const struct device *dev = data->dev;
	uint8_t *buf = (void *)KSEG1_ADDR(beacon_tx_buf);
	struct wifi_mt7628_desc *desc;
	uint32_t sent;
	size_t len;

	k_mutex_lock(&ap->lock, K_FOREVER);

	/* A scan has the radio on other channels */
	if (!ap->enabled || data->scan_cb != NULL || !wifi_mt7628_ap_beacon_flush(dev)) {
		goto out;
	}

	/* The one buffer is free once the radio has copied the last beacon */
	sent = wifi_mt7628_read(dev, MT_HIF_TX_RING(MT_TX_RING_BEACON) + MT_RING_DMA_IDX);
	if (sent != ap->beacon_tx_next) {
		goto out;
	}

	len = wifi_mt7628_ap_beacon_fill(dev, &buf[MT_TXD_SIZE], MT_DOT11_FC_BEACON,
					 wifi_mt7628_broadcast);
	wifi_mt7628_txd_write(buf, len, MT_TX_RING_BEACON, MT_STA_BROADCAST, MT_RATE_CODE_CCK_1M,
			      MT_TXD3_ATTEMPTS_BEACON, 0U);

	desc = (void *)KSEG1_ADDR(&beacon_tx_descs[ap->beacon_tx_next]);
	*desc = (struct wifi_mt7628_desc){
		.buf = PHYS_ADDR(buf),
		.ctrl = FIELD_PREP(MT_DESC_LEN, MT_TXD_SIZE + len) | MT_DESC_LAST,
	};

	ap->beacon_tx_next = (ap->beacon_tx_next + 1U) % MT_AP_BEACON_TX_DESCS;
	wifi_mt7628_write(dev, MT_HIF_TX_RING(MT_TX_RING_BEACON) + MT_RING_CPU_IDX,
			  ap->beacon_tx_next);

	if (ap->group_queued > 0U) {
		k_work_reschedule(&ap->group_work, MT_AP_GROUP_DELAY);
	}

	ap->beacon_count++;
	if (ap->beacon_count % MT_AP_CHECK_BEACONS == 0U) {
		wifi_mt7628_ap_check(dev);
	}

out:
	k_mutex_unlock(&ap->lock);
}

/* Start or stop the beacon timer of the radio and its event before each beacon time. */
static void wifi_mt7628_ap_beacon_timer(const struct device *dev, bool enable)
{
	const struct wifi_mt7628_config *cfg = dev->config;
	uint32_t irqs;
	unsigned int key;

	if (enable) {
		wifi_mt7628_write(dev, MT_LPON_TBTT,
				  FIELD_PREP(MT_LPON_TBTT_PERIOD, MT_AP_BEACON_INTERVAL) |
					  MT_LPON_TBTT_ENABLE);
		wifi_mt7628_write(dev, MT_LPON_TBTT_TIMER, MT_LPON_TBTT_TIMER_START);
		wifi_mt7628_update(dev, MT_ARB_CTRL,
				   MT_ARB_CTRL_BEACON_MODE | MT_ARB_CTRL_TBTT_BEACON_FIRST,
				   FIELD_PREP(MT_ARB_CTRL_BEACON_MODE, MT_ARB_CTRL_BEACON_MODE_AP) |
					   MT_ARB_CTRL_TBTT_BCAST_FIRST);
		wifi_mt7628_write(dev, MT_LPON_PRE_TBTT, MT_AP_PRE_TBTT);
		wifi_mt7628_write(dev, MT_MAC_INT_ENABLE, MT_MAC_INT_PRE_TBTT);
		wifi_mt7628_update(dev, MT_ARB_BEACON_START, 0U, MT_ARB_BEACON_START_BSS0);
	} else {
		wifi_mt7628_update(dev, MT_ARB_CTRL, MT_ARB_CTRL_BEACON_MODE, 0U);
		wifi_mt7628_write(dev, MT_MAC_INT_ENABLE, 0U);
		(void)wifi_mt7628_ap_beacon_flush(dev);
	}

	key = irq_lock();
	irqs = sys_read32(cfg->base + MT_HIF_INT_ENABLE) & ~MT_HIF_INT_MAC_EVENT;
	sys_write32(irqs | (enable ? MT_HIF_INT_MAC_EVENT : 0U), cfg->base + MT_HIF_INT_ENABLE);
	irq_unlock(key);
}

static int wifi_mt7628_ap_enable(const struct device *dev, struct net_if *iface,
				 struct wifi_connect_req_params *params)
{
	struct wifi_mt7628_data *data = dev->data;
	struct wifi_mt7628_ap *ap = &data->ap;
	uint8_t channel = params->channel;
	int ret;

	if (iface != ap->iface || params->security != WIFI_SECURITY_TYPE_NONE) {
		return -ENOTSUP;
	}

	if (params->ssid_length == 0U || params->ssid_length > MT_DOT11_SSID_MAX) {
		return -EINVAL;
	}

	if (channel == WIFI_CHANNEL_ANY) {
		channel = MT_AP_DEFAULT_CHANNEL;
	}

	if (channel < 1U || channel > MT_SCAN_LAST_CHANNEL) {
		return -EINVAL;
	}

	if (ap->enabled) {
		return -EALREADY;
	}

	/* One radio: it is a station or the access point */
	if (data->link_state != MT_LINK_IDLE || data->scan_cb != NULL) {
		return -EBUSY;
	}

	ret = wifi_mt7628_set_channel(dev, channel);
	if (ret != 0) {
		return ret;
	}

	k_mutex_lock(&ap->lock, K_FOREVER);

	data->channel = channel;
	ap->channel = channel;
	ap->ssid_len = params->ssid_length;
	memcpy(ap->ssid, params->ssid, params->ssid_length);

	wifi_mt7628_set_bssid(dev, data->mac_addr);
	wifi_mt7628_ap_beacon_timer(dev, true);
	ap->enabled = true;

	k_mutex_unlock(&ap->lock);

	net_if_carrier_on(ap->iface);
	wifi_mgmt_raise_ap_enable_result_event(ap->iface, WIFI_STATUS_AP_SUCCESS);

	return 0;
}

static int wifi_mt7628_ap_disable(const struct device *dev, struct net_if *iface)
{
	struct wifi_mt7628_data *data = dev->data;
	struct wifi_mt7628_ap *ap = &data->ap;

	if (iface != ap->iface) {
		return -ENOTSUP;
	}

	if (!ap->enabled) {
		return -EALREADY;
	}

	net_if_carrier_off(ap->iface);

	k_mutex_lock(&ap->lock, K_FOREVER);

	ap->enabled = false;
	wifi_mt7628_ap_beacon_timer(dev, false);
	wifi_mt7628_ap_deauth(dev, wifi_mt7628_broadcast, MT_DOT11_REASON_LEAVING);

	ARRAY_FOR_EACH_PTR(ap->stations, sta) {
		if (sta->used) {
			wifi_mt7628_ap_sta_remove(dev, sta);
		}
	}

	wifi_mt7628_ap_queue_send(dev, &ap->group_queue, &ap->group_queued, -1);
	wifi_mt7628_set_bssid(dev, NULL);

	k_mutex_unlock(&ap->lock);

	wifi_mgmt_raise_ap_disable_result_event(ap->iface, WIFI_STATUS_AP_SUCCESS);

	return 0;
}

static int wifi_mt7628_ap_sta_disconnect(const struct device *dev, struct net_if *iface,
					 const uint8_t *mac)
{
	struct wifi_mt7628_data *data = dev->data;
	struct wifi_mt7628_ap *ap = &data->ap;
	struct wifi_mt7628_ap_sta *sta;
	int ret = -ENOENT;

	if (iface != ap->iface) {
		return -ENOTSUP;
	}

	k_mutex_lock(&ap->lock, K_FOREVER);

	sta = wifi_mt7628_ap_sta_find(dev, mac);
	if (ap->enabled && sta != NULL) {
		wifi_mt7628_ap_deauth(dev, sta->addr, MT_DOT11_REASON_LEAVING);
		wifi_mt7628_ap_sta_remove(dev, sta);
		ret = 0;
	}

	k_mutex_unlock(&ap->lock);

	return ret;
}

static void wifi_mt7628_ap_status(const struct device *dev, struct wifi_iface_status *status)
{
	struct wifi_mt7628_data *data = dev->data;
	const struct wifi_mt7628_ap *ap = &data->ap;

	status->iface_mode = WIFI_MODE_AP;
	status->state = WIFI_STATE_DISCONNECTED;

	if (ap->enabled) {
		status->state = WIFI_STATE_COMPLETED;
		status->ssid_len = ap->ssid_len;
		memcpy(status->ssid, ap->ssid, ap->ssid_len);
		memcpy(status->bssid, data->mac_addr, WIFI_MAC_ADDR_LEN);
		status->channel = ap->channel;
		status->security = WIFI_SECURITY_TYPE_NONE;
		status->link_mode = WIFI_1;
		status->beacon_interval = MT_AP_BEACON_INTERVAL;
		status->dtim_period = 1U;
	}
}

static void wifi_mt7628_ap_init(const struct device *dev)
{
	struct wifi_mt7628_data *data = dev->data;
	struct wifi_mt7628_ap *ap = &data->ap;

	k_mutex_init(&ap->lock);
	k_fifo_init(&ap->group_queue);
	k_work_init(&ap->beacon_work, wifi_mt7628_ap_beacon_work);
	k_work_init_delayable(&ap->group_work, wifi_mt7628_ap_group_work);

	ARRAY_FOR_EACH_PTR(ap->stations, sta) {
		k_fifo_init(&sta->queue);
	}
}
#endif /* CONFIG_WIFI_MT7628_AP */

static int wifi_mt7628_send(const struct device *dev, struct net_pkt *pkt)
{
	struct wifi_mt7628_data *data = dev->data;

#ifdef CONFIG_WIFI_MT7628_AP
	if (net_pkt_iface(pkt) == data->ap.iface) {
		return wifi_mt7628_ap_send(dev, pkt);
	}
#endif

	if (data->link_state != MT_LINK_CONNECTED) {
		return -ENETDOWN;
	}

	return wifi_mt7628_tx_eth(dev, pkt, false, false);
}

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT

static uint16_t wifi_mt7628_channel_freq(uint8_t channel)
{
	return 2407U + 5U * channel;
}

/* Keep the elements of a beacon or probe response, cut after the last one that fits. */
static void wifi_mt7628_supp_scan_record(const struct device *dev, uint8_t index,
					 const uint8_t *frame, size_t len)
{
	struct wifi_mt7628_data *data = dev->data;
	struct wifi_mt7628_scan_extra *extra = &data->scan_extra[index];
	const uint8_t *ies = &frame[MT_DOT11_BEACON_IES];
	size_t ies_max = MIN(len - MT_DOT11_BEACON_IES, sizeof(extra->ies));
	size_t ies_len = 0U;

	while (ies_len + MT_DOT11_IE_HDR_SIZE <= ies_max) {
		size_t ie_size = MT_DOT11_IE_HDR_SIZE + ies[ies_len + 1U];

		if (ies_len + ie_size > ies_max) {
			break;
		}

		ies_len += ie_size;
	}

	extra->beacon_interval = sys_get_le16(&frame[MT_DOT11_BEACON_INTERVAL]);
	extra->capability = sys_get_le16(&frame[MT_DOT11_CAPABILITY]);
	extra->ies_len = ies_len;
	memcpy(extra->ies, ies, ies_len);
}

/* Scan result callback of a scan the supplicant asked for */
static void wifi_mt7628_supp_scan_done(struct net_if *iface, int status,
				       struct wifi_scan_result *entry)
{
	const struct device *dev = net_if_get_device(iface);
	struct wifi_mt7628_data *data = dev->data;
	union wpa_event_data event = {0};

	if (entry != NULL || data->supp_ctx == NULL) {
		return;
	}

	event.scan_info.aborted = status != 0;
	data->supp_cb.scan_done(data->supp_ctx, &event);
}

static int wifi_mt7628_supp_scan2(void *if_priv, struct wpa_driver_scan_params *params)
{
	const struct device *dev = if_priv;
	struct wifi_mt7628_data *data = dev->data;

	ARG_UNUSED(params);

	return wifi_mt7628_scan(dev, data->iface, NULL, wifi_mt7628_supp_scan_done);
}

/* Hand the networks of the last scan to the supplicant, which waits for the last one. */
static int wifi_mt7628_supp_get_scan_results2(void *if_priv)
{
	const struct device *dev = if_priv;
	struct wifi_mt7628_data *data = dev->data;
	struct zep_drv_if_ctx *ctx = data->supp_ctx;
	struct wpa_scan_res *res = (void *)data->supp_scan_res;

	if (data->scan_count == 0U) {
		ctx->scan_res2->num = 0U;
		ctx->scan_res2_get_in_prog = false;
		k_sem_give(&ctx->drv_resp_sem);
		return 0;
	}

	for (uint8_t i = 0U; i < data->scan_count; i++) {
		const struct wifi_scan_result *entry = &data->scan_results[i];
		const struct wifi_mt7628_scan_extra *extra = &data->scan_extra[i];
		bool more = i + 1U < data->scan_count;

		memset(res, 0, sizeof(*res));
		memcpy(res->bssid, entry->mac, sizeof(res->bssid));
		res->flags = WPA_SCAN_LEVEL_DBM | WPA_SCAN_QUAL_INVALID | WPA_SCAN_NOISE_INVALID;
		res->freq = wifi_mt7628_channel_freq(entry->channel);
		res->beacon_int = extra->beacon_interval;
		res->caps = extra->capability;
		res->level = entry->rssi;
		res->ie_len = extra->ies_len;
		memcpy(res + 1, extra->ies, extra->ies_len);

		data->supp_cb.scan_res(ctx, res, more);
	}

	return 0;
}

static int wifi_mt7628_supp_authenticate(void *if_priv, struct wpa_driver_auth_params *params,
					 struct wpa_bss *curr_bss)
{
	const struct device *dev = if_priv;
	struct wifi_mt7628_data *data = dev->data;
	struct wifi_scan_result *entry = wifi_mt7628_scan_find(dev, params->bssid);
	int ret;

	ARG_UNUSED(curr_bss);

	if (entry == NULL) {
		return -ENOENT;
	}

	if ((params->auth_alg & WPA_AUTH_ALG_OPEN) == 0) {
		return -ENOTSUP;
	}

#ifdef CONFIG_WIFI_MT7628_AP
	if (data->ap.enabled) {
		return -EBUSY;
	}
#endif

	(void)wifi_mt7628_link_reset(dev);
	data->bss = *entry;

	ret = wifi_mt7628_link_tune(dev);
	if (ret != 0) {
		return ret;
	}

	data->link_state = MT_LINK_AUTHENTICATING;

	return wifi_mt7628_link_auth(dev);
}

static int wifi_mt7628_supp_associate(void *if_priv, struct wpa_driver_associate_params *params)
{
	const struct device *dev = if_priv;
	struct wifi_mt7628_data *data = dev->data;

	if (data->link_state != MT_LINK_AUTHENTICATING) {
		return -ENOTCONN;
	}

	data->link_state = MT_LINK_ASSOCIATING;

	return wifi_mt7628_link_assoc(dev, params->wpa_ie, params->wpa_ie_len);
}

/*
 * Tell the supplicant that the network is gone. Without a frame of the
 * access point that says so, one is made up.
 */
static void wifi_mt7628_supp_link_lost(const struct device *dev, const uint8_t *frame,
				       uint16_t reason)
{
	struct wifi_mt7628_data *data = dev->data;
	union wpa_event_data event = {0};
	struct wifi_mt7628_deauth made_up = {
		.reason = sys_cpu_to_le16(reason),
	};

	if (frame == NULL) {
		wifi_mt7628_link_hdr(dev, &made_up.hdr, MT_DOT11_FC_DEAUTH);
		memcpy(made_up.hdr.receiver, data->mac_addr, sizeof(made_up.hdr.receiver));
		memcpy(made_up.hdr.sender, data->bss.mac, sizeof(made_up.hdr.sender));
		frame = (const uint8_t *)&made_up;
		event.deauth_info.locally_generated = 1;
	}

	event.deauth_info.addr = data->bss.mac;
	event.deauth_info.reason_code = reason;

	(void)wifi_mt7628_link_reset(dev);
	data->supp_cb.deauth(data->supp_ctx, &event, (const struct ieee80211_mgmt *)frame);
}

static void wifi_mt7628_supp_auth_reply(const struct device *dev,
					const struct wifi_mt7628_auth *auth)
{
	struct wifi_mt7628_data *data = dev->data;
	union wpa_event_data event = {0};

	memcpy(event.auth.peer, data->bss.mac, sizeof(event.auth.peer));
	event.auth.auth_type = sys_le16_to_cpu(auth->algorithm);
	event.auth.auth_transaction = sys_le16_to_cpu(auth->step);
	event.auth.status_code = sys_le16_to_cpu(auth->status);

	data->supp_cb.auth_resp(data->supp_ctx, &event);
}

static void wifi_mt7628_supp_assoc_reply(const struct device *dev,
					 const struct wifi_mt7628_assoc_resp *assoc, size_t len)
{
	struct wifi_mt7628_data *data = dev->data;
	uint16_t status = sys_le16_to_cpu(assoc->status);
	union wpa_event_data event = {0};

	if (status != MT_DOT11_STATUS_OK) {
		(void)wifi_mt7628_link_reset(dev);
		event.assoc_reject.bssid = data->bss.mac;
		event.assoc_reject.status_code = status;
		data->supp_cb.assoc_resp(data->supp_ctx, &event, status);
		return;
	}

	/* No traffic but the key handshake until the supplicant opens the port. */
	data->link_state = MT_LINK_CONNECTED;
	data->beacon_time = k_uptime_get();
	net_if_dormant_on(data->iface);
	net_if_carrier_on(data->iface);
	k_work_reschedule(&data->link_work, MT_LINK_CHECK_PERIOD);

	event.assoc_info.addr = data->bss.mac;
	event.assoc_info.req_ies = data->assoc_req.ies;
	event.assoc_info.req_ies_len = data->assoc_ies_len;
	event.assoc_info.resp_ies = (const uint8_t *)(assoc + 1);
	event.assoc_info.resp_ies_len = len - sizeof(*assoc);
	event.assoc_info.freq = wifi_mt7628_channel_freq(data->bss.channel);

	data->supp_cb.assoc_resp(data->supp_ctx, &event, status);
}

/* Pass a reply of the access point on to the supplicant. */
static void wifi_mt7628_supp_rx_link(const struct device *dev, const uint8_t *frame, size_t len)
{
	struct wifi_mt7628_data *data = dev->data;
	const struct wifi_mt7628_deauth *deauth = (const void *)frame;

	switch (FIELD_GET(MT_DOT11_FC_TYPE_SUBTYPE, frame[0])) {
	case MT_DOT11_FC_AUTH:
		if (data->link_state == MT_LINK_AUTHENTICATING &&
		    len >= sizeof(struct wifi_mt7628_auth)) {
			wifi_mt7628_supp_auth_reply(dev, (const void *)frame);
		}
		break;
	case MT_DOT11_FC_ASSOC_RESP:
		if (data->link_state == MT_LINK_ASSOCIATING &&
		    len >= sizeof(struct wifi_mt7628_assoc_resp)) {
			wifi_mt7628_supp_assoc_reply(dev, (const void *)frame, len);
		}
		break;
	case MT_DOT11_FC_DEAUTH:
	case MT_DOT11_FC_DISASSOC:
		if (len >= sizeof(*deauth)) {
			wifi_mt7628_supp_link_lost(dev, frame, sys_le16_to_cpu(deauth->reason));
		}
		break;
	default:
		break;
	}
}

static int wifi_mt7628_supp_deauthenticate(void *if_priv, const char *addr,
					   unsigned short reason_code)
{
	const struct device *dev = if_priv;
	struct wifi_mt7628_data *data = dev->data;

	ARG_UNUSED(addr);

	if (data->link_state >= MT_LINK_AUTHENTICATING) {
		(void)wifi_mt7628_link_deauth(dev, reason_code);
	}

	(void)wifi_mt7628_link_reset(dev);

	return 0;
}

static int wifi_mt7628_supp_set_key(void *if_priv, const unsigned char *ifname, enum wpa_alg alg,
				    const unsigned char *addr, int key_idx, int set_tx,
				    const unsigned char *seq, size_t seq_len,
				    const unsigned char *key, size_t key_len,
				    enum key_flag key_flag)
{
	const struct device *dev = if_priv;
	struct wifi_mt7628_data *data = dev->data;
	bool pairwise = (key_flag & KEY_FLAG_PAIRWISE) != 0;
	bool transmit = (key_flag & KEY_FLAG_TX) != 0;

	ARG_UNUSED(ifname);
	ARG_UNUSED(addr);
	ARG_UNUSED(set_tx);
	ARG_UNUSED(seq);
	ARG_UNUSED(seq_len);

	if (alg == WPA_ALG_NONE) {
		if (pairwise) {
			data->key_set = false;
			wifi_mt7628_sta_set_key(dev, MT_STA_AP, 0U, MT_CIPHER_NONE, NULL);
		} else {
			wifi_mt7628_sta_set_key(dev, MT_STA_BROADCAST, 0U, MT_CIPHER_NONE, NULL);
		}

		return 0;
	}

	/* Networks that also admit WPA stations keep a TKIP group key. */
	if (!pairwise && alg == WPA_ALG_TKIP && key_len == MT_TKIP_KEY_SIZE) {
		wifi_mt7628_sta_set_key(dev, MT_STA_BROADCAST, key_idx, MT_CIPHER_TKIP, key);
		return 0;
	}

	if (alg != WPA_ALG_CCMP || key_len != MT_CIPHER_KEY_SIZE) {
		return -ENOTSUP;
	}

	if (!pairwise) {
		wifi_mt7628_sta_set_key(dev, MT_STA_BROADCAST, key_idx, MT_CIPHER_CCMP, key);
		return 0;
	}

	/* The key is first announced for receiving only; it is installed in one step. */
	if (!transmit) {
		return 0;
	}

	/* The last handshake message, queued just before, has to leave unencrypted. */
	k_sleep(MT_LINK_KEY_SETTLE);

	wifi_mt7628_sta_set_key(dev, MT_STA_AP, key_idx, MT_CIPHER_CCMP, key);
	data->tx_packet_number = 0U;
	data->key_set = true;

	return 0;
}

static int wifi_mt7628_supp_set_supp_port(void *if_priv, int authorized, char *bssid)
{
	const struct device *dev = if_priv;
	struct wifi_mt7628_data *data = dev->data;

	ARG_UNUSED(bssid);

	if (authorized != 0) {
		net_if_dormant_off(data->iface);
	} else {
		net_if_dormant_on(data->iface);
	}

	return 0;
}

static int wifi_mt7628_supp_signal_poll(void *if_priv, struct wpa_signal_info *info,
					unsigned char *bssid)
{
	const struct device *dev = if_priv;
	struct wifi_mt7628_data *data = dev->data;

	ARG_UNUSED(bssid);

	memset(info, 0, sizeof(*info));
	info->data.signal = data->bss.rssi;
	info->data.current_tx_rate = MT_DATA_RATE_KBPS;
	info->frequency = wifi_mt7628_channel_freq(data->bss.channel);
	info->current_noise = WPA_INVALID_NOISE;

	return 0;
}

static int wifi_mt7628_supp_get_capa(void *if_priv, struct wpa_driver_capa *capa)
{
	ARG_UNUSED(if_priv);

	memset(capa, 0, sizeof(*capa));
	/* The supplicant asks for authentication and association one by one. */
	capa->flags = WPA_DRIVER_FLAGS_SME;
	capa->key_mgmt = WPA_DRIVER_CAPA_KEY_MGMT_WPA2 | WPA_DRIVER_CAPA_KEY_MGMT_WPA2_PSK;
	capa->enc = WPA_DRIVER_CAPA_ENC_CCMP;
	capa->auth = WPA_DRIVER_AUTH_OPEN;
	capa->max_scan_ssids = 1;

	return 0;
}

/* Report channels 1 to 13 and the 802.11b and 802.11g rates. */
static int wifi_mt7628_supp_get_wiphy(void *if_priv)
{
	static const uint16_t rates_100kbps[] = {10,  20,  55,  110, 60,  90,
						 120, 180, 240, 360, 480, 540};
	static struct wpa_supp_event_supported_band band;
	const struct device *dev = if_priv;
	struct wifi_mt7628_data *data = dev->data;

	memset(&band, 0, sizeof(band));

	for (uint8_t channel = 1U; channel <= MT_SCAN_LAST_CHANNEL; channel++) {
		struct wpa_supp_event_channel *entry = &band.channels[channel - 1U];

		entry->center_frequency = wifi_mt7628_channel_freq(channel);
		entry->wpa_supp_max_power = MT_MAX_POWER_DBM;
		entry->ch_valid = 1;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(rates_100kbps); i++) {
		band.bitrates[i].wpa_supp_bitrate = rates_100kbps[i];
	}

	band.wpa_supp_n_channels = MT_SCAN_LAST_CHANNEL;
	band.wpa_supp_n_bitrates = ARRAY_SIZE(rates_100kbps);

	/* The band, then the end of the list */
	data->supp_cb.get_wiphy_res(data->supp_ctx, &band);
	data->supp_cb.get_wiphy_res(data->supp_ctx, NULL);

	return 0;
}

static void *wifi_mt7628_supp_init(void *supp_drv_if_ctx, const char *iface_name,
				   struct zep_wpa_supp_dev_callbk_fns *callbacks)
{
	struct zep_drv_if_ctx *ctx = supp_drv_if_ctx;
	const struct device *dev = ctx->dev_ctx;
	struct wifi_mt7628_data *data = dev->data;

	ARG_UNUSED(iface_name);

#ifdef CONFIG_WIFI_MT7628_AP
	/* The access point works without the supplicant */
	if (ctx->iface == data->ap.iface) {
		return NULL;
	}
#endif

	data->supp_cb = *callbacks;
	data->supp_ctx = ctx;

	return (void *)dev;
}

static void wifi_mt7628_supp_deinit(void *if_priv)
{
	const struct device *dev = if_priv;
	struct wifi_mt7628_data *data = dev->data;

	data->supp_ctx = NULL;
}

static const struct zep_wpa_supp_dev_ops wifi_mt7628_supp_ops = {
	.init = wifi_mt7628_supp_init,
	.deinit = wifi_mt7628_supp_deinit,
	.scan2 = wifi_mt7628_supp_scan2,
	.get_scan_results2 = wifi_mt7628_supp_get_scan_results2,
	.authenticate = wifi_mt7628_supp_authenticate,
	.associate = wifi_mt7628_supp_associate,
	.deauthenticate = wifi_mt7628_supp_deauthenticate,
	.set_key = wifi_mt7628_supp_set_key,
	.set_supp_port = wifi_mt7628_supp_set_supp_port,
	.signal_poll = wifi_mt7628_supp_signal_poll,
	.get_capa = wifi_mt7628_supp_get_capa,
	.get_wiphy = wifi_mt7628_supp_get_wiphy,
};

#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT */

#ifdef CONFIG_WIFI_MT7628_AP
static const struct wifi_mgmt_ops wifi_mt7628_mgmt_ops;

DEFINE_WIFI_NM_INSTANCE(mt7628, &wifi_mt7628_mgmt_ops);
#endif

/* The first interface of the device is the station, the second the access point. */
static void wifi_mt7628_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct wifi_mt7628_data *data = dev->data;

	net_if_set_link_addr(iface, data->mac_addr, sizeof(data->mac_addr), NET_LINK_ETHERNET);
	ethernet_init(iface);
	net_eth_set_if_type_wifi(iface);
	net_if_carrier_off(iface);

#ifdef CONFIG_WIFI_MT7628_AP
	if (data->iface != NULL) {
		data->ap.iface = iface;
		(void)wifi_nm_register_mgd_type_iface(&WIFI_NM_NAME(mt7628), WIFI_TYPE_SAP, iface);
		return;
	}

	/* The supplicant registers the station interface itself */
	if (!IS_ENABLED(CONFIG_WIFI_NM_WPA_SUPPLICANT)) {
		(void)wifi_nm_register_mgd_type_iface(&WIFI_NM_NAME(mt7628), WIFI_TYPE_STA, iface);
	}
#endif

	data->iface = iface;
}

static int wifi_mt7628_init(const struct device *dev)
{
	const struct wifi_mt7628_config *cfg = dev->config;
	struct wifi_mt7628_data *data = dev->data;
	int ret;

	LOG_INF("ASIC revision %04x%04x", wifi_mt7628_read(dev, MT_TOP_CHIP_ID) & 0xffffU,
		wifi_mt7628_read(dev, MT_TOP_HW_VERSION) & 0xffffU);

	data->dev = dev;
	k_work_init_delayable(&data->scan_work, wifi_mt7628_scan_work);
	k_work_init_delayable(&data->link_work, wifi_mt7628_link_work);
	k_mutex_init(&data->tx_lock);
#ifdef CONFIG_WIFI_MT7628_AP
	wifi_mt7628_ap_init(dev);
#endif
	k_sem_init(&data->rx_pending, 0, 1);
	k_sem_init(&data->mcu_reply, 0, 1);

	wifi_mt7628_write(dev, MT_HIF_INT_ENABLE, 0U);
	wifi_mt7628_write(dev, MT_HIF_INT_STATUS, UINT32_MAX);

	ret = wifi_mt7628_cal_load(dev);
	if (ret != 0) {
		return ret;
	}

	wifi_mt7628_dma_setup(dev);
	wifi_mt7628_dma_enable(dev);

	k_thread_create(&data->rx_thread, data->rx_stack, K_KERNEL_STACK_SIZEOF(data->rx_stack),
			wifi_mt7628_rx_thread, (void *)dev, NULL, NULL, MT_RX_PRIORITY, 0,
			K_NO_WAIT);
	k_thread_name_set(&data->rx_thread, "wifi_mt7628_rx");

	data->started = true;
	cfg->irq_config();
	wifi_mt7628_write(dev, MT_HIF_INT_ENABLE, MT_HIF_INT_RX_ALL);

	ret = wifi_mt7628_fw_start(dev);
	if (ret != 0) {
		return ret;
	}

	wifi_mt7628_sched_setup(dev);

	ret = wifi_mt7628_cal_send(dev);
	if (ret != 0) {
		LOG_ERR("Failed to send the calibration data (%d)", ret);
		return ret;
	}

	wifi_mt7628_mac_setup(dev);

	data->channel = MT_DEFAULT_CHANNEL;
	ret = wifi_mt7628_set_channel(dev, data->channel);
	if (ret != 0) {
		LOG_ERR("Failed to set the channel (%d)", ret);
		return ret;
	}

	LOG_INF("MAC address %02x:%02x:%02x:%02x:%02x:%02x", data->mac_addr[0], data->mac_addr[1],
		data->mac_addr[2], data->mac_addr[3], data->mac_addr[4], data->mac_addr[5]);

	return 0;
}

static const struct wifi_mgmt_ops wifi_mt7628_mgmt_ops = {
	.scan = wifi_mt7628_scan,
	.connect = wifi_mt7628_connect,
	.disconnect = wifi_mt7628_disconnect,
	.iface_status = wifi_mt7628_iface_status,
#ifdef CONFIG_WIFI_MT7628_AP
	.ap_enable = wifi_mt7628_ap_enable,
	.ap_disable = wifi_mt7628_ap_disable,
	.ap_sta_disconnect = wifi_mt7628_ap_sta_disconnect,
#endif
};

static DEVICE_API(wifi_native, wifi_mt7628_api) = {
	.wifi_iface.iface_api.init = wifi_mt7628_iface_init,
	.wifi_iface.send = wifi_mt7628_send,
	.wifi_mgmt_api = &wifi_mt7628_mgmt_ops,
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT
	.wifi_drv_ops = &wifi_mt7628_supp_ops,
#endif
};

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
	NET_DEVICE_DT_INST_DEFINE(n, wifi_mt7628_init, NULL, &wifi_mt7628_data_##n,                \
				  &wifi_mt7628_config_##n, CONFIG_WIFI_INIT_PRIORITY,              \
				  &wifi_mt7628_api, ETHERNET_L2, NET_L2_GET_CTX_TYPE(ETHERNET_L2), \
				  NET_ETH_MTU);                                                    \
                                                                                                   \
	IF_ENABLED(CONFIG_WIFI_MT7628_AP,                                                          \
		   (NET_DEVICE_DT_INST_ADD_IFACE(n, ETHERNET_L2, NET_L2_GET_CTX_TYPE(ETHERNET_L2), \
						 NET_ETH_MTU, 1);))

DT_INST_FOREACH_STATUS_OKAY(WIFI_MT7628_INIT)
