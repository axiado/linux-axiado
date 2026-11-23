// SPDX-License-Identifier: GPL-2.0-only
/*
 * Axiado eSPI KCS BMC driver
 *
 * Copyright (c) 2025-2026 Axiado Corporation
 */

#include <linux/bits.h>
#include <linux/bug.h>
#include <linux/container_of.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/interrupt.h>
#include <linux/limits.h>
#include <linux/log2.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/wordpart.h>

#include "kcs_bmc_device.h"

#define DEVICE_NAME		"axiado-kcs-bmc"

#define ESPI_KCS_COUNT		4
#define ESPI_KCS_PERIF_BASE	0x1000	/* KCS0 offset in the parent's window */
#define ESPI_KCS_MAX_STS_OFFSET	16

/* Peripheral (Section B) registers, one block per channel */
#define ESPI_PERIF_KCS_DATA_IN(ch)		(0x000 + ((ch) * 0x10))
#define ESPI_PERIF_KCS_DATA_OUT(ch)		(0x004 + ((ch) * 0x10))
#define ESPI_PERIF_KCS_CMD(ch)			(0x008 + ((ch) * 0x10))
#define ESPI_PERIF_KCS_STATUS(ch)		(0x00C + ((ch) * 0x10))

/* CSR (Section C) registers */
#define ESPI_CSR_ATU_REG_START_LSB(ch)		(0x000 + ((ch) * 8))
#define ESPI_CSR_ATU_REG_START_MSB(ch)		(0x004 + ((ch) * 8))
#define ESPI_CSR_ATU_REG_END_LSB(ch)		(0x088 + ((ch) * 8))
#define ESPI_CSR_ATU_REG_END_MSB(ch)		(0x08C + ((ch) * 8))
#define ESPI_CSR_ATU_EN				0x150
#define ESPI_CSR_OFFSET				0x154	/* log2 of host-status-offset */
#define   ESPI_CSR_OFFSET_KCS_SHIFT(ch)		((ch) * 4)
#define   ESPI_CSR_OFFSET_KCS_MASK(ch)		(GENMASK_U32(3, 0) << ESPI_CSR_OFFSET_KCS_SHIFT(ch))
#define ESPI_CSR_INTERNAL_ISR_MASK		0x160	/* 1 = masked */
#define   ESPI_CSR_INTERNAL_ISR_SHIFT(ch)	((ch) * 3)
#define   ESPI_CSR_INTERNAL_ISR_RX		BIT(0)	/* host wrote the data register */
#define   ESPI_CSR_INTERNAL_ISR_TX		BIT(1)	/* host read the data register */
#define   ESPI_CSR_INTERNAL_ISR_CMD		BIT(2)	/* host wrote the command register */
#define   ESPI_CSR_INTERNAL_ISR_IBF		(ESPI_CSR_INTERNAL_ISR_RX | \
						 ESPI_CSR_INTERNAL_ISR_CMD)

struct ax_kcs_bmc {
	struct kcs_bmc_device	kcs_bmc;
	struct regmap		*perif_regmap;
	struct regmap		*csr_regmap;
};

static inline struct ax_kcs_bmc *to_ax_kcs_bmc(struct kcs_bmc_device *bmc)
{
	return container_of(bmc, struct ax_kcs_bmc, kcs_bmc);
}

static irqreturn_t ax_kcs_isr(int irq, void *data)
{
	struct kcs_bmc_device *bmc = data;

	return kcs_bmc_handle_event(bmc);
}

static u32 ax_kcs_read(struct ax_kcs_bmc *kcs, u32 reg)
{
	u32 val = 0;
	int ret;

	ret = regmap_read(kcs->perif_regmap, reg, &val);
	WARN(ret, "regmap_read() failed: %d\n", ret);

	return val;
}

static u8 ax_kcs_io_inputb(struct kcs_bmc_device *bmc, u32 reg)
{
	struct ax_kcs_bmc *kcs = to_ax_kcs_bmc(bmc);

	/* Commands have their own register; C/D says which the host wrote */
	if (reg == bmc->ioreg.idr &&
	    (ax_kcs_read(kcs, bmc->ioreg.str) & KCS_BMC_STR_CMD_DAT))
		reg = ESPI_PERIF_KCS_CMD(bmc->channel);

	return ax_kcs_read(kcs, reg);
}

static void ax_kcs_io_updateb(struct kcs_bmc_device *bmc, u32 reg, u8 mask, u8 val)
{
	struct ax_kcs_bmc *kcs = to_ax_kcs_bmc(bmc);
	int ret;
	ret = regmap_update_bits(kcs->perif_regmap, reg, mask, val);
	WARN(ret, "regmap_update_bits() failed: %d\n", ret);
}

static void ax_kcs_io_outputb(struct kcs_bmc_device *bmc, u32 reg, u8 val)
{
	struct ax_kcs_bmc *kcs = to_ax_kcs_bmc(bmc);
	int ret;
	ret = regmap_write(kcs->perif_regmap, reg, val);
	WARN(ret, "regmap_write() failed: %d\n", ret);
}

/* Only the per-channel mask is ours; the parent's IRQ chip owns isr_mask */
static void ax_kcs_irq_mask_update(struct kcs_bmc_device *bmc, u8 mask, u8 state)
{
	struct ax_kcs_bmc *kcs = to_ax_kcs_bmc(bmc);
	u32 shift = ESPI_CSR_INTERNAL_ISR_SHIFT(bmc->channel);
	u32 bits = 0;
	u32 masked = 0;

	if (mask & KCS_BMC_EVENT_TYPE_IBF) {
		bits |= ESPI_CSR_INTERNAL_ISR_IBF;
		if (!(state & KCS_BMC_EVENT_TYPE_IBF))
			masked |= ESPI_CSR_INTERNAL_ISR_IBF;
	}

	if (mask & KCS_BMC_EVENT_TYPE_OBE) {
		bits |= ESPI_CSR_INTERNAL_ISR_TX;
		if (!(state & KCS_BMC_EVENT_TYPE_OBE))
			masked |= ESPI_CSR_INTERNAL_ISR_TX;
	}

	regmap_update_bits(kcs->csr_regmap, ESPI_CSR_INTERNAL_ISR_MASK,
			   bits << shift, masked << shift);
}

static const struct kcs_bmc_device_ops ax_kcs_ops = {
	.io_inputb		= ax_kcs_io_inputb,
	.io_outputb		= ax_kcs_io_outputb,
	.io_updateb		= ax_kcs_io_updateb,
	.irq_mask_update	= ax_kcs_irq_mask_update,
};

static int ax_kcs_configure_atu(struct ax_kcs_bmc *kcs, u32 io_addr, u32 sts_offset)
{
	u32 ch = kcs->kcs_bmc.channel;
	u64 start = io_addr;
	u64 end = start + sts_offset;
	u32 omask = ESPI_CSR_OFFSET_KCS_MASK(ch);
	u32 oval = (u32)ilog2(sts_offset) << ESPI_CSR_OFFSET_KCS_SHIFT(ch);
	const struct reg_sequence range[] = {
		{ ESPI_CSR_ATU_REG_START_LSB(ch), lower_32_bits(start) },
		{ ESPI_CSR_ATU_REG_START_MSB(ch), upper_32_bits(start) },
		{ ESPI_CSR_ATU_REG_END_LSB(ch), lower_32_bits(end) },
		{ ESPI_CSR_ATU_REG_END_MSB(ch), upper_32_bits(end) },
	};
	int ret;

	ret = regmap_multi_reg_write(kcs->csr_regmap, range, ARRAY_SIZE(range));
	if (ret)
		return ret;

	ret = regmap_update_bits(kcs->csr_regmap, ESPI_CSR_OFFSET, omask, oval);
	if (ret)
		return ret;

	return regmap_update_bits(kcs->csr_regmap, ESPI_CSR_ATU_EN, BIT(ch), BIT(ch));
}

static void ax_kcs_disable_atu(void *data)
{
	struct ax_kcs_bmc *kcs = data;

	regmap_update_bits(kcs->csr_regmap, ESPI_CSR_ATU_EN, BIT(kcs->kcs_bmc.channel), 0);
}

static int ax_kcs_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct ax_kcs_bmc *kcs;
	const char *irq_name;
	u32 reg, index, io_addr;
	u32 sts_offset = 1;
	int irq;
	int ret;

	ret = device_property_read_u32(dev, "reg", &reg);
	if (ret)
		return dev_err_probe(dev, ret, "Missing reg\n");
	for (index = 0; index < ESPI_KCS_COUNT; index++)
		if (reg == ESPI_KCS_PERIF_BASE + ESPI_PERIF_KCS_DATA_IN(index))
			break;
	if (index == ESPI_KCS_COUNT)
		return dev_err_probe(dev, -EINVAL, "Bad reg 0x%x\n", reg);

	ret = device_property_read_u32(dev, "axiado,io-addr", &io_addr);
	if (ret)
		return dev_err_probe(dev, ret, "Missing axiado,io-addr\n");

	device_property_read_u32(dev, "axiado,host-status-offset", &sts_offset);
	if (!is_power_of_2(sts_offset) || sts_offset > ESPI_KCS_MAX_STS_OFFSET)
		return dev_err_probe(dev, -EINVAL, "Bad axiado,host-status-offset %u\n",
				     sts_offset);
	/* Host I/O ports are 16 bits: the status port must fit too */
	if (io_addr > U16_MAX - sts_offset)
		return dev_err_probe(dev, -EINVAL, "Bad axiado,io-addr 0x%x\n", io_addr);

	kcs = devm_kzalloc(dev, sizeof(*kcs), GFP_KERNEL);
	if (!kcs)
		return -ENOMEM;

	kcs->kcs_bmc.dev	= dev;
	kcs->kcs_bmc.channel	= index;
	kcs->kcs_bmc.ops	= &ax_kcs_ops;
	kcs->kcs_bmc.ioreg.idr	= ESPI_PERIF_KCS_DATA_IN(index);
	kcs->kcs_bmc.ioreg.odr	= ESPI_PERIF_KCS_DATA_OUT(index);
	kcs->kcs_bmc.ioreg.str	= ESPI_PERIF_KCS_STATUS(index);

	kcs->perif_regmap = dev_get_regmap(dev->parent, "perif");
	kcs->csr_regmap = dev_get_regmap(dev->parent, "csr");
	if (!kcs->perif_regmap || !kcs->csr_regmap)
		return dev_err_probe(dev, -ENODEV, "Missing parent regmaps\n");

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	/* No events until a client opens the device */
	ax_kcs_irq_mask_update(&kcs->kcs_bmc,
			       KCS_BMC_EVENT_TYPE_IBF | KCS_BMC_EVENT_TYPE_OBE, 0);

	irq_name = devm_kasprintf(dev, GFP_KERNEL, "%s%u", DEVICE_NAME, index);
	if (!irq_name)
		return -ENOMEM;

	ret = devm_request_threaded_irq(dev, irq, NULL, ax_kcs_isr,
					IRQF_ONESHOT, irq_name, &kcs->kcs_bmc);
	if (ret)
		return dev_err_probe(dev, ret, "IRQ request failed\n");

	ret = ax_kcs_configure_atu(kcs, io_addr, sts_offset);
	if (ret)
		return dev_err_probe(dev, ret, "ATU setup failed\n");

	ret = devm_add_action_or_reset(dev, ax_kcs_disable_atu, kcs);
	if (ret)
		return ret;

	ret = kcs_bmc_add_device(&kcs->kcs_bmc);
	if (ret) {
		/* The framework keeps the device on its list even on failure */
		kcs_bmc_remove_device(&kcs->kcs_bmc);
		return dev_err_probe(dev, ret, "kcs_bmc_add_device failed\n");
	}

	platform_set_drvdata(pdev, kcs);

	dev_info(dev, "channel %u at IO address 0x%x\n", index, io_addr);

	return 0;
}

static void ax_kcs_remove(struct platform_device *pdev)
{
	struct ax_kcs_bmc *kcs = platform_get_drvdata(pdev);

	kcs_bmc_remove_device(&kcs->kcs_bmc);
	ax_kcs_irq_mask_update(&kcs->kcs_bmc,
			       KCS_BMC_EVENT_TYPE_IBF | KCS_BMC_EVENT_TYPE_OBE, 0);
}

static const struct of_device_id ax_kcs_of_match[] = {
	{ .compatible = "axiado,ax3005-kcs-bmc" },
	{ }
};
MODULE_DEVICE_TABLE(of, ax_kcs_of_match);

static struct platform_driver ax_kcs_driver = {
	.probe  = ax_kcs_probe,
	.remove = ax_kcs_remove,
	.driver = {
		.name		= DEVICE_NAME,
		.of_match_table	= ax_kcs_of_match,
	},
};
module_platform_driver(ax_kcs_driver);

MODULE_AUTHOR("Axiado Corporation");
MODULE_DESCRIPTION("Axiado eSPI KCS BMC driver");
MODULE_LICENSE("GPL");
