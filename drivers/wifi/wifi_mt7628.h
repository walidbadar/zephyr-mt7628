/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_WIFI_WIFI_MT7628_H_
#define ZEPHYR_DRIVERS_WIFI_WIFI_MT7628_H_

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

/* Chip identification and boot state */
#define MT_TOP_HW_VERSION    0x1000
#define MT_TOP_CHIP_ID       0x1008
#define MT_TOP_BOOT_STATE    0x1134
#define MT_TOP_BOOT_ROM_IDLE BIT(0)
#define MT_TOP_BOOT_FW_UP    BIT(1)

/*
 * Only the first megabyte of the chip is mapped. A register above it is
 * reached by pointing this window at its 512 KiB block.
 */
#define MT_WINDOW_SELECT 0x2504
#define MT_WINDOW_START  0x80000
#define MT_WINDOW_SIZE   0x80000
#define MT_DIRECT_LIMIT  0x100000

/* Host interface */
#define MT_HIF_INT_STATUS      0x4200
#define MT_HIF_INT_ENABLE      0x4204
#define MT_HIF_INT_RX_DONE(n)  BIT(n)
#define MT_HIF_INT_RX_ALL      GENMASK(1, 0)
/* An event of the MAC, such as a beacon time */
#define MT_HIF_INT_MAC_EVENT   BIT(27)
#define MT_HIF_DMA_CFG         0x4208
#define MT_HIF_DMA_TX_EN       BIT(0)
#define MT_HIF_DMA_TX_BUSY     BIT(1)
#define MT_HIF_DMA_RX_EN       BIT(2)
#define MT_HIF_DMA_RX_BUSY     BIT(3)
#define MT_HIF_DMA_BURST       GENMASK(5, 4)
#define MT_HIF_DMA_TX_WB_DONE  BIT(6)
#define MT_HIF_DMA_SW_RESET    BIT(24)
#define MT_HIF_DMA_TX_EOF      BIT(25)
#define MT_HIF_DMA_CFG_DEFAULT 0x52000850
#define MT_HIF_DMA_IDX_RESET   0x420c
#define MT_HIF_INT_DELAY       0x4210

/* Four registers per ring: descriptor base, count, CPU index, DMA index */
#define MT_HIF_TX_RING(n) (0x4300 + (n) * 0x10)
#define MT_HIF_RX_RING(n) (0x4400 + (n) * 0x10)
#define MT_RING_BASE      0x0
#define MT_RING_COUNT     0x4
#define MT_RING_CPU_IDX   0x8
#define MT_RING_DMA_IDX   0xc

/* Transmit scheduler of the host interface */
#define MT_SCH_AIRTIME_LIMIT(n) (0x4500 + (n) * 4)
#define MT_SCH_QUEUE_PAGES(n)   (0x4540 + (n) * 4)
#define MT_SCH_QUEUE_PRIO_LO    0x4580
#define MT_SCH_QUEUE_PRIO_HI    0x4584
#define MT_SCH_TOTAL_PAGES      0x4588
#define MT_SCH_TOTAL_PAGES_MODE (2U << 28)
#define MT_SCH_MAX_FRAME_PAGES  0x458c
#define MT_SCH_CTRL             0x4594
#define MT_SCH_CTRL_FORCE_QUEUE GENMASK(4, 0)
#define MT_SCH_CTRL_BYPASS      BIT(5)
#define MT_SCH_CTRL_ENABLE      BIT(6)
#define MT_SCH_CTRL_RESET       BIT(8)
#define MT_SCH_GROUP_PAGES(n)   (0x4598 + (n) * 4)
#define MT_SCH_GROUP_QUEUES(n)  (0x45b0 + (n) * 4)
#define MT_SCH_HIGH_PRIO_LO     0x45bc
#define MT_SCH_HIGH_PRIO_HI     0x45c0
#define MT_SCH_PRIO_MASK        0x45c4
#define MT_SCH_SHARED_PAGES     0x45c8

/* Queue priority maps the vendor uses; their encoding is not documented */
#define MT_SCH_HIGH_PRIO_LO_DEFAULT  0x55555553
#define MT_SCH_HIGH_PRIO_HI_DEFAULT  0x78555555
#define MT_SCH_QUEUE_PRIO_LO_DEFAULT 0x2b1a096e
#define MT_SCH_QUEUE_PRIO_HI_DEFAULT 0x785f4d3c
#define MT_SCH_AIRTIME_UNLIMITED     0xfffff
#define MT_SCH_AIRTIME_LIMITS        16

/* Packet buffer engine */
#define MT_PSE_HIF_QUOTA       0x8120
#define MT_PSE_HIF_QUOTA_MAX   GENMASK(27, 16)
#define MT_PSE_FREE_PRIO       0x8138
#define MT_PSE_FREE_PRIO_VALUE ((7U << 0) | (6U << 3) | (4U << 12))
#define MT_PSE_REDIRECT        0x8194
#define MT_PSE_REDIRECT_TAG    GENMASK(15, 8)
#define MT_PSE_REDIRECT_WRITE  BIT(16)
#define MT_PSE_REDIRECT_BUSY   BIT(31)
#define MT_PSE_REDIRECT_TAGS   128

/* Second window, used for the per-station tables in the packet buffer */
#define MT_TABLE_WINDOW_SELECT 0x2500
#define MT_TABLE_WINDOW_TARGET 0xa5000000
#define MT_TABLE_WINDOW_START  0x40000

/* Rate adaptation and aggregation */
#define MT_AGG_RATE_CTRL           0x21210
#define MT_AGG_RATE_CTRL_RTS_STEP  GENMASK(12, 8)
#define MT_AGG_RATE_CTRL_DN_RATIO  GENMASK(17, 16)
#define MT_AGG_RATE_CTRL_DN_EN     BIT(19)
#define MT_AGG_RATE_CTRL_UP_EXTRA  GENMASK(22, 20)
/* Attempts at each of the eight rate steps before moving up or down */
#define MT_AGG_RATE_UP_LIMIT       0x21214
#define MT_AGG_RATE_DN_LIMIT       0x21218
#define MT_AGG_RATE_STEPS(s0, s1, s2, s3, s4, s5, s6, s7)                                          \
	((s0) | ((s1) << 4) | ((s2) << 8) | ((s3) << 12) | ((s4) << 16) | ((s5) << 20) |          \
	 ((s6) << 24) | ((s7) << 28))
/* Frames per aggregate, one byte per access category */
#define MT_AGG_FRAME_LIMIT(n)      (0x21240 + (n) * 4)
#define MT_AGG_FRAMES_PER_AC(n)    ((n) * 0x01010101U)
/* Block ack window sizes the chip may pick from, one byte each */
#define MT_AGG_WINDOW_SIZE(n)      (0x21248 + (n) * 4)
#define MT_AGG_WINDOWS(a, b, c, d) ((a) | ((b) << 8) | ((c) << 16) | ((d) << 24))
#define MT_AGG_RTS                 0x21254
#define MT_AGG_RTS_FRAMES          GENMASK(31, 25)
#define MT_AGG_CTRL                0x21270
#define MT_AGG_CTRL_NO_BA_RULE     BIT(1)
#define MT_AGG_CTRL_CFEND_RATE     GENMASK(15, 4)
#define MT_AGG_CTRL_BAR_RATE       GENMASK(31, 20)
#define MT_AGG_QUIRKS              0x212d8
#define MT_AGG_QUIRKS_MT7628       GENMASK(4, 2)
#define MT_AGG_BANDWIDTH           0x212ec
#define MT_AGG_BANDWIDTH_MODE      GENMASK(3, 2)
#define MT_AGG_RETRY               0x212f4
#define MT_AGG_RETRY_RTS_LIMIT     GENMASK(11, 7)
#define MT_AGG_RETRY_BAR_LIMIT     GENMASK(15, 12)

/* Rate codes of control frames: OFDM 6 Mbit/s and 24 Mbit/s */
#define MT_RATE_CODE_OFDM_6M  0x4b
#define MT_RATE_CODE_OFDM_24M 0x69

/* MAC arbiter */
#define MT_ARB_RX_CTRL      0x21470
#define MT_ARB_RX_ENABLE    BIT(0)
#define MT_ARB_CTRL         0x21480
#define MT_ARB_CTRL_TX_HALT BIT(8)
#define MT_ARB_CTRL_RX_HALT BIT(9)
/* How the beacon queue works, and what goes first at a beacon time */
#define MT_ARB_CTRL_BEACON_MODE        GENMASK(1, 0)
#define MT_ARB_CTRL_BEACON_MODE_AP     1
#define MT_ARB_CTRL_TBTT_BEACON_FIRST  BIT(30)
#define MT_ARB_CTRL_TBTT_BCAST_FIRST   BIT(31)
#define MT_ARB_TX_ENABLE    0x21500
#define MT_ARB_TX_DISABLE   0x21510
#define MT_ARB_TX_DATA      0xf3def
#define MT_ARB_BEACON_START      0x21518
#define MT_ARB_BEACON_START_BSS0 BIT(0)

/* MAC transmit */
#define MT_TMAC_CTRL            0x21600
#define MT_TMAC_CTRL_TX_STREAMS GENMASK(17, 16)
#define MT_TMAC_CTRL_SETUP      (BIT(26) | BIT(23) | BIT(1) | BIT(0))
#define MT_TMAC_TX_REQ          0x2169c
#define MT_TMAC_TX_REQ_MT7628   BIT(27)
#define MT_TMAC_TX_REQ_CCA      GENMASK(31, 30)
#define MT_TMAC_TX_REQ_CCA_PREAMBLE 2
#define MT_TMAC_PROTECT         0x216b4
#define MT_TMAC_PROTECT_SPE     BIT(23)
#define MT_TMAC_TIMEOUT_CCK   0x21690
#define MT_TMAC_TIMEOUT_OFDM  0x21694
#define MT_TMAC_TIMEOUT(plcp, cca) (((cca) << 16) | (plcp))
#define MT_TMAC_RX_REQ_DELAY  0x216a0
#define MT_TMAC_IFS           0x216a4
#define MT_TMAC_IFS_VALUE(eifs, rifs, sifs, slot)                                                  \
	((eifs) | ((rifs) << 10) | ((sifs) << 16) | ((slot) << 24))

/* MAC receive */
#define MT_RMAC_FILTER           0x21800
#define MT_RMAC_DROP_STBC_MULTI  BIT(0)
#define MT_RMAC_DROP_BAD_FCS     BIT(1)
#define MT_RMAC_DROP_PROBE_REQ   BIT(4)
#define MT_RMAC_DROP_MCAST       BIT(5)
#define MT_RMAC_DROP_BCAST       BIT(6)
#define MT_RMAC_DROP_MCAST_MISS  BIT(7)
#define MT_RMAC_DROP_A3_ADDR     BIT(8)
#define MT_RMAC_DROP_A3_BSSID    BIT(9)
#define MT_RMAC_DROP_A2_BSSID    BIT(10)
#define MT_RMAC_DROP_BEACON      BIT(11)
#define MT_RMAC_DROP_REPORT      BIT(12)
#define MT_RMAC_DROP_CTL_OTHER   BIT(13)
#define MT_RMAC_DROP_CTS         BIT(14)
#define MT_RMAC_DROP_RTS         BIT(15)
#define MT_RMAC_DROP_DUPLICATE   BIT(16)
#define MT_RMAC_DROP_OTHER_BSS   BIT(17)
#define MT_RMAC_DROP_OTHER_TIM   BIT(19)
#define MT_RMAC_DROP_NDPA        BIT(20)
#define MT_RMAC_DROP_CTL_UNKNOWN BIT(21)
#define MT_RMAC_OWN_ADDR_LO(n)   (0x21824 + (n) * 8)
#define MT_RMAC_OWN_ADDR_HI(n)   (0x21828 + (n) * 8)
#define MT_RMAC_OWN_ADDR_VALID   BIT(16)
#define MT_RMAC_BSSID_LO(n)      (0x21804 + (n) * 8)
#define MT_RMAC_BSSID_HI(n)      (0x21808 + (n) * 8)
#define MT_RMAC_BSSID_VALID      BIT(16)
#define MT_RMAC_CTRL             0x21878
#define MT_RMAC_CTRL_BSS_MASK    GENMASK(25, 24)
#define MT_RMAC_CTRL_LONG_LEN    BIT(30)
#define MT_RMAC_STREAMS          0x21880
#define MT_RMAC_STREAMS_SMPS     GENMASK(21, 20)
#define MT_RMAC_STREAMS_RX       GENMASK(24, 22)
#define MT_RMAC_CHANNEL          0x21890
#define MT_RMAC_LEN_LIMIT        0x21898
#define MT_RMAC_LEN_LIMIT_MASK   GENMASK(23, 0)
#define MT_RMAC_LEN_LIMIT_VALUE  0x19000
#define MT_RMAC_FILTER_EXT       0x218a4
#define MT_RMAC_TIMING_MEAS      0x218e0
#define MT_RMAC_TIMING_MEAS_EN   BIT(31)

/* Routing of received frames between the host and the MCU */
#define MT_RXDMA_CTRL            0x21c00
#define MT_RXDMA_CTRL_MAX_LEN    GENMASK(15, 0)
#define MT_RXDMA_CTRL_DROP_VEC   BIT(17)
#define MT_RXDMA_MCU_INFO        0x21c04
#define MT_RXDMA_MCU_INFO_GROUPS GENMASK(13, 11)
#define MT_RXDMA_FRAME_DEST      0x21c70
#define MT_RXDMA_FRAME_DEST_HOST 0xc0000000
#define MT_RXDMA_VEC_DEST        0x21c7c
/* Transmit status reports are batched: up to 31 of them or 32 us */
/* Moves the frames of a transmit queue to another place of the packet buffer */
#define MT_TXDMA_MOVE            0x21c08
#define MT_TXDMA_MOVE_QUEUE      GENMASK(20, 16)
#define MT_TXDMA_MOVE_TO_PORT    GENMASK(23, 22)
#define MT_TXDMA_MOVE_TO_QUEUE   GENMASK(28, 24)
#define MT_TXDMA_MOVE_BY_BSS     BIT(29)
#define MT_TXDMA_MOVE_BUSY       BIT(31)
/* Port and queue of the free pages */
#define MT_PSE_PORT_FREE         3
#define MT_PSE_QUEUE_FREE        8
#define MT_TXDMA_STATUS_MCU      0x21c80
#define MT_TXDMA_STATUS_HOST     0x21c84
#define MT_TXDMA_STATUS_QUEUES   GENMASK(6, 0)
#define MT_TXDMA_STATUS_COUNT    GENMASK(12, 8)
#define MT_TXDMA_STATUS_TIMEOUT  GENMASK(27, 16)
#define MT_RXDMA_TIMING_DEST     0x21c88

#define MT_SEC_CTRL       0x21a04
#define MT_SEC_CTRL_RESET (BIT(18) | GENMASK(1, 0))

/* Station table: update strobe, global controls and the entries */
#define MT_STA_UPDATE            0x23000
#define MT_STA_UPDATE_INDEX      GENMASK(7, 0)
#define MT_STA_UPDATE_TX_INFO    BIT(11)
#define MT_STA_UPDATE_ADM_CLEAR  BIT(12)
#define MT_STA_UPDATE_TX_CLEAR   BIT(14)
#define MT_STA_UPDATE_RX_CLEAR   BIT(15)
#define MT_STA_UPDATE_BUSY       BIT(16)
#define MT_STA_RX_MOVE           0x23008
#define MT_STA_RX_MOVE_MODE      BIT(23)
#define MT_STA_ENTRY(n)          (0x28000 + (n) * 32)
#define MT_STA_PSM_UNLOCK        0x2a300
#define MT_STA_PSM_UNLOCK_EN     BIT(31)
#define MT_STA_COUNT             128
#define MT_STA_BROADCAST         (MT_STA_COUNT - 1)

/* Word 0 to 4 of a station entry */
#define MT_STA_W0_ADDR_HI    GENMASK(15, 0)
#define MT_STA_W0_MATCH_A1   BIT(22)
#define MT_STA_W0_KEY_INDEX  GENMASK(24, 23)
#define MT_STA_W0_KEY_VALID  BIT(26)
#define MT_STA_W0_VALID      BIT(28)
#define MT_STA_W0_MATCH_A2   BIT(29)
#define MT_STA_W2_CIPHER     GENMASK(6, 3)
#define MT_STA_W2_ADMISSION  BIT(30)
#define MT_STA_W3_TX_PAGE    GENMASK(10, 0)
#define MT_STA_W3_TX_SLOT    GENMASK(15, 11)
#define MT_STA_W3_STAT_PAGE  GENMASK(26, 16)
#define MT_STA_W3_KEEP_PSM   (BIT(29) | BIT(28))
#define MT_STA_W4_KEY_PAGE   GENMASK(10, 0)
#define MT_STA_W4_KEY_SLOT   GENMASK(16, 11)
#define MT_STA_W4_STAT_SLOT  GENMASK(22, 17)

/*
 * Each station also has transmit, key and statistics records in the packet
 * buffer. Its pages are 128 bytes; the three tables follow each other.
 */
#define MT_STA_TX_INFO_SIZE 64
#define MT_STA_KEY_SIZE     64
#define MT_STA_STAT_SIZE    32
#define MT_STA_PAGE_SIZE    128
#define MT_STA_TX_INFO(n)   (MT_TABLE_WINDOW_START + (n) * MT_STA_TX_INFO_SIZE)
#define MT_STA_KEY(n)       (MT_STA_TX_INFO(MT_STA_COUNT) + (n) * MT_STA_KEY_SIZE)
#define MT_STA_STAT(n)      (MT_STA_KEY(MT_STA_COUNT) + (n) * MT_STA_STAT_SIZE)

/* Ciphers of a station entry and of a received frame */
#define MT_CIPHER_NONE 0
#define MT_CIPHER_TKIP 2
#define MT_CIPHER_CCMP 4

/* The key starts its record; the rest of these 32 bytes stays zero for CCMP */
#define MT_STA_KEY_DATA_SIZE 32
#define MT_CIPHER_KEY_SIZE   16

/* A TKIP key carries two MIC keys after the cipher key, the record swaps them */
#define MT_TKIP_KEY_SIZE      32
#define MT_TKIP_MIC_KEY_SIZE  8
#define MT_TKIP_KEY_TX_MIC    16
#define MT_TKIP_KEY_RX_MIC    24
#define MT_TKIP_RECORD_RX_MIC 16
#define MT_TKIP_RECORD_TX_MIC 24

/* Beacon timing */
#define MT_LPON_BSS_MODE        0x24020
#define MT_LPON_BSS_MODE_MASK   GENMASK(31, 29)
#define MT_LPON_SUB_BEACON      0x240a0
#define MT_LPON_SUB_BEACON_TIME GENMASK(19, 0)
/* Time before a beacon time at which the host is told, in units of 64 us */
#define MT_LPON_PRE_TBTT        0x24030
/* Beacon period in units of 1024 us */
#define MT_LPON_TBTT            0x24034
#define MT_LPON_TBTT_PERIOD     GENMASK(15, 0)
#define MT_LPON_TBTT_ENABLE     BIT(31)
#define MT_LPON_TBTT_TIMER      0x2405c
#define MT_LPON_TBTT_TIMER_START 0x99

/* Events of the MAC behind MT_HIF_INT_MAC_EVENT */
#define MT_MAC_INT_STATUS   0x24454
#define MT_MAC_INT_ENABLE   0x24458
#define MT_MAC_INT_PRE_TBTT BIT(31)

/* Registers behind the window */
/* Descriptor words 1 to 5 the chip uses for frames it sends by itself */
#define MT_TX_TEMPLATE(word)     (0x800c0040 + ((word) - 1) * 4)
#define MT_RXFIFO_INFO           0x800c0068
#define MT_RXFIFO_INFO_GROUPS    GENMASK(2, 0)
#define MT_ROM_DOWNLOAD_CTRL     0x50012498
#define MT_ROM_DOWNLOAD_ENABLE   0x5
#define MT_TXFIFO_RESET          0x800c0070
#define MT_TXFIFO_ABORT          BIT(16)
#define MT_TXFIFO_FLUSH          BIT(17)
#define MT_TXFIFO_ABORT_DONE     BIT(20)
#define MT_TXFIFO_FLUSH_DONE     BIT(21)

#define MT_HW_VERSION_E1 0x8a00

#define MT_TX_RING_VOICE 3
#define MT_TX_RING_MCU  5
#define MT_TX_RING_BEACON 7
#define MT_RX_RING_DATA 0
#define MT_RX_RING_MCU  1
#define MT_RX_RINGS     2

/* Second word of a DMA descriptor */
#define MT_DESC_LEN  GENMASK(29, 16)
#define MT_DESC_LAST BIT(30)
#define MT_DESC_DONE BIT(31)

/* A received buffer starts with its length and, in the top bits, its type */
#define MT_RX_TYPE       GENMASK(31, 29)
#define MT_RX_TYPE_FRAME 2
#define MT_RX_TYPE_EVENT 7

/*
 * A received frame follows four status words and the optional groups the
 * first word announces, plus two bytes when its header was padded.
 */
#define MT_RX_FRAME_LEN        GENMASK(15, 0)
#define MT_RX_FRAME_GROUP_KEY  BIT(25)
#define MT_RX_FRAME_GROUP_TIME BIT(26)
#define MT_RX_FRAME_GROUP_PHY  BIT(27)
#define MT_RX_FRAME_GROUP_ADDR BIT(28)
#define MT_RX_FRAME_PADDED     BIT(22)
#define MT_RX_FRAME_CHANNEL    GENMASK(15, 9)
#define MT_RX_FRAME_CIPHER     GENMASK(15, 12)
#define MT_RX_FRAME_BAD_FCS    BIT(17)
#define MT_RX_FRAME_BAD_CIPHER (BIT(18) | BIT(19) | BIT(20) | BIT(21))
#define MT_RX_FRAME_TOO_LONG   BIT(24)
#define MT_RX_STATUS_SIZE      16
#define MT_RX_GROUP_KEY_SIZE   16
#define MT_RX_GROUP_TIME_SIZE  8
#define MT_RX_GROUP_PHY_SIZE   24
#define MT_RX_GROUP_ADDR_SIZE  16

/* Fourth word of the PHY group: signal strength of each antenna in dBm */
#define MT_RX_PHY_RSSI_WORD 3
#define MT_RX_PHY_RSSI_0    GENMASK(7, 0)
#define MT_RX_PHY_RSSI_1    GENMASK(27, 20)

/*
 * A frame to send follows eight descriptor words. Word 0 holds the length and
 * the queue, word 1 the station and header, word 2 the frame type and rate
 * mode, word 3 the attempts, word 5 the status request and word 6 the rate.
 */
#define MT_TXD_SIZE            32
#define MT_TXD0_LEN            GENMASK(15, 0)
#define MT_TXD0_QUEUE          GENMASK(30, 27)
#define MT_TXD1_STATION        GENMASK(7, 0)
#define MT_TXD1_HDR_WORDS      GENMASK(12, 8)
#define MT_TXD1_HDR_DOT11      (2U << 13)
#define MT_TXD1_LONG           BIT(15)
#define MT_TXD1_PROTECTED      BIT(23)
#define MT_TXD2_SUBTYPE        GENMASK(3, 0)
#define MT_TXD2_TYPE           GENMASK(5, 4)
#define MT_TXD2_GROUP_ADDR     BIT(10)
#define MT_TXD2_NO_AGGREGATION BIT(29)
#define MT_TXD2_FIXED_RATE     BIT(31)
#define MT_TXD3_ATTEMPTS       GENMASK(15, 11)
#define MT_TXD3_ATTEMPTS_MAX   15
#define MT_TXD3_ATTEMPTS_BEACON 31
#define MT_TXD3_PN_VALID       BIT(30)
#define MT_TXD5_PN_HIGH        GENMASK(31, 16)
#define MT_TXD5_SW_POWER_SAVE  BIT(13)
#define MT_TXD6_FIXED_BW       BIT(10)
#define MT_TXD6_RATE           GENMASK(29, 18)

/* Rate codes of the 802.11b rates */
#define MT_RATE_CODE_CCK_1M  0
#define MT_RATE_CODE_CCK_11M 3

/* 802.11 management frame */
#define MT_DOT11_FC_TYPE_SUBTYPE GENMASK(7, 2)
#define MT_DOT11_FC_ASSOC_REQ    0x00
#define MT_DOT11_FC_ASSOC_RESP   0x04
#define MT_DOT11_FC_PROBE_REQ    0x10
#define MT_DOT11_FC_PROBE_RESP   0x14
#define MT_DOT11_FC_BEACON       0x20
#define MT_DOT11_FC_DISASSOC     0x28
#define MT_DOT11_FC_AUTH         0x2c
#define MT_DOT11_FC_DEAUTH       0x30
#define MT_DOT11_FC_REASSOC_REQ  0x08
#define MT_DOT11_FC_PS_POLL      0x29
#define MT_DOT11_FC_SUBTYPE      GENMASK(7, 4)
#define MT_DOT11_FC_TYPE         GENMASK(3, 2)
#define MT_DOT11_TYPE_DATA       2
/* Data frame subtypes: one bit for frames without data, one for a QoS field */
#define MT_DOT11_FC_NO_DATA      BIT(6)
#define MT_DOT11_FC_QOS          BIT(7)
#define MT_DOT11_QOS_SIZE        2
/* Second byte of the frame control field */
#define MT_DOT11_FC_TO_AP        BIT(0)
#define MT_DOT11_FC_FROM_AP      BIT(1)
#define MT_DOT11_FC_POWER_SAVE   BIT(4)
#define MT_DOT11_FC_MORE_DATA    BIT(5)
#define MT_DOT11_FC_PROTECTED    BIT(6)
#define MT_DOT11_ADDR1           4
#define MT_DOT11_HDR_SIZE        24
#define MT_DOT11_ADDR3           16
#define MT_DOT11_BEACON_INTERVAL  32
#define MT_DOT11_CAPABILITY       34
#define MT_DOT11_CAP_ESS         BIT(0)
#define MT_DOT11_CAP_PRIVACY     BIT(4)
#define MT_DOT11_CAP_SHORT_SLOT  BIT(10)
#define MT_DOT11_AUTH_OPEN       0
#define MT_DOT11_AUTH_REPLY      2
#define MT_DOT11_STATUS_OK       0
#define MT_DOT11_REASON_LEAVING  3
#define MT_DOT11_REASON_INACTIVE  4
#define MT_DOT11_REASON_NOT_JOINED 7
#define MT_DOT11_STATUS_AUTH_UNSUPPORTED 13
#define MT_DOT11_STATUS_AP_FULL  17
/* A PS-Poll frame: frame control, association ID, network, sender */
#define MT_DOT11_PS_POLL_SIZE    16
#define MT_DOT11_PS_POLL_SENDER  10
/* The two highest bits of an association ID are always set */
#define MT_DOT11_AID_FLAGS       0xc000
/* A request to join again names the current access point before its elements */
#define MT_DOT11_REASSOC_AP_SIZE 6
#define MT_DOT11_BEACON_IES      36
#define MT_DOT11_SSID_MAX        32

/* Information elements: one byte identifier, one byte length, then the body */
#define MT_DOT11_IE_HDR_SIZE  2
#define MT_DOT11_IE_SSID      0
#define MT_DOT11_IE_RATES     1
#define MT_DOT11_IE_CHANNEL   3
#define MT_DOT11_IE_TIM       5
#define MT_DOT11_IE_ERP       42
#define MT_DOT11_IE_RSN       48
#define MT_DOT11_IE_EXT_RATES 50
#define MT_DOT11_IE_VENDOR    221

/*
 * RSN element body: version, group cipher, then the counted lists of pairwise
 * ciphers and of key management suites, then the capabilities.
 */
#define MT_RSN_PAIRWISE_COUNT   6
#define MT_RSN_COUNT_SIZE       2
#define MT_RSN_SUITE_SIZE       4
#define MT_RSN_SUITE_TYPE       3
#define MT_RSN_MIN_SIZE         18
#define MT_RSN_AKM_EAP          1
#define MT_RSN_AKM_PSK          2
#define MT_RSN_AKM_EAP_SHA256   5
#define MT_RSN_AKM_PSK_SHA256   6
#define MT_RSN_AKM_SAE          8
#define MT_RSN_CAP_MFP_REQUIRED BIT(6)
#define MT_RSN_CAP_MFP_CAPABLE  BIT(7)

/* Vendor element that announces WPA version 1 */
#define MT_WPA_IE_OUI_TYPE {0x00, 0x50, 0xf2, 0x01}

/* Header between an 802.11 data header and the payload, before the EtherType */
#define MT_LLC_SNAP_HEADER {0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00}

/* Rates in units of 500 kbit/s */
#define MT_DOT11_RATES     {2, 4, 11, 22, 12, 18, 24, 36}
#define MT_DOT11_EXT_RATES {48, 72, 96, 108}
/* As an access point: the 802.11b rates are the ones every station must support */
#define MT_DOT11_AP_RATES  {0x82, 0x84, 0x8b, 0x96, 12, 18, 24, 36}

/* MCU message header fields */
#define MT_MSG_ROM_HDR_SIZE 12
#define MT_MSG_MAX          4096
#define MT_MSG_TYPE_CMD     0xa0
#define MT_MSG_PORT_CMD     0x8000
#define MT_MSG_PORT_DATA    0xc000
#define MT_MSG_MODE_SET     1
#define MT_MSG_MODE_NONE    3
#define MT_MSG_SEQ_MAX      15

#define MT_CMD_DOWNLOAD_BEGIN 0x01
#define MT_CMD_FW_START       0x02
#define MT_CMD_EXTENDED       0xed
#define MT_CMD_DOWNLOAD_DATA  0xee
#define MT_EXT_CMD_CHANNEL    0x08
#define MT_EXT_CMD_TX_POWER   0x11
#define MT_EXT_CMD_CAL_DATA   0x21

#define MT_FW_LOAD_ADDR      0x100000
#define MT_FW_DOWNLOAD_ACK   BIT(31)
/* The download length in the firmware trailer leaves out a 4 byte checksum */
#define MT_FW_CHECKSUM_SIZE  4

/* Calibration data layout */
#define MT_CAL_SIZE        1024
#define MT_CAL_CHIP_ID     0x000
#define MT_CAL_MAC_ADDR    0x004
#define MT_CAL_ANTENNAS      0x034
#define MT_CAL_ANTENNAS_RX   GENMASK(3, 0)
#define MT_CAL_ANTENNAS_TX   GENMASK(7, 4)
#define MT_CAL_TEMP_COMP     0x036
#define MT_CAL_TSSI          0x037
#define MT_CAL_BW40_DELTA    0x050
#define MT_CAL_TARGET_PWR    0x058
#define MT_CAL_CHAN_DELTA_0  0x059
#define MT_CAL_TARGET_PWR_1  0x05e
#define MT_CAL_CHAN_DELTA_1  0x05f
#define MT_CAL_CHAN_DELTA_LEN 3
#define MT_CAL_RATE_PWR      0x0a0
#define MT_CAL_RATE_PWR_LEN  14
#define MT_CAL_TEMP_STEPS    0x0c6
#define MT_CAL_TEMP_STEPS_LEN 17
#define MT_CAL_PWR_VALID   BIT(7)
#define MT_CAL_PWR_POSITIVE BIT(6)
#define MT_CAL_TARGET_NEGATIVE BIT(6)
#define MT_CAL_PWR_VALUE   GENMASK(5, 0)
#define MT_CAL_MSG_ENTRIES 255

#define MT_MCU_TX_DESCS  32
#define MT_MCU_RX_DESCS  16
#define MT_DATA_RX_DESCS 32
#define MT_DATA_TX_DESCS 16
#define MT_TX_BUF_SIZE   2048
#define MT_TX_FRAME_MAX  (MT_TX_BUF_SIZE - MT_TXD_SIZE)
#define MT_TX_ATTEMPTS   8
#define MT_RX_BUF_SIZE   2048

#define MT_MCU_DRAIN_TIMEOUT_US 1000000
#define MT_MCU_REPLY_TIMEOUT    K_SECONDS(3)

/* Events for the supplicant are made on the receive thread */
#define MT_RX_STACK_SIZE (IS_ENABLED(CONFIG_WIFI_NM_WPA_SUPPLICANT) ? 4096 : 2048)
#define MT_RX_PRIORITY   K_PRIO_COOP(2)

#define MT_SLOT_TIME_US 9
#define MT_SIFS_TIME_US 10

#define MT_DEFAULT_CHANNEL 1

#define MT_SCAN_LAST_CHANNEL 13
/* Longer than the usual 102.4 ms between beacons */
#define MT_SCAN_DWELL        K_MSEC(120)
#define MT_SCAN_MAX_NETWORKS 32
/* Elements kept of each network for the supplicant */
#define MT_SCAN_IES_MAX      512

/* Elements the supplicant may add to an association request */
#define MT_ASSOC_EXTRA_IES_MAX 128

/* Data frames are sent at 11 Mbit/s */
#define MT_DATA_RATE_KBPS 11000
#define MT_MAX_POWER_DBM  20
/* Time for a queued handshake message to pass before its key takes effect */
#define MT_LINK_KEY_SETTLE K_MSEC(50)

/* Station entry of the access point */
#define MT_STA_AP 0

#define MT_LINK_ATTEMPTS           3
#define MT_LINK_REPLY_TIMEOUT      K_MSEC(300)
#define MT_LINK_CHECK_PERIOD       K_SECONDS(1)
#define MT_LINK_BEACON_TIMEOUT_MS  5000
#define MT_STATE_TIMEOUT_US     500000

/* Access point */
#define MT_AP_DEFAULT_CHANNEL    6
/* In units of 1024 us */
#define MT_AP_BEACON_INTERVAL    100
/* The beacon is written 5 ms before its time */
#define MT_AP_PRE_TBTT           (5000 / 64)
#define MT_AP_BEACON_TX_DESCS    4
#define MT_AP_BEACON_BUF_SIZE    512
/* Frames to all stations follow the beacon that announces them */
#define MT_AP_GROUP_DELAY        K_MSEC(8)
/* First station entry of the stations of the access point */
#define MT_AP_STA_FIRST          1
/* Frames kept for a sleeping station, and for all stations while one sleeps */
#define MT_AP_QUEUE_MAX          8
/* Beacons between two checks of the stations */
#define MT_AP_CHECK_BEACONS      64
#define MT_AP_JOIN_TIMEOUT_MS    10000
#define MT_AP_IDLE_TIMEOUT_MS    300000

/* Pages of 128 bytes that each transmit queue may hold */
#define MT_PAGES_FRAME  32
#define MT_PAGES_BEACON 120
#define MT_PAGES_MCAST  56

#endif /* ZEPHYR_DRIVERS_WIFI_WIFI_MT7628_H_ */
