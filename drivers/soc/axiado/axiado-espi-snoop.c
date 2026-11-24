// SPDX-License-Identifier: GPL-2.0-only
/*
 * Axiado eSPI port 80 snoop driver
 * Copyright (c) 2025-2026 Axiado Corporation
 */

#include <linux/bits.h>
#include <linux/container_of.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/kfifo.h>
#include <linux/limits.h>
#include <linux/miscdevice.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/wordpart.h>

#define DEVICE_NAME			"axiado-espi-snoop"

/* One u32 per code; holds a full AMD host boot (~15,500 codes) */
#define ESPI_SNOOP_KFIFO_SIZE		16384
#define ESPI_SNOOP_READ_MAX		64	/* codes copied per read() */
/* Codes per ISR pass; the level IRQ fires again for any left */
#define ESPI_SNOOP_DRAIN_MAX		256
#define ESPI_SNOOP_DEFAULT_ADDR_SIZE	4	/* binding default: 0x80-0x83 */

/* Peripheral (Section B) registers */
#define ESPI_PERIF_BASE				0x1000	/* in the parent's window */
#define ESPI_PERIF_PC_FIFO			0x0C0

/* CSR (Section C) registers */
#define ESPI_CSR_ATU_RX_FIFO_START_LSB		0x040
#define ESPI_CSR_ATU_RX_FIFO_START_MSB		0x044
#define ESPI_CSR_ATU_RX_FIFO_END_LSB		0x0C8
#define ESPI_CSR_ATU_RX_FIFO_END_MSB		0x0CC
#define ESPI_CSR_ATU_EN				0x150
#define   ESPI_CSR_ATU_EN_RX_FIFO		BIT(8)
#define ESPI_CSR_DATA_AVAIL			0x1A0
#define   ESPI_CSR_DATA_AVAIL_PC_RX_FIFO	GENMASK(8, 0)
#define ESPI_CSR_SOFT_RST			0x1B8
#define   ESPI_CSR_SOFT_RST_PC_RX_FIFO_WPTR	BIT(0)
#define   ESPI_CSR_SOFT_RST_PC_RX_FIFO_RPTR	BIT(1)

/**
 * struct ax_espi_snoop - eSPI port 80 snoop driver data
 * @dev: Device
 * @perif_regmap: Parent eSPI controller's peripheral (Section B) regmap
 * @csr_regmap: Parent eSPI controller's CSR (Section C) regmap
 * @fifo: POST codes, one u32 per code; oldest dropped when full
 * @wq: Wait queue for poll/read operations
 * @fifo_lock: Spinlock for kfifo protection (no regmap calls while held)
 * @miscdev: /dev/axiado-espi-snoop
 * @in_use: Bit 0 set while a reader has the device open
 */
struct ax_espi_snoop {
	struct device *dev;
	struct regmap *perif_regmap;
	struct regmap *csr_regmap;

	DECLARE_KFIFO_PTR(fifo, u32);
	wait_queue_head_t wq;
	spinlock_t fifo_lock;  /* Protects kfifo only - no regmap calls */

	struct miscdevice miscdev;
	unsigned long in_use;
};

static struct ax_espi_snoop *file_to_ax_espi_snoop(struct file *file)
{
	return container_of(file->private_data, struct ax_espi_snoop,
			     miscdev);
}

static void ax_espi_snoop_put_code(struct ax_espi_snoop *snoop, u32 val)
{
	unsigned long flags;

	/* The reader takes the same lock, so dropping the oldest is safe */
	spin_lock_irqsave(&snoop->fifo_lock, flags);
	if (kfifo_is_full(&snoop->fifo))
		kfifo_skip(&snoop->fifo);
	kfifo_put(&snoop->fifo, val);
	spin_unlock_irqrestore(&snoop->fifo_lock, flags);
}

static bool ax_espi_snoop_pop_code(struct ax_espi_snoop *snoop, u32 *code)
{
	u32 avail;

	if (regmap_read(snoop->csr_regmap, ESPI_CSR_DATA_AVAIL, &avail) ||
	    !(avail & ESPI_CSR_DATA_AVAIL_PC_RX_FIFO))
		return false;

	return !regmap_read(snoop->perif_regmap, ESPI_PERIF_PC_FIFO, code);
}

static void ax_espi_snoop_reset_fifo(struct ax_espi_snoop *snoop)
{
	u32 rst = ESPI_CSR_SOFT_RST_PC_RX_FIFO_WPTR | ESPI_CSR_SOFT_RST_PC_RX_FIFO_RPTR;

	regmap_update_bits(snoop->csr_regmap, ESPI_CSR_SOFT_RST, rst, rst);
	regmap_update_bits(snoop->csr_regmap, ESPI_CSR_SOFT_RST, rst, 0);
}

static int ax_espi_snoop_enable_atu(struct ax_espi_snoop *snoop, u32 io_addr,
				    u32 addr_size)
{
	u64 start = io_addr;
	u64 end = start + addr_size - 1;
	const struct reg_sequence range[] = {
		{ ESPI_CSR_ATU_RX_FIFO_START_LSB, lower_32_bits(start) },
		{ ESPI_CSR_ATU_RX_FIFO_START_MSB, upper_32_bits(start) },
		{ ESPI_CSR_ATU_RX_FIFO_END_LSB, lower_32_bits(end) },
		{ ESPI_CSR_ATU_RX_FIFO_END_MSB, upper_32_bits(end) },
	};
	int ret;

	ret = regmap_multi_reg_write(snoop->csr_regmap, range, ARRAY_SIZE(range));
	if (ret)
		return ret;

	return regmap_update_bits(snoop->csr_regmap, ESPI_CSR_ATU_EN,
				  ESPI_CSR_ATU_EN_RX_FIFO, ESPI_CSR_ATU_EN_RX_FIFO);
}

static void ax_espi_snoop_disable_atu(void *data)
{
	struct ax_espi_snoop *snoop = data;

	regmap_update_bits(snoop->csr_regmap, ESPI_CSR_ATU_EN, ESPI_CSR_ATU_EN_RX_FIFO, 0);
}

static irqreturn_t ax_espi_snoop_isr(int irq, void *arg)
{
	struct ax_espi_snoop *snoop = arg;
	u32 code;
	int n = 0;

	/* Drain to empty: a full FIFO stalls the host's eSPI traffic */
	while (n < ESPI_SNOOP_DRAIN_MAX &&
	       ax_espi_snoop_pop_code(snoop, &code)) {
		/* 1-byte 0xB0 reads 0x000000B0; 4-byte B2 00 10 EE reads 0xEE1000B2 */
		ax_espi_snoop_put_code(snoop, code);
		n++;
	}

	if (!n)
		return IRQ_NONE;

	/* One wake-up for the whole batch */
	wake_up_interruptible(&snoop->wq);

	if (n == ESPI_SNOOP_DRAIN_MAX)
		dev_dbg(snoop->dev, "Drained %d codes, more pending\n", n);

	return IRQ_HANDLED;
}

static ssize_t ax_espi_snoop_read(struct file *filp, char __user *buf,
				  size_t count, loff_t *ppos)
{
	struct ax_espi_snoop *snoop = file_to_ax_espi_snoop(filp);
	u32 codes[ESPI_SNOOP_READ_MAX];
	unsigned int max, n;
	int ret;

	/* Each POST code is one u32; a read returns whole codes only */
	if (count < sizeof(u32))
		return -EINVAL;

	max = min_t(size_t, count / sizeof(u32), ARRAY_SIZE(codes));

	/* Another thread on this file may take the codes first: wait again */
	for (;;) {
		n = kfifo_out_spinlocked(&snoop->fifo, codes, max,
					 &snoop->fifo_lock);
		if (n)
			break;
		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(snoop->wq,
					       !kfifo_is_empty(&snoop->fifo));
		if (ret)
			return ret;
	}

	if (copy_to_user(buf, codes, n * sizeof(u32)))
		return -EFAULT;

	return n * sizeof(u32);
}

static __poll_t ax_espi_snoop_poll(struct file *filp,
				   struct poll_table_struct *wait)
{
	struct ax_espi_snoop *snoop = file_to_ax_espi_snoop(filp);

	poll_wait(filp, &snoop->wq, wait);
	return !kfifo_is_empty(&snoop->fifo) ? EPOLLIN | EPOLLRDNORM : 0;
}

/* One reader only: each POST code reaches a single reader */
static int ax_espi_snoop_open(struct inode *inode, struct file *filp)
{
	struct ax_espi_snoop *snoop = file_to_ax_espi_snoop(filp);

	if (test_and_set_bit(0, &snoop->in_use))
		return -EBUSY;

	if (!try_module_get(snoop->dev->parent->driver->owner)) {
		clear_bit(0, &snoop->in_use);
		return -ENODEV;
	}

	return stream_open(inode, filp);
}

static int ax_espi_snoop_release(struct inode *inode, struct file *filp)
{
	struct ax_espi_snoop *snoop = file_to_ax_espi_snoop(filp);

	module_put(snoop->dev->parent->driver->owner);
	clear_bit(0, &snoop->in_use);
	return 0;
}

static const struct file_operations ax_espi_snoop_fops = {
	.owner = THIS_MODULE,
	.open = ax_espi_snoop_open,
	.release = ax_espi_snoop_release,
	.read = ax_espi_snoop_read,
	.poll = ax_espi_snoop_poll,
};

static void ax_espi_snoop_misc_unregister(void *data)
{
	misc_deregister(data);
}

static int ax_espi_snoop_misc_register(struct ax_espi_snoop *snoop)
{
	int ret;

	snoop->miscdev.minor = MISC_DYNAMIC_MINOR;
	snoop->miscdev.name = DEVICE_NAME;
	snoop->miscdev.fops = &ax_espi_snoop_fops;
	snoop->miscdev.parent = snoop->dev;

	ret = misc_register(&snoop->miscdev);
	if (ret)
		return dev_err_probe(snoop->dev, ret,
				      "Failed to register misc device\n");

	return devm_add_action_or_reset(snoop->dev,
					ax_espi_snoop_misc_unregister,
					&snoop->miscdev);
}

static void ax_espi_snoop_free_kfifo(void *data)
{
	struct ax_espi_snoop *snoop = data;

	kfifo_free(&snoop->fifo);
}

static int ax_espi_snoop_probe(struct platform_device *pdev)
{
	struct ax_espi_snoop *snoop;
	u32 reg, io_addr, addr_size = ESPI_SNOOP_DEFAULT_ADDR_SIZE;
	int irq, ret;

	snoop = devm_kzalloc(&pdev->dev, sizeof(*snoop), GFP_KERNEL);
	if (!snoop)
		return -ENOMEM;

	snoop->dev = &pdev->dev;
	platform_set_drvdata(pdev, snoop);

	spin_lock_init(&snoop->fifo_lock);
	init_waitqueue_head(&snoop->wq);

	ret = device_property_read_u32(&pdev->dev, "reg", &reg);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "Missing reg\n");
	if (reg != ESPI_PERIF_BASE + ESPI_PERIF_PC_FIFO)
		return dev_err_probe(&pdev->dev, -EINVAL, "Bad reg 0x%x\n", reg);

	ret = device_property_read_u32(&pdev->dev, "axiado,io-addr", &io_addr);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "Missing axiado,io-addr\n");

	/* Optional: addr_size keeps its default when the property is absent */
	device_property_read_u32(&pdev->dev, "axiado,addr-size", &addr_size);
	/* Host I/O ports are 16 bits: the whole range must fit */
	if (!addr_size || io_addr > U16_MAX || addr_size > U16_MAX - io_addr + 1)
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "Bad I/O range: axiado,io-addr 0x%x, axiado,addr-size %u\n",
				     io_addr, addr_size);

	ret = kfifo_alloc(&snoop->fifo, ESPI_SNOOP_KFIFO_SIZE, GFP_KERNEL);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(&pdev->dev, ax_espi_snoop_free_kfifo,
				       snoop);
	if (ret)
		return ret;

	snoop->perif_regmap = dev_get_regmap(pdev->dev.parent, "perif");
	snoop->csr_regmap = dev_get_regmap(pdev->dev.parent, "csr");
	if (!snoop->perif_regmap || !snoop->csr_regmap)
		return dev_err_probe(&pdev->dev, -ENODEV,
				     "Missing parent regmaps\n");

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return dev_err_probe(&pdev->dev, irq, "Failed to get IRQ\n");

	/* Start clean: the ATU may still be on from before a BMC reboot */
	ax_espi_snoop_disable_atu(snoop);
	ax_espi_snoop_reset_fifo(snoop);

	/* Requesting the IRQ unmasks our bit in the parent's CSR mask */
	ret = devm_request_threaded_irq(&pdev->dev, irq, NULL,
					ax_espi_snoop_isr,
					IRQF_ONESHOT,
					DEVICE_NAME, snoop);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "Failed to request IRQ\n");

	/* Route port 0x80 only once the IRQ that drains the FIFO is ready */
	ret = ax_espi_snoop_enable_atu(snoop, io_addr, addr_size);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "Failed to configure ATU for PostCode\n");

	ret = devm_add_action_or_reset(&pdev->dev, ax_espi_snoop_disable_atu,
				       snoop);
	if (ret)
		return ret;

	ret = ax_espi_snoop_misc_register(snoop);
	if (ret)
		return ret;

	dev_info(&pdev->dev,
		 "port 0x%x-0x%x -> /dev/%s (IRQ %d)\n",
		 io_addr, io_addr + addr_size - 1, DEVICE_NAME, irq);

	return 0;
}

/* Stop routing on reboot: an undrained FIFO would stall the host */
static void ax_espi_snoop_shutdown(struct platform_device *pdev)
{
	ax_espi_snoop_disable_atu(platform_get_drvdata(pdev));
}

static const struct of_device_id ax_espi_snoop_of_match[] = {
	{ .compatible = "axiado,ax3005-espi-snoop" },
	{},
};
MODULE_DEVICE_TABLE(of, ax_espi_snoop_of_match);

static struct platform_driver ax_espi_snoop_driver = {
	.probe = ax_espi_snoop_probe,
	.shutdown = ax_espi_snoop_shutdown,
	.driver = {
		.name = DEVICE_NAME,
		.of_match_table = ax_espi_snoop_of_match,
		/* An open /dev file would use freed data after an unbind */
		.suppress_bind_attrs = true,
	},
};

module_platform_driver(ax_espi_snoop_driver);

MODULE_AUTHOR("Axiado Corporation");
MODULE_DESCRIPTION("Axiado eSPI port 80 snoop driver");
MODULE_LICENSE("GPL");
