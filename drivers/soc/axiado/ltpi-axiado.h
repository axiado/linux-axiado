/* SPDX-License-Identifier: GPL-2.0-or-later */

/*
 * Copyright (c) 2021-25 Axiado Corporation (or its affiliates)
 */

#ifndef _LTPI_AXIADO_H_
#define _LTPI_AXIADO_H_

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/device.h>
#include <linux/gpio/driver.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>

/* ax3000 ltpi register offset */
#define REG_LTPI_NL_DI_ADRS_OFFSET 0x0BC /* Input data register */
#define REG_LTPI_NL_DO_ADRS_OFFSET 0x07C /* Output data register */
#define REG_LTPI_NL_MASK_ADRS_OFFSET 0x108 /* Interrupt mask register */
#define REG_LTPI_LL_DI_ADRS_OFFSET 0x100 /* Input data register */
#define REG_LTPI_LL_DO_ADRS_OFFSET 0x0FC /* Output data register */
#define REG_LTPI_LL_MASK_ADRS_OFFSET 0x148 /* Interrupt mask register */
#define REG_LTPI_STATUS_ADRS_OFFSET 0x104 /* Interrupt status register */
#define REG_LTPI_SERDES_ADRS_OFFSET   0x078 /* Serdes register0 */
#define REG_LTPI_CONTROL_ADRS_OFFSET   0x060 /* Control register0 */
#define LTPI_CONTROL_EN BIT(0)

#define REG_LTPI_LOCAL_CAPA_LOW_OFFSET 0x014 /* Advertising local capabilities*/
#define REG_LTPI_LOCAL_CAPA_HIGH_OFFSET 0x018 /* Advertising local capabilities*/
#define REG_LTPI_REMOTE_CAPA_LOW_OFFSET    0x01C /* Advertising remote capabilities*/
#define REG_LTPI_REMOTE_CAPA_HIGH_OFFSET 0x020 /* Advertising remote capabilities*/
#define REG_LTPI_DETECT_LOCAL_CAPA_OFFSET 0x004 /* Detect Capabilities Local SCM */
#define REG_LTPI_DETECT_REMOTE_CAPA_OFFSET  0x008 /* Detect Capabilities Remote (HPM) */
#define REG_LTPI_LINK_TIMEOUT_OFFSET 0x040 /* Link Configure/Accept Timeout Error Counter */
/* Configuration Local capabilities Low and High */
#define REG_LTPI_CONFIGURED_LOCAL_CAPA_LOW_OFFSET 0x024
#define REG_LTPI_CONFIGURED_LOCAL_CAPA_HIGH_OFFSET 0x028
#define REG_LTPI_CONTROL_STATUS_REG1_OFFSET 0x064
#define REG_LTPI_PLATFORM_ID_REMOTE_OFFSET 0x010

#define LTPI_SERDES_RX_PLL_LOCKED BIT(14)

#define LTPI_RESET BIT(0)

#define REG_LTPI_LINK_STATUS_OFFSET 0x000 /* LTPI Link status */
/* LTPI Detect Remote Capabilities Register Bitfields */
#define LTPI_DETECT_REMOTE_RSVD_MASK    GENMASK(31, 24)
/* Initial value of the reserved field of the remote detect capabilities */
#define LTPI_REMOTE_RSVD_INIT_VAL       0xF8
#define LTPI_SPEED_VAL                0x2
#define LTPI_REMOTE_STATE_VAL         0x9
#define LTPI_DEFAULT_SPEED             0x3
#define LTPI_DEFAULT_REMOTE_STATE      0xE
#define LTPI_DEFAULT_LOCAL_STATE       0xF

/* Initial link speed and remote state, set while initializing the TX PHY */
#define LTPI_LINK_SPEED_INIT          0x2
#define LTPI_REMOTE_STATE_INIT        0x1
/* LTPI SerDes Register 0 Bitfields */
#define LTPI_SERDES_RX_DATA_REVERSE      BIT(16)
#define LTPI_SERDES_RX_WORD_ALIGN_EN     BIT(15)
/* LTPI SerDes Register 0 Bitfields */
#define LTPI_SERDES_TX_PLL_LOCKED    BIT(0)

/* LTPI all supported speeds */
#define LTPI_SPEED_25MHZ   BIT(0)
#define LTPI_SPEED_50MHZ   BIT(1)
#define LTPI_SPEED_75MHZ   BIT(2)
#define LTPI_SPEED_100MHZ  BIT(3)
#define LTPI_SPEED_150MHZ  BIT(4)
#define LTPI_SPEED_200MHZ  BIT(5)
#define LTPI_ALL_SUPPORTED_SPEEDS \
	(LTPI_SPEED_25MHZ  | \
	LTPI_SPEED_50MHZ  | \
	LTPI_SPEED_75MHZ  | \
	LTPI_SPEED_100MHZ | \
	LTPI_SPEED_150MHZ | \
	LTPI_SPEED_200MHZ)

#define LTPI_LOCAL_STATE_SHIFT 16 /* TCU side */
#define LTPI_REMOTE_STATE_SHIFT 12 /* HPM side */

#define LTPI_PINS_PER_BANK 32

#define LTPI_BANK(a) ((a) / LTPI_PINS_PER_BANK)
#define LTPI_POS(a) ((a) % LTPI_PINS_PER_BANK)
#define LTPI_BIT_ID(pos, bank) ((pos) + LTPI_PINS_PER_BANK * (bank))

#define LTPI_NL_MAX_GPIOS 128
#define LTPI_LL_MAX_GPIOS 32
#define LTPI_MAX_BANKS 4

/* LTPI Bus state on Local and Remote side */
#define LTPI_STATE_DETECT 0x0
#define LTPI_STATE_SPEED 0x1
#define LTPI_STATE_ADVERTISE 0x2
#define LTPI_STATE_CONFIGURATION 0x3
#define LTPI_STATE_OPERATIONAL 0x4

#define LTPI_CAP_GPIO_BIT BIT(0) /* LTPI cap GPIO bit */
#define LTPI_CAP_I2C_BIT BIT(1) /* LTPI cap I2C bit */
#define LTPI_CAP_UART_BIT BIT(2) /* LTPI cap UART bit */
#define LTPI_CAP_DATA_BIT BIT(3) /* LTPI cap DATA bit */
#define LTPI_CAP_OEM_BIT BIT(4) /* LTPI cap OEM bit */
#define LTPI_CAP_I2C_CH0_BIT BIT(24) /* LTPI I2C Ch_0 bit */
#define LTPI_CAP_I2C_CH1_BIT BIT(25) /* LTPI I2C Ch_1 bit */
#define LTPI_CAP_I2C_CH2_BIT BIT(26) /* LTPI I2C Ch_2 bit */
#define LTPI_CAP_I2C_CH3_BIT BIT(27) /* LTPI I2C Ch_3 bit */
#define LTPI_CAP_I2C_CH4_BIT BIT(28) /* LTPI I2C Ch_4 bit */
#define LTPI_CAP_I2C_CH5_BIT BIT(29) /* LTPI I2C Ch_5 bit */
#define LTPI_CAP_I2C_ECHO_BIT BIT(30) /* LTPI cap I2C echo bit */
#define LTPI_CAP_UART_FLOW_CONTROL_BIT BIT(12) /* LTPI UART flow control bit */
#define LTPI_CAP_UART0_EN_BIT BIT(13) /* LTPI UART0 EN bit */
#define LTPI_CAP_UART1_EN_BIT BIT(14) /* LTPI UART1 EN bit */

#define LTPI_LINK_FAST_RETRIES 200      /* polls at the fast interval before warning */
#define LTPI_LINK_RETRY_INTERVAL_MS 5000        /* also the poll interval once Operational */
#define LTPI_LINK_SLOW_INTERVAL_MS 30000
#define LTPI_LINK_STALL_POLLS 12        /* no progress for this many polls */

#define LTPI_NL_IRQ_BASE 0
#define LTPI_LL_IRQ_BASE 128

#define LTPI_TX_PHY_BASE 0x300
#define LTPI_RX_PHY_BASE 0x380
/* LTPI PHY Control Registers (Base offset relative to LTPI_RX_PHY_BASE) */
#define REG_LTPI_PHY_PULLUP_CTRL_OFFSET      0x0C
#define REG_LTPI_PHY_TERMINATION_CTRL_OFFSET 0x18

/* Bitmask definitions for PHY Control */
#define LTPI_PHY_PULLUP_DISABLE_MASK        GENMASK(23, 22)
#define LTPI_PHY_PULLUP_DISABLE             0x3
#define LTPI_PHY_TERMINATION_DISABLE_MASK   BIT(14)

/*
 * LTPI Link Status Register Bitfields (Address: Offset 0x000)
 */
#define LTPI_LINK_ALIGNED              BIT(0)
#define LTPI_LINK_LOST_ERR             BIT(1)
#define LTPI_FRAME_CRC_ERR             BIT(2)
#define LTPI_UNKNOWN_COMMA_ERR         BIT(3)
#define LTPI_SPEED_TIMEOUT_ERR         BIT(4)
#define LTPI_CONF_ACCEPT_TIMEOUT_ERR   BIT(5)
#define LTPI_RSVD_BIT_6                BIT(6)
#define LTPI_DDR_MODE                  BIT(7)

#define LTPI_LINK_SPEED_MASK           GENMASK(11, 8)
#define LTPI_REMOTE_STATE_MASK         GENMASK(15, 12)
#define LTPI_LOCAL_STATE_MASK          GENMASK(19, 16)
#define LTPI_VENDOR_SPECIFIC_MASK      GENMASK(31, 20)

/* Standard link status flags (0xFD) */
#define LTPI_STATUS_STD_FLAGS (LTPI_LINK_ALIGNED | LTPI_DDR_MODE | \
				LTPI_RSVD_BIT_6 | LTPI_CONF_ACCEPT_TIMEOUT_ERR | \
				LTPI_SPEED_TIMEOUT_ERR | LTPI_UNKNOWN_COMMA_ERR | \
				LTPI_FRAME_CRC_ERR)

/*
 * LTPI Advertise Capabilities Register Bitfields
 */
#define LTPI_ADV_GPIO_CHAN_EN          BIT(0)
#define LTPI_ADV_I2C_CHAN_EN           BIT(1)
#define LTPI_ADV_UART_CHAN_EN          BIT(2)
#define LTPI_ADV_DATA_CHAN_EN          BIT(3)
#define LTPI_ADV_OEM_CHAN_EN           BIT(4)
#define LTPI_ADV_NUM_NL_GPIOS_MASK     GENMASK(17, 8)
#define LTPI_ADV_I2C_ENABLE_MASK       GENMASK(29, 24)
#define LTPI_ADV_I2C_ECHO_SUPPORT      BIT(30)

#define LTPI_CONF_TIMEOUT_SET_VAL    0xFC78100C

/*
 * LTPI Local Capabilities Register Bitfields
 */
#define LTPI_MINOR_VERSION_MASK        GENMASK(3, 0)
#define LTPI_MAJOR_VERSION_MASK        GENMASK(7, 4)
#define LTPI_LINK_SPEED_CAP_MASK       GENMASK(19, 8)
#define LTPI_DUAL_DATA_RATE_CAP        BIT(23)
#define LTPI_CAP_RESERVED_MASK         GENMASK(31, 24)

/* LTPI Remote Platform ID Register Bitfields */
#define LTPI_REMOTE_PLATFORM_ID_MASK    GENMASK(15, 0)
#define LTPI_PLATFORM_RESERVED_MASK     GENMASK(31, 16)

/* The specific values from 0x04F98000 hex */
#define LTPI_PLATFORM_ID_VAL            0x8000
#define LTPI_PLATFORM_RSVD_VAL          0x04F9

#define LTPI_CAP_MAJOR            0x0
#define LTPI_CAP_MINOR            0x2
#define LTPI_SPEED_CAP_DEFAULT    0x7F
#define LTPI_ADV_CHAN_DEFAULT     (LTPI_ADV_I2C_CHAN_EN | LTPI_ADV_DATA_CHAN_EN)

#define LTPI_CAP_EXTRA_FLAGS      BIT(21)

#define LTPI_NUM_GPIOS_2               2
#define LTPI_NUM_GPIOS_0               0

struct ltpi_gpio {
	struct gpio_chip gc;
	u32 lines;
	int num_banks;
	u32 irq_bit_base;
	u32 *inputs_cache;
	u32 *outputs_cache;
	u32 *mask; /* 1 - Mask & 0 - Unmask */
	u32 *rising; /* 1 - report the rising edges of the line */
	u32 *falling; /* 1 - report the falling edges of the line */
};

struct ax3000_ltpi {
	struct mutex lock; /* Protects concurrent access to GPIO operations */
	raw_spinlock_t mask_lock; /* Protects the irq mask arrays and registers */
	struct irq_chip irq;
	struct irq_domain *irq_domain;
	u32 total_lines; /* max (nl lines + ll lines) */
	struct ltpi_gpio nl;
	struct ltpi_gpio ll;
	u32 cap_l;
	u32 cap_h;
	bool disable_internal_termination;
	bool disable_pull_up_resistor;
	struct delayed_work ltpi_link_work;
	void __iomem *membase; /* Register base */
	struct device *dev;
	int link_retry;
	unsigned int link_stall;
	bool link_up;
	bool caps_configured;
};

/**
 * ltpi_build_link_status - Build a link status register value
 * @speed: Link speed
 * @remote: Remote link state
 * @local: Local link state
 * @flags: Link status flags
 */
static inline u32 ltpi_build_link_status(u8 speed, u8 remote, u8 local, u32 flags)
{
	return FIELD_PREP(LTPI_VENDOR_SPECIFIC_MASK, 0x027) |
		FIELD_PREP(LTPI_LOCAL_STATE_MASK, local) |
		FIELD_PREP(LTPI_REMOTE_STATE_MASK, remote) |
		FIELD_PREP(LTPI_LINK_SPEED_MASK, speed) |
		flags;
}

/**
 * ltpi_build_adv_caps_low - Build the low advertise capabilities value
 * @num_gpios: Number of NL GPIOs to advertise
 * @chan_mask: Mask of the enabled channels (GPIO, I2C, UART, data, OEM)
 */
static inline u32 ltpi_build_adv_caps_low(u16 num_gpios, u8 chan_mask)
{
	return FIELD_PREP(LTPI_ADV_NUM_NL_GPIOS_MASK, num_gpios) | (chan_mask & 0x1F);
}

/**
 * ltpi_build_capabilities - Build the local capabilities value
 * @major: Major version
 * @minor: Minor version
 * @speed_cap: Link speed capability mask
 * @flags: Additional flags (e.g. DDR, PHY-specific bits)
 */
static inline u32 ltpi_build_capabilities(u8 major, u8 minor, u16 speed_cap, u32 flags)
{
	return FIELD_PREP(LTPI_MAJOR_VERSION_MASK, major) |
		FIELD_PREP(LTPI_MINOR_VERSION_MASK, minor) |
		FIELD_PREP(LTPI_LINK_SPEED_CAP_MASK, speed_cap) |
		flags;
}

/**
 * ltpi_encode_platform_id - Prepares the 32-bit platform ID value
 * @platform_id: The 16-bit ID to encode
 * @rsvd_val: The reserved configuration bits (often used for internal tuning)
 *
 * Returns the encoded 32-bit register value.
 */
static inline u32 ltpi_encode_platform_id(u16 platform_id, u16 rsvd_val)
{
	u32 reg_val = 0;

	/* Encode the platform ID into bits [15:0] */
	reg_val |= FIELD_PREP(LTPI_REMOTE_PLATFORM_ID_MASK, platform_id);

	/* Encode the high-order bits into the reserved block [31:16] */
	/* Note: Even if marked reserved, the PLL init requires 0x04F9 here */
	reg_val |= FIELD_PREP(LTPI_PLATFORM_RESERVED_MASK, rsvd_val);

	return reg_val;
}
#endif /* _LTPI_AXIADO_H_ */
