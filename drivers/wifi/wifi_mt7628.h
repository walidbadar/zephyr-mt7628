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
#define HIF_INT_RX_DONE(n)  BIT(n)
#define HIF_INT_RX_ALL      GENMASK(1, 0)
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

/* Second window, used for the per-station tables in the packet buffer */
#define TABLE_WINDOW_SELECT 0x2500
#define TABLE_WINDOW_TARGET 0xa5000000
#define TABLE_WINDOW_START  0x40000

/* Rate adaptation and aggregation */
#define AGG_RATE_CTRL      0x21210
#define AGG_RATE_UP_LIMIT  0x21214
#define AGG_RATE_DN_LIMIT  0x21218
#define AGG_FRAME_LIMIT(n) (0x21240 + (n) * 4)
#define AGG_WINDOW_SIZE(n) (0x21248 + (n) * 4)
#define AGG_RTS            0x21254
#define AGG_RTS_FRAMES     GENMASK(31, 25)
#define AGG_CTRL           0x21270
#define AGG_QUIRKS         0x212d8
#define AGG_BANDWIDTH      0x212ec
#define AGG_BANDWIDTH_MODE GENMASK(3, 2)
#define AGG_RETRY          0x212f4

/* MAC arbiter */
#define ARB_RX_CTRL      0x21470
#define ARB_RX_ENABLE    BIT(0)
#define ARB_CTRL         0x21480
#define ARB_CTRL_TX_HALT BIT(8)
#define ARB_CTRL_RX_HALT BIT(9)
#define ARB_TX_ENABLE    0x21500
#define ARB_TX_DISABLE   0x21510
#define ARB_TX_DATA      0xf3def

/* MAC transmit */
#define TMAC_CTRL            0x21600
#define TMAC_CTRL_TX_STREAMS GENMASK(17, 16)
#define TMAC_CTRL_SETUP      (BIT(26) | BIT(23) | BIT(1) | BIT(0))
#define TMAC_TX_REQ          0x2169c
#define TMAC_TX_REQ_CCA      GENMASK(31, 30)
#define TMAC_PROTECT         0x216b4
#define TMAC_PROTECT_SPE     BIT(23)
#define TMAC_TIMEOUT_CCK   0x21690
#define TMAC_TIMEOUT_OFDM  0x21694
#define TMAC_TIMEOUT(plcp, cca) (((cca) << 16) | (plcp))
#define TMAC_RX_REQ_DELAY  0x216a0
#define TMAC_IFS           0x216a4
#define TMAC_IFS_VALUE(eifs, rifs, sifs, slot)                                                     \
	((eifs) | ((rifs) << 10) | ((sifs) << 16) | ((slot) << 24))

/* MAC receive */
#define RMAC_FILTER           0x21800
#define RMAC_DROP_STBC_MULTI  BIT(0)
#define RMAC_DROP_BAD_FCS     BIT(1)
#define RMAC_DROP_PROBE_REQ   BIT(4)
#define RMAC_DROP_MCAST       BIT(5)
#define RMAC_DROP_BCAST       BIT(6)
#define RMAC_DROP_MCAST_MISS  BIT(7)
#define RMAC_DROP_A3_ADDR     BIT(8)
#define RMAC_DROP_A3_BSSID    BIT(9)
#define RMAC_DROP_A2_BSSID    BIT(10)
#define RMAC_DROP_BEACON      BIT(11)
#define RMAC_DROP_REPORT      BIT(12)
#define RMAC_DROP_CTL_OTHER   BIT(13)
#define RMAC_DROP_CTS         BIT(14)
#define RMAC_DROP_RTS         BIT(15)
#define RMAC_DROP_DUPLICATE   BIT(16)
#define RMAC_DROP_OTHER_BSS   BIT(17)
#define RMAC_DROP_OTHER_TIM   BIT(19)
#define RMAC_DROP_NDPA        BIT(20)
#define RMAC_DROP_CTL_UNKNOWN BIT(21)
#define RMAC_OWN_ADDR_LO(n)   (0x21824 + (n) * 8)
#define RMAC_OWN_ADDR_HI(n)   (0x21828 + (n) * 8)
#define RMAC_OWN_ADDR_VALID   BIT(16)
#define RMAC_CTRL             0x21878
#define RMAC_CTRL_BSS_MASK    GENMASK(25, 24)
#define RMAC_CTRL_LONG_LEN    BIT(30)
#define RMAC_STREAMS          0x21880
#define RMAC_STREAMS_SMPS     GENMASK(21, 20)
#define RMAC_STREAMS_RX       GENMASK(24, 22)
#define RMAC_CHANNEL          0x21890
#define RMAC_LEN_LIMIT        0x21898
#define RMAC_LEN_LIMIT_MASK   GENMASK(23, 0)
#define RMAC_LEN_LIMIT_VALUE  0x19000
#define RMAC_FILTER_EXT       0x218a4
#define RMAC_TIMING_MEAS      0x218e0
#define RMAC_TIMING_MEAS_EN   BIT(31)

/* Routing of received frames between the host and the MCU */
#define RXDMA_CTRL            0x21c00
#define RXDMA_CTRL_MAX_LEN    GENMASK(15, 0)
#define RXDMA_CTRL_DROP_VEC   BIT(17)
#define RXDMA_MCU_INFO        0x21c04
#define RXDMA_MCU_INFO_GROUPS GENMASK(13, 11)
#define RXDMA_FRAME_DEST      0x21c70
#define RXDMA_FRAME_DEST_HOST 0xc0000000
#define RXDMA_VEC_DEST        0x21c7c
#define TXDMA_STATUS_MCU      0x21c80
#define TXDMA_STATUS_HOST     0x21c84
#define RXDMA_TIMING_DEST     0x21c88

#define SEC_CTRL 0x21a04

/* Station table: update strobe, global controls and the entries */
#define STA_UPDATE            0x23000
#define STA_UPDATE_INDEX      GENMASK(7, 0)
#define STA_UPDATE_TX_INFO    BIT(11)
#define STA_UPDATE_ADM_CLEAR  BIT(12)
#define STA_UPDATE_TX_CLEAR   BIT(14)
#define STA_UPDATE_RX_CLEAR   BIT(15)
#define STA_UPDATE_BUSY       BIT(16)
#define STA_RX_MOVE           0x23008
#define STA_RX_MOVE_MODE      BIT(23)
#define STA_ENTRY(n)          (0x28000 + (n) * 32)
#define STA_PSM_UNLOCK        0x2a300
#define STA_PSM_UNLOCK_EN     BIT(31)
#define STA_COUNT             128
#define STA_BROADCAST         (STA_COUNT - 1)

/* Word 0 to 4 of a station entry */
#define STA_W0_ADDR_HI    GENMASK(15, 0)
#define STA_W0_MATCH_A1   BIT(22)
#define STA_W0_VALID      BIT(28)
#define STA_W0_MATCH_A2   BIT(29)
#define STA_W2_ADMISSION  BIT(30)
#define STA_W3_TX_PAGE    GENMASK(10, 0)
#define STA_W3_TX_SLOT    GENMASK(15, 11)
#define STA_W3_STAT_PAGE  GENMASK(26, 16)
#define STA_W3_KEEP_PSM   (BIT(29) | BIT(28))
#define STA_W4_KEY_PAGE   GENMASK(10, 0)
#define STA_W4_KEY_SLOT   GENMASK(16, 11)
#define STA_W4_STAT_SLOT  GENMASK(22, 17)

/*
 * Each station also has transmit, key and statistics records in the packet
 * buffer. Its pages are 128 bytes; the three tables follow each other.
 */
#define STA_TX_INFO_SIZE 64
#define STA_KEY_SIZE     64
#define STA_STAT_SIZE    32
#define STA_PAGE_SIZE    128
#define STA_TX_INFO(n)   (TABLE_WINDOW_START + (n) * STA_TX_INFO_SIZE)
#define STA_KEY(n)       (STA_TX_INFO(STA_COUNT) + (n) * STA_KEY_SIZE)
#define STA_STAT(n)      (STA_KEY(STA_COUNT) + (n) * STA_STAT_SIZE)

/* Beacon timing */
#define LPON_BSS_MODE        0x24020
#define LPON_BSS_MODE_MASK   GENMASK(31, 29)
#define LPON_SUB_BEACON      0x240a0
#define LPON_SUB_BEACON_TIME GENMASK(19, 0)

/* Registers behind the window */
#define TX_STATUS_TEMPLATE    0x800c0040
#define RXFIFO_INFO           0x800c0068
#define RXFIFO_INFO_GROUPS    GENMASK(2, 0)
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
#define RX_TYPE_FRAME 2
#define RX_TYPE_EVENT 7
#define RX_EVENT_SEQ  5
#define RX_EVENT_SIZE 12
/* The reply to an extended command adds the command and a status word */
#define RX_EVENT_STATUS      16
#define RX_EVENT_RESULT_SIZE 20

/*
 * A received frame follows four status words and the optional groups the
 * first word announces, plus two bytes when its header was padded.
 */
#define RX_FRAME_LEN        GENMASK(15, 0)
#define RX_FRAME_GROUP_KEY  BIT(25)
#define RX_FRAME_GROUP_TIME BIT(26)
#define RX_FRAME_GROUP_PHY  BIT(27)
#define RX_FRAME_GROUP_ADDR BIT(28)
#define RX_FRAME_PADDED     BIT(22)
#define RX_FRAME_CHANNEL    GENMASK(15, 9)
#define RX_FRAME_BAD_FCS    BIT(17)
#define RX_FRAME_TOO_LONG   BIT(24)
#define RX_STATUS_SIZE      16
#define RX_GROUP_KEY_SIZE   16
#define RX_GROUP_TIME_SIZE  8
#define RX_GROUP_PHY_SIZE   24
#define RX_GROUP_ADDR_SIZE  16

/* 802.11 management frame */
#define DOT11_FC_TYPE_SUBTYPE GENMASK(7, 2)
#define DOT11_FC_BEACON       0x20
#define DOT11_ADDR3           16
#define DOT11_BEACON_IES      36
#define DOT11_IE_SSID         0
#define DOT11_SSID_MAX        32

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
#define EXT_CMD_CHANNEL    0x08
#define EXT_CMD_TX_POWER   0x11
#define EXT_CMD_CAL_DATA   0x21

/* Channel request */
#define CHAN_REQ_SIZE       36
#define CHAN_REQ_PRIMARY    0
#define CHAN_REQ_CENTER     1
#define CHAN_REQ_TX_STREAMS 3
#define CHAN_REQ_RX_STREAMS 4
#define CHAN_REQ_POWER      12
#define CHAN_REQ_POWER_LEN  21

/* Transmit power request: mostly calibration bytes */
#define POWER_REQ_SIZE 44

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
#define CAL_ANTENNAS    0x034
#define CAL_TARGET_PWR  0x058
#define CAL_RATE_PWR    0x0a0
#define CAL_RATE_PWR_LEN 14
#define CAL_PWR_VALID   BIT(7)
#define CAL_PWR_POSITIVE BIT(6)
#define CAL_TARGET_NEGATIVE BIT(6)
#define CAL_PWR_VALUE   GENMASK(5, 0)
#define CAL_MSG_ENTRIES 255

#define MCU_TX_DESCS  32
#define MCU_RX_DESCS  16
#define DATA_RX_DESCS 32
#define RX_BUF_SIZE   2048

#define MCU_DRAIN_TIMEOUT_US 1000000
#define MCU_REPLY_TIMEOUT    K_SECONDS(3)

#define RX_STACK_SIZE 2048
#define RX_PRIORITY   K_PRIO_COOP(2)

#define SLOT_TIME_US 9
#define SIFS_TIME_US 10

#define DEFAULT_CHANNEL 1
#define STATE_TIMEOUT_US     500000

/* Pages of 128 bytes that each transmit queue may hold */
#define PAGES_FRAME  32
#define PAGES_BEACON 120
#define PAGES_MCAST  56

#endif /* ZEPHYR_DRIVERS_WIFI_WIFI_MT7628_H_ */
