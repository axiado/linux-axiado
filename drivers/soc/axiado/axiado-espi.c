// SPDX-License-Identifier: GPL-2.0-only
/*
 * Axiado eSPI controller driver
 *
 * Copyright (c) 2025-2026 Axiado Corporation
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/miscdevice.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define DRIVER_NAME	"axiado-espi"

#define ESPI_FIFO_FLUSH_POLL_US			20
#define ESPI_FIFO_FLUSH_TIMEOUT_US		(100 * USEC_PER_MSEC)
#define ESPI_VW_TX_TIMEOUT_US			100

/* eSPI core registers */
#define ESPI_CORE_CONFIG			0x00
#define   ESPI_CORE_ENABLE			BIT(0)
#define   ESPI_ALERT_ENABLE			BIT(1)

#define ESPI_CH1_CAP_CONFIG			0x10
/* READY/ENABLE bits share the CH0 layout across all channel cap registers */
#define   ESPI_CHAN_READY			BIT(1)
#define   ESPI_CHAN_ENABLE			BIT(0)

#define ESPI_TX_CHN_AVAIL_REQ			0x2C
#define   ESPI_VW_TX_AVAIL_REQ			BIT(8)

#define ESPI_ERROR_STATUS			0x34
#define   ESPI_ERR_INVALID_CMD			BIT(0)
#define   ESPI_ERR_INVALID_CTYPE		BIT(1)
#define   ESPI_ERR_INVALID_CRC			BIT(2)
#define   ESPI_ERR_UNEXPEC_CS_DEASSERT		BIT(3)
#define   ESPI_ERR_PUT_WOUT_FREE		BIT(4)
#define   ESPI_ERR_GET_WOUT_AVAIL		BIT(5)
#define   ESPI_ERR_MAL_PERI_CHANNEL		BIT(6)
#define   ESPI_ERR_MAL_VW_CHANNEL		BIT(7)
#define   ESPI_ERR_MAL_OOB_CHANNEL		BIT(8)
#define   ESPI_ERR_MAL_FLASH_CHANNEL		BIT(9)
#define   ESPI_ERR_PAGE_ERR			BIT(10)
#define   ESPI_ERR_ALL				(ESPI_ERR_INVALID_CMD		| \
						 ESPI_ERR_INVALID_CTYPE		| \
						 ESPI_ERR_INVALID_CRC		| \
						 ESPI_ERR_UNEXPEC_CS_DEASSERT	| \
						 ESPI_ERR_PUT_WOUT_FREE		| \
						 ESPI_ERR_GET_WOUT_AVAIL	| \
						 ESPI_ERR_MAL_PERI_CHANNEL	| \
						 ESPI_ERR_MAL_VW_CHANNEL	| \
						 ESPI_ERR_MAL_OOB_CHANNEL	| \
						 ESPI_ERR_MAL_FLASH_CHANNEL	| \
						 ESPI_ERR_PAGE_ERR)

#define ESPI_FIFO_STATUS			0x38
#define   ESPI_FIFO_STS_VW_RX_EMPTY		BIT(24)
#define   ESPI_FIFO_STS_VW_TX_EMPTY		BIT(25)

#define ESPI_FIFO_FLUSH				0x3C
#define   ESPI_FIFO_PC_RX_FLUSH			BIT(0)
#define   ESPI_FIFO_NP_RX_FLUSH			BIT(1)
#define   ESPI_FIFO_PC_TX_FLUSH			BIT(2)
#define   ESPI_FIFO_NP_TX_FLUSH			BIT(3)
#define   ESPI_FIFO_OOB_RX_FLUSH		BIT(4)
#define   ESPI_FIFO_OOB_TX_FLUSH		BIT(5)
#define   ESPI_FIFO_FLASH_NP_RX_FLUSH		BIT(6)
#define   ESPI_FIFO_FLASH_C_RX_FLUSH		BIT(7)
#define   ESPI_FIFO_FLASH_NP_TX_FLUSH		BIT(8)
#define   ESPI_FIFO_FLASH_C_TX_FLUSH		BIT(9)
#define   ESPI_FIFO_DATA_FLUSH			BIT(10)
#define   ESPI_FIFO_VW_RX_FLUSH			BIT(11)
#define   ESPI_FIFO_VW_TX_FLUSH			BIT(12)
#define   ESPI_FIFO_ALL_FLUSH			(ESPI_FIFO_PC_RX_FLUSH		| \
						 ESPI_FIFO_NP_RX_FLUSH		| \
						 ESPI_FIFO_PC_TX_FLUSH		| \
						 ESPI_FIFO_NP_TX_FLUSH		| \
						 ESPI_FIFO_OOB_RX_FLUSH		| \
						 ESPI_FIFO_OOB_TX_FLUSH		| \
						 ESPI_FIFO_FLASH_NP_RX_FLUSH	| \
						 ESPI_FIFO_FLASH_C_RX_FLUSH	| \
						 ESPI_FIFO_FLASH_NP_TX_FLUSH	| \
						 ESPI_FIFO_FLASH_C_TX_FLUSH	| \
						 ESPI_FIFO_DATA_FLUSH		| \
						 ESPI_FIFO_VW_RX_FLUSH		| \
						 ESPI_FIFO_VW_TX_FLUSH)

#define ESPI_IRQ_ENABLE				0x40
#define ESPI_IRQ_STATUS				0x44
#define   ESPI_IRQ_ESPI				BIT(0)

#define ESPI_IRQ_ENABLE_ESPI			0x48
#define ESPI_IRQ_STATUS_ESPI			0x4C
#define   ESPI_IRQ_PUT_VW_DONE			BIT(8)
#define   ESPI_IRQ_GET_VW_DONE			BIT(9)
#define   ESPI_IRQ_ERROR_DETECT			BIT(16)
#define   ESPI_IRQ_RESET_TARGET_DONE		BIT(22)
#define   ESPI_IRQ_RESET_HOST_ASSERT		BIT(23)
#define   ESPI_IRQ_RESET_HOST_DEASSERT		BIT(24)
#define   ESPI_IRQ_SET_CONFIG_DONE		BIT(25)
#define   ESPI_IRQ_INBAND_RESET_DONE		BIT(26)
#define   ESPI_IRQ_VW_CHANNEL			(ESPI_IRQ_PUT_VW_DONE	| \
						 ESPI_IRQ_GET_VW_DONE)
#define   ESPI_IRQ_RESET			(ESPI_IRQ_RESET_TARGET_DONE	| \
						 ESPI_IRQ_RESET_HOST_ASSERT	| \
						 ESPI_IRQ_RESET_HOST_DEASSERT)
#define   ESPI_IRQ_CONFIG			(ESPI_IRQ_SET_CONFIG_DONE	| \
						 ESPI_IRQ_INBAND_RESET_DONE)

#define ESPI_VW_RX_DATA_FIFO			0x84
#define ESPI_VW_TX_DATA_FIFO			0x88

#define ESPI_DMA_CONFIG_CTRL			0xE0
#define   ESPI_DMA_CH0_RX_DMA_ENABLE		BIT(0)
#define   ESPI_DMA_CH3_RX_DMA_ENABLE		BIT(1)

#define ESPI_DMA_CONFIG_CTRL_2			0xE4
#define   ESPI_DMA_CH0_RX_MODE_DATA_ONLY	BIT(0)
#define   ESPI_DMA_CH3_RX_MODE_DATA_ONLY	BIT(1)
#define   ESPI_DMA_RX_MODE_DATA_ONLY		(ESPI_DMA_CH0_RX_MODE_DATA_ONLY	| \
						 ESPI_DMA_CH3_RX_MODE_DATA_ONLY)

#define ESPI_DATA_FIFO				0x20C

/* Virtual wire packets: Data[15:8] | Index[7:0] */
#define ESPI_VW_INDEX			GENMASK(7, 0)
#define ESPI_VW_DATA			GENMASK(15, 8)

/* Index 0x05: BOOT_LOAD_STATUS + BOOT_LOAD_DONE, valid and set */
#define ESPI_VW_BOOT_LOAD_DONE		0x9905

/* Index 0x03 data: wire levels in bits 3:0, valid flags in bits 7:4 */
#define ESPI_VW_SYSEV3_INDEX		0x03
#define ESPI_VW_PLTRST_VALID		BIT(5)
#define ESPI_VW_PLTRST_LEVEL		BIT(1)
#define ESPI_VW_OOB_RST_WARN_VALID	BIT(6)
#define ESPI_VW_OOB_RST_WARN_LEVEL	BIT(2)

/* Index 0x07: HOST_RST_WARN, valid bit 4, level bit 0 */
#define ESPI_VW_SYSEV7_INDEX		0x07
#define ESPI_VW_HOST_RST_WARN_VALID	BIT(4)
#define ESPI_VW_HOST_RST_WARN_LEVEL	BIT(0)

/* Index 0x06: HOST_RST_ACK, valid and set */
#define ESPI_VW_HOST_RST_ACK		0x8806

/* Index 0x04: OOB_RST_ACK, valid and set */
#define ESPI_VW_OOB_RST_ACK		0x1104

/* Entries in the virtual wire RX FIFO (databook VW_RX_FIFO_DEPTH) */
#define ESPI_VW_RX_FIFO_DEPTH			64

/* Last register in each block */
#define ESPI_CORE_REG_MAX			ESPI_DATA_FIFO
#define ESPI_PERIF_REG_MAX			0x0E0	/* LOG CMD FIFO */
#define ESPI_CSR_REG_MAX			0x1D4	/* debug_drive_data */

/* CSR registers */
#define ESPI_CSR_ISR				0x168	/* Status register */
#define ESPI_CSR_ISR_MASK			0x16C	/* Mask register */

/* ESPI_CSR_ISR and ESPI_CSR_ISR_MASK bits: child device interrupts */
#define   ESPI_CSR_ISR_KCS0			0	/* KCS0 interrupt */
#define   ESPI_CSR_ISR_KCS1			1	/* KCS1 interrupt */
#define   ESPI_CSR_ISR_KCS2			2	/* KCS2 interrupt */
#define   ESPI_CSR_ISR_KCS3			3	/* KCS3 interrupt */
#define   ESPI_CSR_ISR_UART0_ESPI		4	/* UART0 eSPI side */
#define   ESPI_CSR_ISR_UART0_CPU		5	/* UART0 CPU side */
#define   ESPI_CSR_ISR_UART1_ESPI		6	/* UART1 eSPI side */
#define   ESPI_CSR_ISR_UART1_CPU		7	/* UART1 CPU side */
#define   ESPI_CSR_ISR_UART2_ESPI		8	/* UART2 eSPI side */
#define   ESPI_CSR_ISR_UART2_CPU		9	/* UART2 CPU side */
#define   ESPI_CSR_ISR_UART3_ESPI		10	/* UART3 eSPI side */
#define   ESPI_CSR_ISR_UART3_CPU		11	/* UART3 CPU side */
#define   ESPI_CSR_ISR_PC_FIFO_NOT_EMPTY	13	/* PC FIFO not empty */
#define   ESPI_CSR_ISR_PC_FIFO_FULL		14	/* PC FIFO full */

/**
 * struct ax_espi - eSPI controller instance
 * @dev:          Device pointer
 * @core_regmap:  Regmap for eSPI core (Section A) registers.
 * @perif_regmap: Regmap for peripheral (Section B) registers; the child
 *                drivers get it by name.
 * @csr_regmap:   Regmap for CSR (Section C) registers, used by the IRQ chip;
 *                the child drivers get it by name.
 * @csr_irq_data: Regmap IRQ chip data for the child interrupts.
 * @core_irq:     eSPI core interrupt.
 * @csr_irq:      CSR interrupt, shared by the child devices.
 * @boot_load_done_sent: SLAVE_BOOT_LOAD_DONE already queued for this link.
 * @pltrstn_miscdev: /dev/espi-pltrstn, PLTRST_N monitoring interface.
 * @pltrstn_lock: Protects @pltrstn and @pltrstn_seq.
 * @pltrstn_waitq: Readers waiting for a PLTRST_N change.
 * @pltrstn:      Last observed PLTRST_N level as ASCII ('U' unknown,
 *                '0' asserted, '1' deasserted).
 * @pltrstn_seq:  Counts PLTRST_N changes; each reader keeps the last one
 *                it saw.
 */
struct ax_espi {
	struct device			*dev;
	struct regmap			*core_regmap;
	struct regmap			*perif_regmap;
	struct regmap			*csr_regmap;
	struct regmap_irq_chip_data	*csr_irq_data;
	int				core_irq;
	int				csr_irq;
	bool				boot_load_done_sent;
	struct miscdevice		pltrstn_miscdev;
	/* protects pltrstn, pltrstn_seq */
	spinlock_t			pltrstn_lock;
	wait_queue_head_t		pltrstn_waitq;
	char				pltrstn;
	u32				pltrstn_seq;
};

/* Child device interrupts in ESPI_CSR_ISR */
static const struct regmap_irq ax_espi_csr_irqs[] = {
	REGMAP_IRQ_REG(ESPI_CSR_ISR_KCS0,		0, BIT(ESPI_CSR_ISR_KCS0)),
	REGMAP_IRQ_REG(ESPI_CSR_ISR_KCS1,		0, BIT(ESPI_CSR_ISR_KCS1)),
	REGMAP_IRQ_REG(ESPI_CSR_ISR_KCS2,		0, BIT(ESPI_CSR_ISR_KCS2)),
	REGMAP_IRQ_REG(ESPI_CSR_ISR_KCS3,		0, BIT(ESPI_CSR_ISR_KCS3)),
	REGMAP_IRQ_REG(ESPI_CSR_ISR_UART0_ESPI,		0, BIT(ESPI_CSR_ISR_UART0_ESPI)),
	REGMAP_IRQ_REG(ESPI_CSR_ISR_UART0_CPU,		0, BIT(ESPI_CSR_ISR_UART0_CPU)),
	REGMAP_IRQ_REG(ESPI_CSR_ISR_UART1_ESPI,		0, BIT(ESPI_CSR_ISR_UART1_ESPI)),
	REGMAP_IRQ_REG(ESPI_CSR_ISR_UART1_CPU,		0, BIT(ESPI_CSR_ISR_UART1_CPU)),
	REGMAP_IRQ_REG(ESPI_CSR_ISR_UART2_ESPI,		0, BIT(ESPI_CSR_ISR_UART2_ESPI)),
	REGMAP_IRQ_REG(ESPI_CSR_ISR_UART2_CPU,		0, BIT(ESPI_CSR_ISR_UART2_CPU)),
	REGMAP_IRQ_REG(ESPI_CSR_ISR_UART3_ESPI,		0, BIT(ESPI_CSR_ISR_UART3_ESPI)),
	REGMAP_IRQ_REG(ESPI_CSR_ISR_UART3_CPU,		0, BIT(ESPI_CSR_ISR_UART3_CPU)),
	REGMAP_IRQ_REG(ESPI_CSR_ISR_PC_FIFO_NOT_EMPTY,	0, BIT(ESPI_CSR_ISR_PC_FIFO_NOT_EMPTY)),
	REGMAP_IRQ_REG(ESPI_CSR_ISR_PC_FIFO_FULL,	0, BIT(ESPI_CSR_ISR_PC_FIFO_FULL)),
};

/* Core register regmap configuration (Section A) */
static const struct regmap_config ax_espi_core_regmap_config = {
	.name		= "core",
	.reg_bits	= 32,
	.val_bits	= 32,
	.reg_stride	= 4,
	.max_register	= ESPI_CORE_REG_MAX,
};

/* Peripheral regmap configuration for Section B */
static const struct regmap_config ax_espi_perif_regmap_config = {
	.name		= "perif",
	.reg_bits	= 32,
	.val_bits	= 32,
	.reg_stride	= 4,
	.max_register	= ESPI_PERIF_REG_MAX,
};

/* CSR regmap configuration for Section C */
static const struct regmap_config ax_espi_csr_regmap_config = {
	.name		= "csr",
	.reg_bits	= 32,
	.val_bits	= 32,
	.reg_stride	= 4,
	.max_register	= ESPI_CSR_REG_MAX,
};

/* Regmap IRQ chip on the CSR interrupt status and mask registers */
static const struct regmap_irq_chip ax_espi_csr_irq_chip = {
	.name		= "espi-csr",
	.irqs		= ax_espi_csr_irqs,
	.num_irqs	= ARRAY_SIZE(ax_espi_csr_irqs),
	.num_regs	= 1,
	.status_base	= ESPI_CSR_ISR,
	.mask_base	= ESPI_CSR_ISR_MASK,
};

/* Map the core, perif and csr blocks and create a regmap for each */
static int ax_espi_init_regmaps(struct ax_espi *espi)
{
	struct platform_device *pdev = to_platform_device(espi->dev);
	struct device *dev = espi->dev;
	void __iomem *base;

	base = devm_platform_ioremap_resource_byname(pdev, "core");
	if (IS_ERR(base))
		return dev_err_probe(dev, PTR_ERR(base),
				     "Failed to map eSPI core registers\n");

	espi->core_regmap = devm_regmap_init_mmio(dev, base,
						  &ax_espi_core_regmap_config);
	if (IS_ERR(espi->core_regmap))
		return dev_err_probe(dev, PTR_ERR(espi->core_regmap),
				     "Failed to create core regmap\n");

	base = devm_platform_ioremap_resource_byname(pdev, "perif");
	if (IS_ERR(base))
		return dev_err_probe(dev, PTR_ERR(base),
				     "Failed to map peripheral registers\n");

	espi->perif_regmap = devm_regmap_init_mmio(dev, base,
						   &ax_espi_perif_regmap_config);
	if (IS_ERR(espi->perif_regmap))
		return dev_err_probe(dev, PTR_ERR(espi->perif_regmap),
				     "Failed to create peripheral regmap\n");

	base = devm_platform_ioremap_resource_byname(pdev, "csr");
	if (IS_ERR(base))
		return dev_err_probe(dev, PTR_ERR(base),
				     "Failed to map CSR registers\n");

	espi->csr_regmap = devm_regmap_init_mmio(dev, base,
						 &ax_espi_csr_regmap_config);
	if (IS_ERR(espi->csr_regmap))
		return dev_err_probe(dev, PTR_ERR(espi->csr_regmap),
				     "Failed to create CSR regmap\n");

	return 0;
}

/* Read a core register; returns 0 if the read fails */
static u32 ax_espi_core_read(struct ax_espi *espi, u32 offset)
{
	u32 val;
	int ret;

	ret = regmap_read(espi->core_regmap, offset, &val);
	if (ret) {
		dev_err(espi->dev, "Failed to read register 0x%x: %d\n",
			offset, ret);
		return 0;
	}

	return val;
}

/* Write a core register; a failure is only logged */
static void ax_espi_core_write(struct ax_espi *espi, u32 offset, u32 val)
{
	int ret;

	ret = regmap_write(espi->core_regmap, offset, val);
	if (ret)
		dev_err(espi->dev, "Failed to write register 0x%x: %d\n",
			offset, ret);
}

static int ax_espi_flush_fifos(struct ax_espi *espi)
{
	u32 val;
	int ret;

	ax_espi_core_write(espi, ESPI_FIFO_FLUSH, ESPI_FIFO_ALL_FLUSH);
	ret = regmap_read_poll_timeout(espi->core_regmap, ESPI_FIFO_FLUSH, val,
				       !(val & ESPI_FIFO_ALL_FLUSH),
				       ESPI_FIFO_FLUSH_POLL_US,
				       ESPI_FIFO_FLUSH_TIMEOUT_US);
	if (ret)
		dev_err(espi->dev, "Timeout waiting for FIFO flush\n");

	return ret;
}

static int ax_espi_hw_init(struct ax_espi *espi)
{
	int ret;

	ax_espi_core_write(espi, ESPI_CORE_CONFIG, ESPI_CORE_ENABLE | ESPI_ALERT_ENABLE);
	ax_espi_core_write(espi, ESPI_DMA_CONFIG_CTRL,
			   ESPI_DMA_CH0_RX_DMA_ENABLE | ESPI_DMA_CH3_RX_DMA_ENABLE);
	/* Set DMA mode to Data-Only for both channels */
	ax_espi_core_write(espi, ESPI_DMA_CONFIG_CTRL_2, ESPI_DMA_RX_MODE_DATA_ONLY);

	ret = ax_espi_flush_fifos(espi);
	if (ret)
		return ret;

	/* Enable top-level eSPI interrupt only */
	ax_espi_core_write(espi, ESPI_IRQ_ENABLE, ESPI_IRQ_ESPI);
	/* Only events we act on; IO-cycle IRQs fire on every host access */
	ax_espi_core_write(espi, ESPI_IRQ_ENABLE_ESPI,
			   ESPI_IRQ_PUT_VW_DONE | ESPI_IRQ_GET_VW_DONE |
			   ESPI_IRQ_CONFIG | ESPI_IRQ_RESET |
			   ESPI_IRQ_ERROR_DETECT);

	return 0;
}

static void ax_espi_hw_deinit(void *data)
{
	struct ax_espi *espi = data;

	disable_irq(espi->core_irq);
	ax_espi_core_write(espi, ESPI_IRQ_ENABLE, 0);
	ax_espi_core_write(espi, ESPI_IRQ_ENABLE_ESPI, 0);
	ax_espi_flush_fifos(espi);
	ax_espi_core_write(espi, ESPI_CORE_CONFIG, 0);
}

/* One IRQ chip on the CSR status/mask registers; each child gets its own IRQ */
static int ax_espi_csr_irq_init(struct ax_espi *espi)
{
	struct platform_device *pdev = to_platform_device(espi->dev);
	struct device *dev = espi->dev;
	int ret;

	espi->csr_irq = platform_get_irq_byname(pdev, "csr");
	if (espi->csr_irq < 0)
		return dev_err_probe(dev, espi->csr_irq,
				     "Failed to get CSR IRQ\n");

	/* irq_base 0: Linux picks the child IRQ numbers */
	ret = devm_regmap_add_irq_chip(dev, espi->csr_regmap, espi->csr_irq,
				       IRQF_ONESHOT, 0,
				       &ax_espi_csr_irq_chip, &espi->csr_irq_data);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to add regmap IRQ chip\n");

	return 0;
}

static void ax_espi_error_isr(struct ax_espi *espi)
{
	u32 err_sts;

	err_sts = ax_espi_core_read(espi, ESPI_ERROR_STATUS);
	if (!err_sts)
		return;

	dev_err_ratelimited(espi->dev, "eSPI error 0x%08x\n", err_sts);

	/* Write 0 to clear (databook 8.3.7) */
	ax_espi_core_write(espi, ESPI_ERROR_STATUS, ESPI_ERR_ALL & ~err_sts);
}

/*
 * /dev/espi-pltrstn: one ASCII char per PLTRST# change: '0' asserted,
 * '1' released, 'U' not yet known. Each reader gets every change; the first
 * read returns the current level.
 */
struct ax_espi_pltrstn_reader {
	struct ax_espi	*espi;
	u32		seen;
};

static void ax_espi_pltrstn_update(struct ax_espi *espi, bool high)
{
	char state = high ? '1' : '0';
	unsigned long flags;
	bool changed;

	spin_lock_irqsave(&espi->pltrstn_lock, flags);
	changed = espi->pltrstn != state;
	if (changed) {
		espi->pltrstn = state;
		espi->pltrstn_seq++;
	}
	spin_unlock_irqrestore(&espi->pltrstn_lock, flags);

	if (!changed)
		return;

	wake_up_interruptible(&espi->pltrstn_waitq);

	dev_dbg(espi->dev, "PLTRST_N: %c\n", state);
}

static int ax_espi_pltrstn_open(struct inode *inode, struct file *filp)
{
	struct ax_espi *espi = container_of(filp->private_data, struct ax_espi,
					    pltrstn_miscdev);
	struct ax_espi_pltrstn_reader *reader;
	unsigned long flags;

	if ((filp->f_flags & O_ACCMODE) != O_RDONLY)
		return -EACCES;

	reader = kzalloc(sizeof(*reader), GFP_KERNEL);
	if (!reader)
		return -ENOMEM;

	reader->espi = espi;
	/* One behind, so the first read returns the current level */
	spin_lock_irqsave(&espi->pltrstn_lock, flags);
	reader->seen = espi->pltrstn_seq - 1;
	spin_unlock_irqrestore(&espi->pltrstn_lock, flags);

	filp->private_data = reader;

	return stream_open(inode, filp);
}

static int ax_espi_pltrstn_release(struct inode *inode, struct file *filp)
{
	kfree(filp->private_data);
	return 0;
}

static ssize_t ax_espi_pltrstn_read(struct file *filp, char __user *buf,
				    size_t count, loff_t *offset)
{
	struct ax_espi_pltrstn_reader *reader = filp->private_data;
	struct ax_espi *espi = reader->espi;
	unsigned long flags;
	char data;
	int ret;

	if (!count)
		return 0;

	spin_lock_irqsave(&espi->pltrstn_lock, flags);
	while (espi->pltrstn_seq == reader->seen) {
		spin_unlock_irqrestore(&espi->pltrstn_lock, flags);

		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;

		ret = wait_event_interruptible(espi->pltrstn_waitq,
					       READ_ONCE(espi->pltrstn_seq) !=
					       reader->seen);
		if (ret)
			return ret;

		spin_lock_irqsave(&espi->pltrstn_lock, flags);
	}
	data = espi->pltrstn;
	reader->seen = espi->pltrstn_seq;
	spin_unlock_irqrestore(&espi->pltrstn_lock, flags);

	if (put_user(data, buf))
		return -EFAULT;

	return sizeof(data);
}

static __poll_t ax_espi_pltrstn_poll(struct file *filp, poll_table *wait)
{
	struct ax_espi_pltrstn_reader *reader = filp->private_data;
	struct ax_espi *espi = reader->espi;
	__poll_t mask = 0;
	unsigned long flags;

	poll_wait(filp, &espi->pltrstn_waitq, wait);
	spin_lock_irqsave(&espi->pltrstn_lock, flags);
	if (espi->pltrstn_seq != reader->seen)
		mask |= EPOLLIN | EPOLLRDNORM;
	spin_unlock_irqrestore(&espi->pltrstn_lock, flags);
	return mask;
}

static const struct file_operations ax_espi_pltrstn_fops = {
	.owner		= THIS_MODULE,
	.open		= ax_espi_pltrstn_open,
	.release	= ax_espi_pltrstn_release,
	.read		= ax_espi_pltrstn_read,
	.poll		= ax_espi_pltrstn_poll,
};

static void ax_espi_pltrstn_deregister(void *data)
{
	misc_deregister(data);
}

static int ax_espi_pltrstn_register(struct ax_espi *espi)
{
	int ret;

	spin_lock_init(&espi->pltrstn_lock);
	init_waitqueue_head(&espi->pltrstn_waitq);

	/* 'U' until the host sends it: the BMC may start with the host up */
	espi->pltrstn = 'U';

	espi->pltrstn_miscdev.minor = MISC_DYNAMIC_MINOR;
	espi->pltrstn_miscdev.name = "espi-pltrstn";
	espi->pltrstn_miscdev.fops = &ax_espi_pltrstn_fops;
	espi->pltrstn_miscdev.parent = espi->dev;

	ret = misc_register(&espi->pltrstn_miscdev);
	if (ret)
		return ret;

	return devm_add_action_or_reset(espi->dev, ax_espi_pltrstn_deregister,
					&espi->pltrstn_miscdev);
}

static void ax_espi_reset_isr(struct ax_espi *espi, u32 status)
{
	if (status & ESPI_IRQ_RESET_HOST_ASSERT) {
		dev_info(espi->dev, "eSPI reset asserted by host\n");
		ax_espi_flush_fifos(espi);
		/* Re-arm boot-load-done for the next link bring-up */
		espi->boot_load_done_sent = false;
		/* eSPI reset returns the system-event wires to defaults */
		ax_espi_pltrstn_update(espi, false);
	}

	if (status & ESPI_IRQ_RESET_HOST_DEASSERT) {
		dev_info(espi->dev, "eSPI reset deasserted by host\n");
		ax_espi_hw_init(espi);
	}

	if (status & ESPI_IRQ_RESET_TARGET_DONE)
		dev_dbg(espi->dev, "eSPI target reset completed\n");
}

/* Wait for the packet to reach the TX FIFO before requesting the send */
static int ax_espi_vw_tx(struct ax_espi *espi, u16 packet)
{
	u32 sts;
	int ret;

	ax_espi_core_write(espi, ESPI_VW_TX_DATA_FIFO, packet);

	ret = regmap_read_poll_timeout(espi->core_regmap, ESPI_FIFO_STATUS, sts,
				       !(sts & ESPI_FIFO_STS_VW_TX_EMPTY), 0,
				       ESPI_VW_TX_TIMEOUT_US);
	if (ret)
		return ret;

	ax_espi_core_write(espi, ESPI_TX_CHN_AVAIL_REQ, ESPI_VW_TX_AVAIL_REQ);

	return 0;
}

static void ax_espi_vw_rx(struct ax_espi *espi)
{
	u32 fifo_sts, pkt;
	unsigned int count = 0;

	fifo_sts = ax_espi_core_read(espi, ESPI_FIFO_STATUS);
	while (!(fifo_sts & ESPI_FIFO_STS_VW_RX_EMPTY) &&
	       count++ < ESPI_VW_RX_FIFO_DEPTH) {
		u8 vw_index, vw_data;

		pkt = ax_espi_core_read(espi, ESPI_VW_RX_DATA_FIFO);
		dev_dbg(espi->dev, "VW packet: 0x%08x\n", pkt);

		vw_index = FIELD_GET(ESPI_VW_INDEX, pkt);
		vw_data = FIELD_GET(ESPI_VW_DATA, pkt);

		/* Index 0x03 wire1 is PLTRST#; use the level only when valid */
		if (vw_index == ESPI_VW_SYSEV3_INDEX &&
		    (vw_data & ESPI_VW_PLTRST_VALID))
			ax_espi_pltrstn_update(espi,
					       !!(vw_data & ESPI_VW_PLTRST_LEVEL));

		/* Same index: answer OOB_RST_WARN with OOB_RST_ACK */
		if (vw_index == ESPI_VW_SYSEV3_INDEX &&
		    (vw_data & ESPI_VW_OOB_RST_WARN_VALID) &&
		    (vw_data & ESPI_VW_OOB_RST_WARN_LEVEL) &&
		    ax_espi_vw_tx(espi, ESPI_VW_OOB_RST_ACK))
			dev_err(espi->dev, "Failed to send OOB_RST_ACK\n");

		/* Index 0x07 HOST_RST_WARN asserted: answer HOST_RST_ACK */
		if (vw_index == ESPI_VW_SYSEV7_INDEX &&
		    (vw_data & ESPI_VW_HOST_RST_WARN_VALID) &&
		    (vw_data & ESPI_VW_HOST_RST_WARN_LEVEL)) {
			dev_info(espi->dev,
				 "HOST_RST_WARN=1 (0x%08x), sending HOST_RST_ACK\n",
				 pkt);
			if (ax_espi_vw_tx(espi, ESPI_VW_HOST_RST_ACK))
				dev_err(espi->dev, "Failed to send HOST_RST_ACK\n");
		}

		fifo_sts = ax_espi_core_read(espi, ESPI_FIFO_STATUS);
	}
}

static void ax_espi_vw_isr(struct ax_espi *espi, u32 status)
{
	if (status & ESPI_IRQ_PUT_VW_DONE) {
		dev_dbg(espi->dev, "PUT Virtual Wire completed\n");
		ax_espi_vw_rx(espi);
	}

	if (status & ESPI_IRQ_GET_VW_DONE)
		dev_dbg(espi->dev, "GET Virtual Wire completed\n");
}

/* Send boot-load-done once per link, as soon as the VW channel is up */
static void ax_espi_vw_send_boot_done(struct ax_espi *espi)
{
	if (espi->boot_load_done_sent)
		return;

	if (ax_espi_vw_tx(espi, ESPI_VW_BOOT_LOAD_DONE)) {
		dev_err(espi->dev, "Failed to send SLAVE_BOOT_LOAD_DONE\n");
		return;
	}
	espi->boot_load_done_sent = true;

	dev_info(espi->dev, "Sent SLAVE_BOOT_LOAD_DONE virtual wire (0x%04x)\n",
		 ESPI_VW_BOOT_LOAD_DONE);
}

static void ax_espi_config_isr(struct ax_espi *espi)
{
	u32 ch1_cap;

	/* SET_CONFIG_DONE fires per channel; wait for channel 1 (VW) */
	ch1_cap = ax_espi_core_read(espi, ESPI_CH1_CAP_CONFIG);
	if ((ch1_cap & (ESPI_CHAN_READY | ESPI_CHAN_ENABLE)) ==
	    (ESPI_CHAN_READY | ESPI_CHAN_ENABLE))
		ax_espi_vw_send_boot_done(espi);
}

static void ax_espi_event_isr(struct ax_espi *espi)
{
	u32 evt_sts;

	evt_sts = ax_espi_core_read(espi, ESPI_IRQ_STATUS_ESPI);
	if (!evt_sts)
		return;

	ax_espi_core_write(espi, ESPI_IRQ_STATUS_ESPI, evt_sts);

	if (evt_sts & ESPI_IRQ_ERROR_DETECT)
		ax_espi_error_isr(espi);
	if (evt_sts & ESPI_IRQ_VW_CHANNEL)
		ax_espi_vw_isr(espi, evt_sts);
	if (evt_sts & ESPI_IRQ_RESET)
		ax_espi_reset_isr(espi, evt_sts);
	if (evt_sts & ESPI_IRQ_CONFIG)
		ax_espi_config_isr(espi);
}

static irqreturn_t ax_espi_isr(int irq, void *dev_id)
{
	struct ax_espi *espi = dev_id;
	u32 sts;

	sts = ax_espi_core_read(espi, ESPI_IRQ_STATUS);
	if (!sts)
		return IRQ_NONE;

	ax_espi_core_write(espi, ESPI_IRQ_STATUS, sts);

	if (sts & ESPI_IRQ_ESPI)
		ax_espi_event_isr(espi);

	return IRQ_HANDLED;
}

static int ax_espi_probe(struct platform_device *pdev)
{
	struct ax_espi *espi;
	int ret;

	espi = devm_kzalloc(&pdev->dev, sizeof(*espi), GFP_KERNEL);
	if (!espi)
		return -ENOMEM;

	espi->dev = &pdev->dev;

	ret = ax_espi_init_regmaps(espi);
	if (ret)
		return ret;

	ret = ax_espi_csr_irq_init(espi);
	if (ret)
		return ret;

	espi->core_irq = platform_get_irq_byname(pdev, "core");
	if (espi->core_irq < 0)
		return dev_err_probe(&pdev->dev, espi->core_irq, "Failed to get eSPI core IRQ\n");

	ret = devm_request_threaded_irq(&pdev->dev, espi->core_irq, NULL,
					ax_espi_isr,
					IRQF_ONESHOT | IRQF_NO_AUTOEN,
					"espi-core", espi);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "Failed to request IRQ\n");

	ret = devm_add_action_or_reset(&pdev->dev, ax_espi_hw_deinit, espi);
	if (ret)
		return ret;

	ret = ax_espi_hw_init(espi);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "Failed to initialize eSPI controller\n");

	platform_set_drvdata(pdev, espi);

	ret = devm_of_platform_populate(&pdev->dev);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "Failed to populate child devices\n");

	/* Expose PLTRST_N to userspace before interrupts start flowing */
	ret = ax_espi_pltrstn_register(espi);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "Failed to register PLTRST_N device\n");

	enable_irq(espi->core_irq);

	dev_info(&pdev->dev, "eSPI controller ready (core IRQ: %d, CSR IRQ: %d)\n",
		 espi->core_irq, espi->csr_irq);

	return 0;
}

static const struct of_device_id ax_espi_of_match[] = {
	{ .compatible = "axiado,ax3005-espi" },
	{}
};
MODULE_DEVICE_TABLE(of, ax_espi_of_match);

static struct platform_driver ax_espi_driver = {
	.probe  = ax_espi_probe,
	.driver = {
		.name           = DRIVER_NAME,
		.of_match_table = ax_espi_of_match,
		/* An open /dev file would use freed data after an unbind */
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(ax_espi_driver);

MODULE_AUTHOR("Axiado Corporation");
MODULE_DESCRIPTION("Axiado eSPI controller driver");
MODULE_LICENSE("GPL");
