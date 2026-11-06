// SPDX-License-Identifier: GPL-2.0-or-later

/*
 * Copyright (c) 2021-25 Axiado Corporation (or its affiliates)
 */

#include <linux/delay.h>
#include <linux/find.h>
#include <linux/gpio/driver.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/spinlock.h>
#include <linux/string.h>

#include "ltpi-axiado.h"

static int ax3000_ltpi_get_dir(struct gpio_chip *gc, unsigned int offset);

/**
 * ltpi_read_remote_caps - Read and validate the remote partner's capability registers
 * @ltpi: Pointer to the private ax3000_ltpi context structure
 *
 * This function reads the low and high 32-bit remote advertisement capability
 * registers from the LTPI controller over the register bus and checks if valid
 * capabilities have been populated. This only looks: it never touches the
 * controller, so it cannot disturb link training that is in progress.
 *
 * Return: 0 on successful capture of non-zero capabilities; -EAGAIN if the
 * remote capabilities have not been advertised yet or return empty.
 */
static int ltpi_read_remote_caps(struct ax3000_ltpi *ltpi)
{
	u32 remote_cap_low;
	u32 remote_cap_high;

	/* Fetch capability data frames from the hardware bus blocks */
	remote_cap_low  = readl(ltpi->membase + REG_LTPI_REMOTE_CAPA_LOW_OFFSET);
	remote_cap_high = readl(ltpi->membase + REG_LTPI_REMOTE_CAPA_HIGH_OFFSET);

	/* Verify that the remote side has actually populated features */
	if ((remote_cap_low == 0 && remote_cap_high == 0) ||
	    (remote_cap_low == 0xffffffff && remote_cap_high == 0xffffffff))
		return -EAGAIN;

	return 0;
}

/**
 * ltpi_pulse_reset - Restart link training from the Detect state
 * @ltpi: Pointer to the private ax3000_ltpi context structure
 *
 * Only used when the link has made no progress for a long time, see
 * ltpi_link_workqueue().
 */
static void ltpi_pulse_reset(struct ax3000_ltpi *ltpi)
{
	u32 val;

	val = readl(ltpi->membase + REG_LTPI_CONTROL_STATUS_REG1_OFFSET);
	val |= LTPI_RESET;
	writel(val, ltpi->membase + REG_LTPI_CONTROL_STATUS_REG1_OFFSET);
	msleep(50);
	val &= ~LTPI_RESET;
	writel(val, ltpi->membase + REG_LTPI_CONTROL_STATUS_REG1_OFFSET);
}

/**
 * update_bank - Update a bank value in the destination array
 * @dest: Destination array to update
 * @index: Bank index to update
 * @value: Value to store in the bank
 */
static inline void update_bank(u32 *dest, int index, u32 value)
{
	dest[index] = value;
}

/**
 * read_all_inputs - Read the input data register of all the banks
 * @gc: GPIO chip structure
 * @dest: Destination array to store bank values
 */
static void read_all_inputs(struct gpio_chip *gc, u32 *dest)
{
	struct ax3000_ltpi *ltpi = gpiochip_get_data(gc);
	int num_banks;
	u32 reg;
	int i;

	if (gc == &ltpi->nl.gc) {
		reg = REG_LTPI_NL_DI_ADRS_OFFSET;
		num_banks = ltpi->nl.num_banks;
	} else {
		reg = REG_LTPI_LL_DI_ADRS_OFFSET;
		num_banks = ltpi->ll.num_banks;
	}

	for (i = 0; i < num_banks; i++)
		update_bank(dest, i, readl(ltpi->membase + reg + (i * 4)));
}

static inline struct ltpi_gpio *owner_from_hwirq(struct ax3000_ltpi *c, u32 hwirq)
{
	if (hwirq >= c->ll.irq_bit_base &&
	    hwirq <  c->ll.irq_bit_base + c->ll.lines)
		return &c->ll;

	return &c->nl;
}

/**
 * ax3000_ltpi_set - Set GPIO output value
 * @gc: GPIO chip structure
 * @offset: GPIO offset to set
 * @value: Value to set (0 or 1)
 */
static int ax3000_ltpi_set(struct gpio_chip *gc, unsigned int offset,
			   int value)
{
	struct ax3000_ltpi *ltpi = gpiochip_get_data(gc);
	struct ltpi_gpio *chip;
	u32 reg_base;
	u32 bank_val;

	if (gc == &ltpi->nl.gc) {
		chip = &ltpi->nl;
		reg_base = REG_LTPI_NL_DO_ADRS_OFFSET;
	} else {
		chip = &ltpi->ll;
		reg_base = REG_LTPI_LL_DO_ADRS_OFFSET;
	}

	/* Only the first half of the offset range is output capable */
	if (offset >= chip->lines)
		return -EINVAL;

	mutex_lock(&ltpi->lock);

	bank_val = chip->outputs_cache[LTPI_BANK(offset)];
	if (value)
		bank_val |= BIT(LTPI_POS(offset));
	else
		bank_val &= ~BIT(LTPI_POS(offset));

	update_bank(chip->outputs_cache, LTPI_BANK(offset), bank_val);
	writel(bank_val, ltpi->membase + reg_base + (LTPI_BANK(offset) * 4));

	mutex_unlock(&ltpi->lock);
	return 0;
}

/*
 * LL GPIO layout
 *
 * The split between output and input GPIO ranges is derived
 * from the DTS "ngpios" property (ltpi->ll.lines).
 *
 * Offsets [0 .. ltpi->ll.lines - 1]
 *      -> SCM to HPM outputs (LL_DO register)
 *
 * Offsets [ltpi->ll.lines .. (2 * ltpi->ll.lines - 1)]
 *      -> HPM to SCM inputs (LL_DI register)
 */
static int ax3000_ltpi_ll_gpio_get(struct gpio_chip *gc,
				   unsigned int offset)
{
	struct ax3000_ltpi *ltpi = gpiochip_get_data(gc);
	u32 bank_val;
	u32 rel_offset;

	mutex_lock(&ltpi->lock);

	if (offset < ltpi->ll.lines) {
		/* output GPIOs */
		rel_offset = offset;
		bank_val = readl(ltpi->membase + REG_LTPI_LL_DO_ADRS_OFFSET);
	} else {
		/* input GPIOs */
		rel_offset = offset - ltpi->ll.lines;
		bank_val = readl(ltpi->membase + REG_LTPI_LL_DI_ADRS_OFFSET);
	}

	mutex_unlock(&ltpi->lock);

	return !!(bank_val & BIT(rel_offset));
}

/*
 * NL GPIO layout
 *
 * The split between output and input GPIO ranges is derived
 * from the DTS "ngpios" property (ltpi->nl.lines).
 *
 * Offsets [0 .. ltpi->nl.lines - 1]
 *      -> SCM to HPM outputs (NL_DO registers)
 *
 * Offsets [ltpi->nl.lines .. (2 * ltpi->nl.lines - 1)]
 *      -> HPM to SCM inputs (NL_DI registers)
 *
 * Register mapping is direct:
 *
 * NL_IN/OUT_REG_0  -> GPIO[31:0]
 * NL_IN/OUT_REG_1  -> GPIO[63:32]
 * ...
 * NL_IN/OUT_REG_15 -> GPIO[511:480]
 */
static int ax3000_ltpi_nl_gpio_get(struct gpio_chip *gc,
				   unsigned int offset)
{
	struct ax3000_ltpi *ltpi = gpiochip_get_data(gc);
	unsigned int rel_offset;
	u32 bank_val;
	u32 reg;
	int dir;

	dir = ax3000_ltpi_get_dir(gc, offset);

	if (dir == GPIO_LINE_DIRECTION_OUT) {
		rel_offset = offset;
		reg = REG_LTPI_NL_DO_ADRS_OFFSET +
			LTPI_BANK(rel_offset) * sizeof(u32);
	} else {
		rel_offset = offset - ltpi->nl.lines;
		reg = REG_LTPI_NL_DI_ADRS_OFFSET +
			LTPI_BANK(rel_offset) * sizeof(u32);
	}

	mutex_lock(&ltpi->lock);
	bank_val = readl(ltpi->membase + reg);
	mutex_unlock(&ltpi->lock);

	return !!(bank_val & BIT(LTPI_POS(rel_offset)));
}

/**
 * ax3000_ltpi_get - Get GPIO input value
 * @chip: GPIO chip structure
 * @offset: GPIO offset to read
 * Return: GPIO value (0 or 1) on success, -EINVAL on error
 */
static int ax3000_ltpi_get(struct gpio_chip *gc, unsigned int offset)
{
	struct ax3000_ltpi *ltpi = gpiochip_get_data(gc);

	if (offset >= gc->ngpio)
		return -EINVAL;

	if (gc == &ltpi->nl.gc)
		return ax3000_ltpi_nl_gpio_get(gc, offset);

	return ax3000_ltpi_ll_gpio_get(gc, offset);
}

static int ax3000_ltpi_dir_in(struct gpio_chip *gc, unsigned int offset)
{
	struct ax3000_ltpi *ltpi = gpiochip_get_data(gc);
	u32 lines;

	if (gc == &ltpi->nl.gc)
		lines = ltpi->nl.lines;
	else
		lines = ltpi->ll.lines;

	if (offset >= lines)
		return 0;
	else
		return -EINVAL;
}

static int ax3000_ltpi_get_dir(struct gpio_chip *gc,
			       unsigned int offset)
{
	struct ax3000_ltpi *ltpi = gpiochip_get_data(gc);
	u32 lines;

	if (gc == &ltpi->nl.gc)
		lines = ltpi->nl.lines;
	else
		lines = ltpi->ll.lines;

	if (offset < lines)
		return GPIO_LINE_DIRECTION_OUT;
	return GPIO_LINE_DIRECTION_IN;
}

static int ax3000_ltpi_dir_out(struct gpio_chip *gc, unsigned int offset,
			       int value)
{
	/* ax3000_ltpi_set() rejects the offsets that are not outputs */
	return ax3000_ltpi_set(gc, offset, value);
}

/*
 * Events are delivered with handle_nested_irq() from the parent thread, so
 * there is no flow handler to select. The hardware only reports that an input
 * changed, not in which direction, so the edge that was asked for is stored
 * here and ltpi_irq_scan() drops the changes in the other direction.
 */
static int ltpi_set_irq_type(struct irq_data *d, unsigned int type)
{
	struct ax3000_ltpi *ltpi = irq_data_get_irq_chip_data(d);
	u32 hwirq = irqd_to_hwirq(d);
	struct ltpi_gpio *chip = owner_from_hwirq(ltpi, hwirq);
	u32 local = hwirq - chip->irq_bit_base;
	bool rising, falling;
	unsigned long flags;

	switch (type) {
	case IRQ_TYPE_EDGE_BOTH:
		rising = true;
		falling = true;
		break;
	case IRQ_TYPE_EDGE_RISING:
		rising = true;
		falling = false;
		break;
	case IRQ_TYPE_EDGE_FALLING:
		rising = false;
		falling = true;
		break;
	default:
		return -EINVAL;
	}

	if (local >= chip->lines)
		return -EINVAL;

	raw_spin_lock_irqsave(&ltpi->mask_lock, flags);
	if (rising)
		chip->rising[LTPI_BANK(local)] |= BIT(LTPI_POS(local));
	else
		chip->rising[LTPI_BANK(local)] &= ~BIT(LTPI_POS(local));
	if (falling)
		chip->falling[LTPI_BANK(local)] |= BIT(LTPI_POS(local));
	else
		chip->falling[LTPI_BANK(local)] &= ~BIT(LTPI_POS(local));
	raw_spin_unlock_irqrestore(&ltpi->mask_lock, flags);

	return 0;
}

/*
 * Set or clear the mask bit of one line, in the cache and in the hardware.
 *
 * The irq core serialises irq_mask()/irq_unmask() per descriptor, not per bank,
 * so the read-modify-write of the shared mask word needs its own lock. The
 * register is plain MMIO, so it is written under the same raw spinlock: the
 * line is masked in the hardware when irq_mask() returns.
 *
 * With @refresh, the cached input value of the line is also reloaded from the
 * hardware, in the same critical section as the unmask. Changes of the input
 * before this point are not events for the new consumer, and would otherwise
 * be reported by the next scan, as the cache is only updated while scanning.
 *
 * For LL GPIO the mask/unmask calculation uses the LL local IRQ index, not the
 * absolute hwirq.
 */
static void ltpi_irq_set_mask(struct irq_data *d, bool masked, bool refresh)
{
	struct ax3000_ltpi *ltpi = irq_data_get_irq_chip_data(d);
	u32 hwirq = irqd_to_hwirq(d);
	struct ltpi_gpio *chip = owner_from_hwirq(ltpi, hwirq);
	u32 local = hwirq - chip->irq_bit_base;
	u32 reg_base;
	u32 di_reg;
	unsigned long flags;

	if (local >= chip->lines)
		return;

	reg_base = chip == &ltpi->ll ? REG_LTPI_LL_MASK_ADRS_OFFSET :
				       REG_LTPI_NL_MASK_ADRS_OFFSET;
	di_reg = chip == &ltpi->ll ? REG_LTPI_LL_DI_ADRS_OFFSET :
				     REG_LTPI_NL_DI_ADRS_OFFSET;

	raw_spin_lock_irqsave(&ltpi->mask_lock, flags);
	if (refresh) {
		u32 in = readl(ltpi->membase + di_reg + LTPI_BANK(local) * sizeof(u32));

		if (in & BIT(LTPI_POS(local)))
			chip->inputs_cache[LTPI_BANK(local)] |= BIT(LTPI_POS(local));
		else
			chip->inputs_cache[LTPI_BANK(local)] &= ~BIT(LTPI_POS(local));
	}
	if (masked)
		chip->mask[LTPI_BANK(local)] |= BIT(LTPI_POS(local));
	else
		chip->mask[LTPI_BANK(local)] &= ~BIT(LTPI_POS(local));
	writel(chip->mask[LTPI_BANK(local)],
	       ltpi->membase + reg_base + LTPI_BANK(local) * sizeof(u32));
	raw_spin_unlock_irqrestore(&ltpi->mask_lock, flags);
}

static void ltpi_mask_irq(struct irq_data *d)
{
	ltpi_irq_set_mask(d, true, false);
}

static void ltpi_unmask_irq(struct irq_data *d)
{
	ltpi_irq_set_mask(d, false, false);
}

/*
 * First start of the line, from request_irq(): take the current input value as
 * the baseline for the next change. A plain unmask, after disable_irq(), does
 * not do this, so a change in between is still reported.
 */
static unsigned int ltpi_irq_startup(struct irq_data *d)
{
	ltpi_irq_set_mask(d, false, true);

	return 0;
}

static int ltpi_irq_reqres(struct irq_data *d)
{
	struct ax3000_ltpi *ltpi = irq_data_get_irq_chip_data(d);
	u32 hwirq = irqd_to_hwirq(d);
	struct ltpi_gpio *chip = owner_from_hwirq(ltpi, hwirq);
	u32 local = hwirq - chip->irq_bit_base;
	u32 gpio_offset = local + chip->lines;
	int ret;

	if (local >= chip->lines) {
		dev_err(ltpi->dev, "reqres: hwirq=%u out of range\n", hwirq);
		return -EINVAL;
	}

	/* The interrupts are raised by the input half of the GPIO offsets */
	ret = gpiochip_lock_as_irq(&chip->gc, gpio_offset);
	if (ret)
		dev_err(ltpi->dev, "Unable to lock GPIO line %u as IRQ, err %d\n",
			gpio_offset, ret);
	return ret;
}

static void ltpi_irq_relres(struct irq_data *d)
{
	struct ax3000_ltpi *ltpi = irq_data_get_irq_chip_data(d);
	u32 hwirq = irqd_to_hwirq(d);
	struct ltpi_gpio *chip = owner_from_hwirq(ltpi, hwirq);
	u32 local = hwirq - chip->irq_bit_base;

	if (local >= chip->lines)
		return;

	gpiochip_relres_irq(&chip->gc, local + chip->lines);
}

/*
 * ltpi_irq_scan - Fire the interrupts of the input lines that changed
 * @ltpi: LTPI device structure
 * @chip: NL or LL gpio chip to scan
 *
 * The hardware raises one interrupt when an input changes, so compare the
 * inputs with the cached ones to find out which lines did.
 */
static void ltpi_irq_scan(struct ax3000_ltpi *ltpi, struct ltpi_gpio *chip)
{
	u32 current_state[LTPI_MAX_BANKS];
	u32 fire[LTPI_MAX_BANKS] = { };
	unsigned long changed;
	unsigned long flags;
	unsigned int local;
	unsigned int pos;
	unsigned int virq;
	int bank;

	/*
	 * Sample the inputs and update the cache under the lock that
	 * ltpi_irq_startup() takes to reload it, so that neither overwrites the
	 * other with an older value. The events are dispatched afterwards.
	 */
	raw_spin_lock_irqsave(&ltpi->mask_lock, flags);
	read_all_inputs(&chip->gc, current_state);

	for (bank = 0; bank < chip->num_banks; bank++) {
		changed = current_state[bank] ^ chip->inputs_cache[bank];
		chip->inputs_cache[bank] = current_state[bank];

		for_each_set_bit(pos, &changed, LTPI_PINS_PER_BANK) {
			local = LTPI_BIT_ID(pos, bank);
			if (local >= chip->lines)
				continue;

			/* unmask: 0 */
			if (chip->mask[bank] & BIT(pos))
				continue;

			/* The line reads 1 now for a rising edge, 0 for a falling one */
			if (current_state[bank] & BIT(pos)) {
				if (!(chip->rising[bank] & BIT(pos)))
					continue;
			} else if (!(chip->falling[bank] & BIT(pos))) {
				continue;
			}

			fire[bank] |= BIT(pos);
		}
	}
	raw_spin_unlock_irqrestore(&ltpi->mask_lock, flags);

	for (bank = 0; bank < chip->num_banks; bank++) {
		changed = fire[bank];

		for_each_set_bit(pos, &changed, LTPI_PINS_PER_BANK) {
			local = LTPI_BIT_ID(pos, bank);

			dev_dbg(ltpi->dev, "ltpi irq: fire %u\n",
				chip->irq_bit_base + local);
			virq = irq_find_mapping(ltpi->irq_domain,
						chip->irq_bit_base + local);
			if (virq)
				handle_nested_irq(virq);
		}
	}
}

static irqreturn_t ltpi_irq_thread(int irq, void *data)
{
	struct ax3000_ltpi *ltpi = data;

	/*
	 * The status register is read-to-clear. Clear it before sampling the
	 * inputs so that a transition arriving after the sample re-asserts the
	 * parent line instead of being cleared without ever being seen.
	 */
	readl(ltpi->membase + REG_LTPI_STATUS_ADRS_OFFSET);

	ltpi_irq_scan(ltpi, &ltpi->nl);
	ltpi_irq_scan(ltpi, &ltpi->ll);

	return IRQ_HANDLED;
}

/* Only the input lines of the NL and of the LL chip have an interrupt */
static bool ltpi_hwirq_valid(struct ax3000_ltpi *ltpi, irq_hw_number_t hwirq)
{
	if (hwirq >= LTPI_NL_IRQ_BASE && hwirq < LTPI_NL_IRQ_BASE + ltpi->nl.lines)
		return true;

	return hwirq >= LTPI_LL_IRQ_BASE && hwirq < LTPI_LL_IRQ_BASE + ltpi->ll.lines;
}

static int ltpi_irq_domain_map(struct irq_domain *d, unsigned int virq,
			       irq_hw_number_t hwirq)
{
	struct ax3000_ltpi *ltpi = d->host_data;

	if (!ltpi_hwirq_valid(ltpi, hwirq))
		return -EINVAL;

	irq_set_chip_data(virq, ltpi); /* MUST be core */
	/*
	 * Events are delivered with handle_nested_irq() from the parent thread,
	 * so the flow handler is never run. Marking the virq as a nested thread
	 * makes the core reject a request_irq() without a thread function.
	 */
	irq_set_chip_and_handler(virq, &ltpi->irq, handle_simple_irq);
	irq_set_nested_thread(virq, true);
	irq_set_noprobe(virq);

	return 0;
}

static const struct irq_domain_ops ltpi_irq_domain_ops = {
	.map = ltpi_irq_domain_map,
	.xlate = irq_domain_xlate_twocell,
};

/*
 * ltpi_irq_domain_teardown - devres action: dispose all mappings, drop domain
 * @data: struct ax3000_ltpi
 *
 * Registered before the gpio chips and the parent IRQ, so it runs after both
 * have been released.
 */
static void ltpi_irq_domain_teardown(void *data)
{
	struct ax3000_ltpi *ltpi = data;
	unsigned int hwirq;

	for (hwirq = 0; hwirq < ltpi->total_lines; hwirq++) {
		unsigned int virq = irq_find_mapping(ltpi->irq_domain, hwirq);

		if (virq) {
			disable_irq_nosync(virq);
			irq_dispose_mapping(virq);
		}
	}

	irq_domain_remove(ltpi->irq_domain);
}

static u32 ltpi_select_speed_cap(u32 common_caps)
{
	u32 supported;

	supported = common_caps & LTPI_ALL_SUPPORTED_SPEEDS;
	return supported ? BIT(__fls(supported)) : LTPI_SPEED_25MHZ;
}

static void local_capabilities_configure(struct ax3000_ltpi *ltpi)
{
	u32 new_local_val_l = 0;
	u32 new_local_val_h = 0;
	u32 remote_val_l;
	u32 remote_val_h;
	u32 remote_link_speed;
	u32 common_link_speed;
	u32 negotiated_link_speed;
	u32 nl_gpio_count;
	u32 val;

	/* Read the HPM remote capabilities for comparison */
	remote_val_l = readl(ltpi->membase + REG_LTPI_REMOTE_CAPA_LOW_OFFSET);
	remote_val_h = readl(ltpi->membase + REG_LTPI_REMOTE_CAPA_HIGH_OFFSET);
	remote_link_speed = FIELD_GET(LTPI_LINK_SPEED_CAP_MASK,
				      readl(ltpi->membase + REG_LTPI_DETECT_REMOTE_CAPA_OFFSET));

	/* LTPI reset bit set */
	val = readl(ltpi->membase + REG_LTPI_CONTROL_STATUS_REG1_OFFSET);
	val |= LTPI_RESET;
	writel(val, ltpi->membase + REG_LTPI_CONTROL_STATUS_REG1_OFFSET);

	/*
	 * Advertise what the DTS enables (ltpi->cap_l/cap_h) intersected with
	 * what the HPM supports.
	 */
	new_local_val_l |= (remote_val_l & ltpi->cap_l) &
		(LTPI_CAP_GPIO_BIT |
		 LTPI_CAP_I2C_BIT |
		 LTPI_CAP_UART_BIT |
		 LTPI_CAP_DATA_BIT |
		 LTPI_CAP_OEM_BIT |
		 LTPI_CAP_I2C_CH0_BIT |
		 LTPI_CAP_I2C_CH1_BIT |
		 LTPI_CAP_I2C_CH2_BIT |
		 LTPI_CAP_I2C_CH3_BIT |
		 LTPI_CAP_I2C_CH4_BIT |
		 LTPI_CAP_I2C_CH5_BIT |
		 LTPI_CAP_I2C_ECHO_BIT);

	/* NL GPIO count: the smallest of DTS request, HPM support and SCM limit */
	nl_gpio_count = min_t(u32, FIELD_GET(LTPI_ADV_NUM_NL_GPIOS_MASK, ltpi->cap_l),
			      FIELD_GET(LTPI_ADV_NUM_NL_GPIOS_MASK, remote_val_l));
	nl_gpio_count = min_t(u32, nl_gpio_count, LTPI_NL_MAX_GPIOS);
	new_local_val_l |= FIELD_PREP(LTPI_ADV_NUM_NL_GPIOS_MASK, nl_gpio_count);

	new_local_val_h |= (remote_val_h & ltpi->cap_h) &
		(LTPI_CAP_UART_FLOW_CONTROL_BIT |
		 LTPI_CAP_UART0_EN_BIT |
		 LTPI_CAP_UART1_EN_BIT);

	writel(new_local_val_l, ltpi->membase + REG_LTPI_LOCAL_CAPA_LOW_OFFSET);
	writel(new_local_val_h, ltpi->membase + REG_LTPI_LOCAL_CAPA_HIGH_OFFSET);

	common_link_speed = LTPI_ALL_SUPPORTED_SPEEDS & remote_link_speed;
	negotiated_link_speed = ltpi_select_speed_cap(common_link_speed);

	val = readl(ltpi->membase + REG_LTPI_DETECT_LOCAL_CAPA_OFFSET);
	val &= ~LTPI_LINK_SPEED_CAP_MASK;
	val |= FIELD_PREP(LTPI_LINK_SPEED_CAP_MASK, negotiated_link_speed);

	writel(val, ltpi->membase + REG_LTPI_DETECT_LOCAL_CAPA_OFFSET);
	/* LTPI reset bit clear */
	val = readl(ltpi->membase + REG_LTPI_CONTROL_STATUS_REG1_OFFSET);
	val &= ~LTPI_RESET;
	writel(val, ltpi->membase + REG_LTPI_CONTROL_STATUS_REG1_OFFSET);
}

/* GPIO to IRQ (required for gpiomon) */
static int ltpi_to_irq(struct gpio_chip *gc, unsigned int offset)
{
	struct ax3000_ltpi *ltpi = gpiochip_get_data(gc);
	struct ltpi_gpio *chip;
	unsigned int virq;

	if (gc == &ltpi->nl.gc)
		chip = &ltpi->nl;
	else if (gc == &ltpi->ll.gc)
		chip = &ltpi->ll;
	else
		return -EINVAL;

	/* Only the input half of the offset range can raise interrupts */
	if (offset < chip->lines || offset >= 2 * chip->lines)
		return -ENXIO;

	/* The mapping is created on first use, not for every line at probe */
	virq = irq_create_mapping(ltpi->irq_domain,
				  chip->irq_bit_base + offset - chip->lines);

	return virq ? virq : -ENXIO;
}

/* ----- init one gpiochip wrapper ----- */
static void ltpi_init_chip(struct ax3000_ltpi *ltpi, struct ltpi_gpio *chip,
			   const char *label, u32 irq_base, struct fwnode_handle *fwnode)
{
	chip->irq_bit_base = irq_base;

	chip->gc.label = label;
	chip->gc.parent = ltpi->dev;
	chip->gc.owner = THIS_MODULE;
	chip->gc.base = -1;
	chip->gc.ngpio = chip->lines * 2;
	chip->gc.fwnode = fwnode;

	chip->gc.get = ax3000_ltpi_get;
	chip->gc.set = ax3000_ltpi_set;
	chip->gc.can_sleep = true;
	chip->gc.direction_input = ax3000_ltpi_dir_in;
	chip->gc.direction_output = ax3000_ltpi_dir_out;
	chip->gc.get_direction = ax3000_ltpi_get_dir;
	chip->gc.to_irq = ltpi_to_irq;
}

/**
 * ltpi_tx_phy_init - Initialize the LTPI TX PHY and wait for PLL lock
 * @ltpi: Pointer to the ax3000_ltpi structure
 *
 * Performs hardware initialization sequence:
 * 1. Configure remote capability reserved bits.
 * 2. Set initial link speed and state.
 * 3. Poll for SerDes TX PLL lock with a 1-second timeout.
 * 4. Update to final operational link parameters.
 *
 * Return: 0 on success, -ETIMEDOUT if the PLL fails to lock.
 */
static int ltpi_tx_phy_init(struct ax3000_ltpi *ltpi)
{
	int ret;
	u32 reg;

	/* Initialize Remote Capacity Reserved Field */
	reg = readl(ltpi->membase + LTPI_TX_PHY_BASE + REG_LTPI_DETECT_REMOTE_CAPA_OFFSET);
	reg &= ~LTPI_DETECT_REMOTE_RSVD_MASK;
	reg |= FIELD_PREP(LTPI_DETECT_REMOTE_RSVD_MASK, LTPI_REMOTE_RSVD_INIT_VAL);
	writel(reg, ltpi->membase + LTPI_TX_PHY_BASE + REG_LTPI_DETECT_REMOTE_CAPA_OFFSET);

	/* Set Initial Link Status (Initial Speed and State) */
	reg = readl(ltpi->membase + LTPI_TX_PHY_BASE + REG_LTPI_LINK_STATUS_OFFSET);
	/* Clear ltpi_link_speed [11:8] and remote_ltpi_link_state [15:12] fields */
	reg &= ~(LTPI_LINK_SPEED_MASK | LTPI_REMOTE_STATE_MASK);
	reg |= FIELD_PREP(LTPI_LINK_SPEED_MASK, LTPI_LINK_SPEED_INIT);
	reg |= FIELD_PREP(LTPI_REMOTE_STATE_MASK, LTPI_REMOTE_STATE_INIT);
	writel(reg, ltpi->membase + LTPI_TX_PHY_BASE + REG_LTPI_LINK_STATUS_OFFSET);

	/* Wait for the SerDes TX PLL to lock, polling every 100us for up to 1s */
	ret = readl_poll_timeout(ltpi->membase + REG_LTPI_SERDES_ADRS_OFFSET, reg,
				 reg & LTPI_SERDES_TX_PLL_LOCKED, 100, 1000000);
	if (ret) {
		dev_err(ltpi->dev, "TX PLL failed to lock within 1s timeout\n");
		return -ETIMEDOUT;
	}
	/* Configure Final Operational Link Status */
	reg = readl(ltpi->membase + LTPI_TX_PHY_BASE + REG_LTPI_LINK_STATUS_OFFSET);
	/* Clear ltpi_link_speed [11:8] and remote_ltpi_link_state [15:12] fields */
	reg &= ~(LTPI_LINK_SPEED_MASK | LTPI_REMOTE_STATE_MASK);
	reg |= FIELD_PREP(LTPI_LINK_SPEED_MASK, LTPI_SPEED_VAL);
	reg |= FIELD_PREP(LTPI_REMOTE_STATE_MASK, LTPI_REMOTE_STATE_VAL);
	writel(reg, ltpi->membase + LTPI_TX_PHY_BASE + REG_LTPI_LINK_STATUS_OFFSET);

	return 0;
}

/**
 * ltpi_rx_phy_init - Initialize the LTPI Receiver PHY
 * @ltpi: Pointer to the LTPI device structure
 *
 * This function performs the following sequence to initialize the RX PHY:
 * 1. Configures initial link status with default parameters.
 * 2. Sets local capabilities (Major/Minor version, Speed capabilities).
 * 3. Configures remote capabilities and platform ID.
 * 4. Triggers link speed initialization.
 * 5. Sets the link timeout value.
 * 6. Polls the SerDes RX PLL lock status with a 1s timeout.
 *
 * Return: 0 on success, -ETIMEDOUT if PLL fails to lock, or other error codes.
 */

static int ltpi_rx_phy_init(struct ax3000_ltpi *ltpi)
{
	int ret;
	u32 reg_val;

	/* Set Initial Link Status (Default Speed and State) */
	reg_val = ltpi_build_link_status(LTPI_DEFAULT_SPEED, LTPI_DEFAULT_REMOTE_STATE,
					 LTPI_DEFAULT_LOCAL_STATE, LTPI_STATUS_STD_FLAGS);
	writel(reg_val, ltpi->membase + LTPI_RX_PHY_BASE + REG_LTPI_LINK_STATUS_OFFSET);

	/* Configure Local Capabilities
	 * Major: 0x0, Minor: 0x2, Speed Cap: 0x07F, Extra Flags: BIT(21)
	 */
	reg_val = ltpi_build_capabilities(LTPI_CAP_MAJOR, LTPI_CAP_MINOR,
					  LTPI_SPEED_CAP_DEFAULT, LTPI_CAP_EXTRA_FLAGS);

	writel(reg_val, ltpi->membase + LTPI_RX_PHY_BASE + REG_LTPI_DETECT_LOCAL_CAPA_OFFSET);

	/* Configure Remote Capabilities and Platform ID */
	/* (0 GPIOs + I2C + Data) */
	reg_val = ltpi_build_adv_caps_low(LTPI_NUM_GPIOS_0, LTPI_ADV_CHAN_DEFAULT);
	writel(reg_val, ltpi->membase + LTPI_RX_PHY_BASE + REG_LTPI_REMOTE_CAPA_LOW_OFFSET);

	reg_val = ltpi_encode_platform_id(LTPI_PLATFORM_ID_VAL, LTPI_PLATFORM_RSVD_VAL);
	writel(reg_val, ltpi->membase + LTPI_RX_PHY_BASE + REG_LTPI_PLATFORM_ID_REMOTE_OFFSET);
	/* (2 GPIOs + I2C + Data) */
	reg_val = ltpi_build_adv_caps_low(LTPI_NUM_GPIOS_2, LTPI_ADV_CHAN_DEFAULT);
	writel(reg_val, ltpi->membase + LTPI_RX_PHY_BASE + REG_LTPI_REMOTE_CAPA_LOW_OFFSET);

	/* Update Link Status to Initial Speed */
	reg_val = ltpi_build_link_status(LTPI_LINK_SPEED_INIT, LTPI_DEFAULT_REMOTE_STATE,
					 LTPI_DEFAULT_LOCAL_STATE, LTPI_STATUS_STD_FLAGS);

	writel(reg_val, ltpi->membase + LTPI_RX_PHY_BASE + REG_LTPI_LINK_STATUS_OFFSET);

	/* Set Link Timeout */
	writel(LTPI_CONF_TIMEOUT_SET_VAL,
	       ltpi->membase + LTPI_RX_PHY_BASE + REG_LTPI_LINK_TIMEOUT_OFFSET);
	/* Disable Internal Termination & Pull-up Resistors on RX PHY */
	if (ltpi->disable_pull_up_resistor) {
		/* Turn off pull-up resistor (Offset 0x0C, bits 22..23) */
		reg_val = readl(ltpi->membase + LTPI_RX_PHY_BASE + REG_LTPI_PHY_PULLUP_CTRL_OFFSET);
		reg_val &= ~LTPI_PHY_PULLUP_DISABLE_MASK;
		reg_val |= FIELD_PREP(LTPI_PHY_PULLUP_DISABLE_MASK, LTPI_PHY_PULLUP_DISABLE);
		writel(reg_val, ltpi->membase + LTPI_RX_PHY_BASE + REG_LTPI_PHY_PULLUP_CTRL_OFFSET);
		dev_dbg(ltpi->dev, "Disabled PULL-UP resistor\n");
	}

	if (ltpi->disable_internal_termination) {
		/* Turn off termination resistor (Offset 0x18, bit 14) */
		reg_val = readl(ltpi->membase + LTPI_RX_PHY_BASE +
				REG_LTPI_PHY_TERMINATION_CTRL_OFFSET);
		reg_val |=  LTPI_PHY_TERMINATION_DISABLE_MASK;
		writel(reg_val, ltpi->membase + LTPI_RX_PHY_BASE +
		       REG_LTPI_PHY_TERMINATION_CTRL_OFFSET);
		dev_dbg(ltpi->dev, "Disabled termination resistor\n");
	}

	/* Wait for the SerDes RX PLL to lock, polling every 100us for up to 1s */
	ret = readl_poll_timeout(ltpi->membase + REG_LTPI_SERDES_ADRS_OFFSET, reg_val,
				 reg_val & LTPI_SERDES_RX_PLL_LOCKED, 100, 1000000);
	if (ret) {
		dev_err(ltpi->dev, "RX PLL failed to lock within 1s timeout\n");
		return -ETIMEDOUT;
	}

	return 0;
}

/*
 * ltpi_put_node - devres action to drop a child node reference
 * @data: the struct device_node to put
 */
static void ltpi_put_node(void *data)
{
	of_node_put(data);
}

/*
 * ltpi_gpio_probe - gpio probe after link established
 * @ltpi: a pointer for struct ax3000_ltpi
 */
static int ltpi_gpio_probe(struct ax3000_ltpi *ltpi)
{
	struct device *dev = ltpi->dev;
	struct platform_device *pdev = to_platform_device(dev);
	struct device_node *np = dev->of_node;
	struct device_node *nl_node, *ll_node;
	u32 nl_lines, ll_lines;
	int irq, rc, i;

	nl_node = of_get_child_by_name(np, "nl-gpio");
	ll_node = of_get_child_by_name(np, "ll-gpio");

	if (!nl_node || !ll_node) {
		dev_err(dev, "need nl-gpio and ll-gpio child nodes\n");
		of_node_put(nl_node);
		of_node_put(ll_node);
		return -EINVAL;
	}

	/* The gpio chips keep using these nodes: drop the references on unbind */
	rc = devm_add_action_or_reset(dev, ltpi_put_node, nl_node);
	if (rc) {
		of_node_put(ll_node);
		return rc;
	}
	rc = devm_add_action_or_reset(dev, ltpi_put_node, ll_node);
	if (rc)
		return rc;

	/*
	 * Only ngpios can be read here: dout-init is read further down, once
	 * num_banks has been derived from ngpios and outputs_cache has been
	 * allocated. Reading it at this point would pass a zero element count
	 * and a NULL destination, quietly copying nothing.
	 */
	if (of_property_read_u32(nl_node, "ngpios", &nl_lines) ||
	    of_property_read_u32(ll_node, "ngpios", &ll_lines)) {
		dev_err(dev, "missing DT properties (ngpios)\n");
		return -EINVAL;
	}

	if (!nl_lines || nl_lines > LTPI_NL_MAX_GPIOS) {
		dev_err(dev, "NL ngpios must be in the range 1-%d\n",
			LTPI_NL_MAX_GPIOS);
		return -EINVAL;
	}

	if (!ll_lines || ll_lines > LTPI_LL_MAX_GPIOS) {
		dev_err(dev, "LL ngpios must be in the range 1-%d\n",
			LTPI_LL_MAX_GPIOS);
		return -EINVAL;
	}

	ltpi->nl.lines = nl_lines;
	ltpi->ll.lines = ll_lines;

	ltpi->nl.num_banks = (ltpi->nl.lines + LTPI_PINS_PER_BANK - 1) / LTPI_PINS_PER_BANK;
	ltpi->ll.num_banks = (ltpi->ll.lines + LTPI_PINS_PER_BANK - 1) / LTPI_PINS_PER_BANK;

	dev_dbg(&pdev->dev, "nl_lines %u, banks %d\n", ltpi->nl.lines, ltpi->nl.num_banks);
	dev_dbg(&pdev->dev, "ll_lines %u, banks %d\n", ltpi->ll.lines, ltpi->ll.num_banks);

	ltpi->nl.mask = devm_kcalloc(&pdev->dev, ltpi->nl.num_banks, sizeof(u32),
				     GFP_KERNEL);

	ltpi->ll.mask = devm_kcalloc(&pdev->dev, ltpi->ll.num_banks, sizeof(u32),
				     GFP_KERNEL);

	ltpi->nl.rising = devm_kcalloc(&pdev->dev, ltpi->nl.num_banks,
				       sizeof(u32), GFP_KERNEL);

	ltpi->ll.rising = devm_kcalloc(&pdev->dev, ltpi->ll.num_banks,
				       sizeof(u32), GFP_KERNEL);

	ltpi->nl.falling = devm_kcalloc(&pdev->dev, ltpi->nl.num_banks,
					sizeof(u32), GFP_KERNEL);

	ltpi->ll.falling = devm_kcalloc(&pdev->dev, ltpi->ll.num_banks,
					sizeof(u32), GFP_KERNEL);

	ltpi->nl.inputs_cache = devm_kcalloc(&pdev->dev, ltpi->nl.num_banks,
					     sizeof(u32), GFP_KERNEL);

	ltpi->ll.inputs_cache = devm_kcalloc(&pdev->dev, ltpi->ll.num_banks,
					     sizeof(u32), GFP_KERNEL);

	ltpi->nl.outputs_cache = devm_kcalloc(&pdev->dev, ltpi->nl.num_banks,
					      sizeof(u32), GFP_KERNEL);

	ltpi->ll.outputs_cache = devm_kcalloc(&pdev->dev, ltpi->ll.num_banks,
					      sizeof(u32), GFP_KERNEL);

	if (!ltpi->nl.mask ||
	    !ltpi->ll.mask ||
	    !ltpi->nl.rising ||
	    !ltpi->ll.rising ||
	    !ltpi->nl.falling ||
	    !ltpi->ll.falling ||
	    !ltpi->nl.inputs_cache ||
	    !ltpi->ll.inputs_cache ||
	    !ltpi->nl.outputs_cache ||
	    !ltpi->ll.outputs_cache)
		return -ENOMEM;

	/*
	 * Now that the caches exist and num_banks is known, load the power-on
	 * output values from the device tree.
	 */
	if (of_property_read_u32_array(nl_node, "dout-init",
				       ltpi->nl.outputs_cache, ltpi->nl.num_banks) ||
	    of_property_read_u32_array(ll_node, "dout-init",
				       ltpi->ll.outputs_cache, ltpi->ll.num_banks)) {
		dev_err(dev, "missing or short DT property (dout-init)\n");
		return -EINVAL;
	}

	for (i = 0; i < ltpi->nl.num_banks; i++) {
		writel(ltpi->nl.outputs_cache[i],
		       ltpi->membase + REG_LTPI_NL_DO_ADRS_OFFSET + (i * 4));
		dev_dbg(dev, "NL dout-init[%d] = 0x%08x\n", i,
			ltpi->nl.outputs_cache[i]);
	}

	for (i = 0; i < ltpi->ll.num_banks; i++) {
		writel(ltpi->ll.outputs_cache[i],
		       ltpi->membase + REG_LTPI_LL_DO_ADRS_OFFSET + (i * 4));
		dev_dbg(dev, "LL dout-init[%d] = 0x%08x\n", i,
			ltpi->ll.outputs_cache[i]);
	}

	/* total lines must cover both ranges */
	ltpi->total_lines = max(LTPI_NL_IRQ_BASE + ltpi->nl.lines,
				LTPI_LL_IRQ_BASE + ltpi->ll.lines);

	ltpi->irq.name = "LTPI-IRQ";
	ltpi->irq.irq_mask = ltpi_mask_irq;
	ltpi->irq.irq_unmask = ltpi_unmask_irq;
	ltpi->irq.irq_startup = ltpi_irq_startup;
	ltpi->irq.irq_set_type = ltpi_set_irq_type;
	ltpi->irq.irq_request_resources = ltpi_irq_reqres;
	ltpi->irq.irq_release_resources = ltpi_irq_relres;

	ltpi->irq_domain = irq_domain_create_linear(of_fwnode_handle(np),
						    ltpi->total_lines, &ltpi_irq_domain_ops, ltpi);
	if (IS_ERR_OR_NULL(ltpi->irq_domain))
		return ltpi->irq_domain ? PTR_ERR(ltpi->irq_domain) : -ENOMEM;

	/*
	 * Registered before the gpio chips and the parent IRQ below, so devres
	 * tears the domain down only after both are gone, and on every error
	 * path of this function.
	 */
	rc = devm_add_action_or_reset(dev, ltpi_irq_domain_teardown, ltpi);
	if (rc)
		return rc;

	ltpi_init_chip(ltpi, &ltpi->nl, "axiado_ltpi_nl_gpio",
		       LTPI_NL_IRQ_BASE, of_fwnode_handle(nl_node));

	ltpi_init_chip(ltpi, &ltpi->ll, "axiado_ltpi_ll_gpio",
		       LTPI_LL_IRQ_BASE, of_fwnode_handle(ll_node));

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	/*
	 * A line whose consumer never calls irq_set_type() keeps reporting both
	 * edges, as before.
	 */
	memset(ltpi->nl.rising, 0xff, ltpi->nl.num_banks * sizeof(u32));
	memset(ltpi->ll.rising, 0xff, ltpi->ll.num_banks * sizeof(u32));
	memset(ltpi->nl.falling, 0xff, ltpi->nl.num_banks * sizeof(u32));
	memset(ltpi->ll.falling, 0xff, ltpi->ll.num_banks * sizeof(u32));

	/* mask all interrupts */
	for (i = 0; i < ltpi->nl.num_banks; i++) {
		ltpi->nl.mask[i] = 0xffffffff;
		writel(ltpi->nl.mask[i], ltpi->membase + REG_LTPI_NL_MASK_ADRS_OFFSET + (i * 4));
	}

	for (i = 0; i < ltpi->ll.num_banks; i++) {
		ltpi->ll.mask[i] = 0xffffffff;
		writel(ltpi->ll.mask[i], ltpi->membase + REG_LTPI_LL_MASK_ADRS_OFFSET + (i * 4));
	}

	rc = devm_gpiochip_add_data(&pdev->dev, &ltpi->nl.gc, ltpi);
	if (rc < 0) {
		dev_err(&pdev->dev, "Could not register gpiochip, %d\n", rc);
		return rc;
	}

	rc = devm_gpiochip_add_data(&pdev->dev, &ltpi->ll.gc, ltpi);
	if (rc < 0) {
		dev_err(&pdev->dev, "Could not register gpiochip, %d\n", rc);
		return rc;
	}

	rc = devm_request_threaded_irq(&pdev->dev, irq, NULL, ltpi_irq_thread,
				       IRQF_ONESHOT, "ltpi-gpio", ltpi);
	if (rc) {
		dev_err(&pdev->dev, "Failed to request parent IRQ %d: %d\n",
			irq, rc);
		return rc;
	}

	read_all_inputs(&ltpi->nl.gc, ltpi->nl.inputs_cache);
	read_all_inputs(&ltpi->ll.gc, ltpi->ll.inputs_cache);

	return 0;
}

/*
 * ltpi_link_workqueue - Train the link and keep watching it
 * @work: Work structure containing LTPI device data
 *
 * The work never stops. While the link is not Operational it
 *  - programs the local capabilities once the HPM has advertised its own,
 *    and only once per training attempt, because that resets the controller;
 *  - resets the controller only when nothing has moved for
 *    LTPI_LINK_STALL_POLLS polls, so training in progress is left alone;
 *  - slows down after LTPI_LINK_FAST_RETRIES polls (one warning) but keeps
 *    going, so an HPM that powers up late is still picked up.
 * Once Operational it keeps polling, so a later link loss starts a new
 * training attempt.
 */
static void ltpi_link_workqueue(struct work_struct *work)
{
	struct ax3000_ltpi *ltpi =
		container_of_const(work, struct ax3000_ltpi, ltpi_link_work.work);

	unsigned int delay = LTPI_LINK_RETRY_INTERVAL_MS;
	bool remote_ready;
	u32 state;

	state = FIELD_GET(LTPI_LOCAL_STATE_MASK,
			  readl(ltpi->membase + REG_LTPI_LINK_STATUS_OFFSET));

	if (state == LTPI_STATE_OPERATIONAL) {
		if (!ltpi->link_up) {
			dev_info(ltpi->dev, "LTPI Link is in Operational state\n");
			ltpi->link_up = true;
		}
		ltpi->link_retry = 0;
		ltpi->link_stall = 0;
		goto again;
	}

	if (ltpi->link_up) {
		dev_warn(ltpi->dev, "LTPI Link lost (local state %u), retraining\n",
			 state);
		ltpi->link_up = false;
		ltpi->caps_configured = false;
		ltpi->link_retry = 0;
		ltpi->link_stall = 0;
	}

	remote_ready = !ltpi_read_remote_caps(ltpi);

	if (remote_ready && !ltpi->caps_configured) {
		local_capabilities_configure(ltpi);
		ltpi->caps_configured = true;
		ltpi->link_stall = 0;
	} else if (!remote_ready) {
		ltpi->caps_configured = false;
	}

	if (++ltpi->link_stall >= LTPI_LINK_STALL_POLLS) {
		ltpi->link_stall = 0;
		if (remote_ready)
			ltpi->caps_configured = false;  /* configure again */
		else
			ltpi_pulse_reset(ltpi);
	}

	if (ltpi->link_retry < LTPI_LINK_FAST_RETRIES) {
		ltpi->link_retry++;
	} else {
		if (ltpi->link_retry == LTPI_LINK_FAST_RETRIES) {
			dev_warn(ltpi->dev,
				 "LTPI Link not up after %d polls, still trying every %d s\n",
				 LTPI_LINK_FAST_RETRIES,
				 LTPI_LINK_SLOW_INTERVAL_MS / 1000);
			ltpi->link_retry++;
		}
		delay = LTPI_LINK_SLOW_INTERVAL_MS;
	}
again:
	schedule_delayed_work(&ltpi->ltpi_link_work, msecs_to_jiffies(delay));
}

static ssize_t link_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct ax3000_ltpi *ltpi = dev_get_drvdata(dev);
	u8 val;

	val = (readl(ltpi->membase + REG_LTPI_LINK_STATUS_OFFSET) >> LTPI_LOCAL_STATE_SHIFT) & 0xF;

	switch (val) {
	case LTPI_STATE_DETECT: return sysfs_emit(buf, "detect\n");
	case LTPI_STATE_SPEED: return sysfs_emit(buf, "speed\n");
	case LTPI_STATE_ADVERTISE: return sysfs_emit(buf, "advertise\n");
	case LTPI_STATE_CONFIGURATION: return sysfs_emit(buf, "configuration\n");
	case LTPI_STATE_OPERATIONAL: return sysfs_emit(buf, "operational\n");
	}
	return sysfs_emit(buf, "unknown\n");
}
static DEVICE_ATTR_RO(link);
static struct attribute *link_attrs[] = {
	&dev_attr_link.attr,
	NULL,
};

static const struct attribute_group link_attr_group = {
	.attrs = link_attrs
};

static const struct attribute_group *link_attr_groups[] = {
	&link_attr_group,
	NULL,
};

/**
 * ltpi_probe - Probe function for LTPI GPIO driver
 * @pdev: Platform device structure
 * Return: 0 on success, negative error code on failure
 */
static int ltpi_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct ax3000_ltpi *ltpi;
	u32 nl_gpio_count;
	u32 i2c_channels;
	u32 reg_val;
	int rc;

	ltpi = devm_kzalloc(dev, sizeof(*ltpi), GFP_KERNEL);
	if (!ltpi)
		return -ENOMEM;

	ltpi->dev = dev;
	platform_set_drvdata(pdev, ltpi);

	ltpi->membase = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(ltpi->membase))
		return dev_err_probe(dev, PTR_ERR(ltpi->membase),
				     "Failed to map LTPI memory resource\n");

	if (device_property_read_bool(dev, "axiado,ltpi-gpio-support"))
		ltpi->cap_l |= LTPI_CAP_GPIO_BIT;

	if (device_property_read_bool(dev, "axiado,ltpi-i2c"))
		ltpi->cap_l |= LTPI_CAP_I2C_BIT;

	if (device_property_read_bool(dev, "axiado,ltpi-uart"))
		ltpi->cap_l |= LTPI_CAP_UART_BIT;

	if (device_property_read_bool(dev, "axiado,ltpi-data"))
		ltpi->cap_l |= LTPI_CAP_DATA_BIT;

	if (device_property_read_bool(dev, "axiado,ltpi-disable-internal-termination"))
		ltpi->disable_internal_termination = true;

	if (device_property_read_bool(dev, "axiado,ltpi-disable-pull-up-resistor"))
		ltpi->disable_pull_up_resistor = true;

	rc = device_property_read_u32(dev, "axiado,ltpi-nl-gpio-count", &nl_gpio_count);
	if (rc)
		return dev_err_probe(dev, rc,
				     "could not read axiado,ltpi-nl-gpio-count property\n");

	/*
	 * Reject values the 10-bit capability field cannot hold as well as
	 * those above what the SCM supports.
	 */
	if (!FIELD_FIT(LTPI_ADV_NUM_NL_GPIOS_MASK, nl_gpio_count) ||
	    nl_gpio_count > LTPI_NL_MAX_GPIOS)
		return dev_err_probe(dev, -EINVAL,
				     "axiado,ltpi-nl-gpio-count %u exceeds %lu\n",
				     nl_gpio_count,
				     min_t(unsigned long, LTPI_NL_MAX_GPIOS,
					   FIELD_MAX(LTPI_ADV_NUM_NL_GPIOS_MASK)));

	ltpi->cap_l |= FIELD_PREP(LTPI_ADV_NUM_NL_GPIOS_MASK, nl_gpio_count);

	rc = device_property_read_u32(dev, "axiado,ltpi-i2c-channels", &i2c_channels);
	if (rc)
		return dev_err_probe(dev, rc,
				     "could not read axiado,ltpi-i2c-channels property\n");

	if (!FIELD_FIT(LTPI_ADV_I2C_ENABLE_MASK, i2c_channels))
		return dev_err_probe(dev, -EINVAL,
				     "axiado,ltpi-i2c-channels 0x%x exceeds 0x%lx\n",
				     i2c_channels, FIELD_MAX(LTPI_ADV_I2C_ENABLE_MASK));

	ltpi->cap_l |= FIELD_PREP(LTPI_ADV_I2C_ENABLE_MASK, i2c_channels);

	if (device_property_read_bool(dev, "axiado,ltpi-i2c-echo"))
		ltpi->cap_l |= LTPI_CAP_I2C_ECHO_BIT;

	if (device_property_read_bool(dev, "axiado,ltpi-uart-flow-control"))
		ltpi->cap_h |= LTPI_CAP_UART_FLOW_CONTROL_BIT;

	if (device_property_read_bool(dev, "axiado,ltpi-uart0"))
		ltpi->cap_h |= LTPI_CAP_UART0_EN_BIT;

	if (device_property_read_bool(dev, "axiado,ltpi-uart1"))
		ltpi->cap_h |= LTPI_CAP_UART1_EN_BIT;

	reg_val = readl(ltpi->membase + REG_LTPI_SERDES_ADRS_OFFSET);
	/* Enable RX SerDes parallel data reverse and Word Aligner lock */
	reg_val |= LTPI_SERDES_RX_DATA_REVERSE | LTPI_SERDES_RX_WORD_ALIGN_EN;
	writel(reg_val, ltpi->membase + REG_LTPI_SERDES_ADRS_OFFSET);

	rc = ltpi_tx_phy_init(ltpi);
	if (rc)
		return dev_err_probe(dev, rc, "LTPI TX_PLL is not Locked\n");

	rc = ltpi_rx_phy_init(ltpi);
	if (rc)
		return dev_err_probe(dev, rc, "LTPI RX_PLL is not Locked\n");

	/* Change link speed */
	reg_val = readl(ltpi->membase + REG_LTPI_DETECT_LOCAL_CAPA_OFFSET);
	/* Clear only the link speed capability bits */
	reg_val &= ~LTPI_LINK_SPEED_CAP_MASK;
	/* Set to 25Mhz (or whichever speed is required) */
	reg_val |= FIELD_PREP(LTPI_LINK_SPEED_CAP_MASK, LTPI_SPEED_25MHZ);
	writel(reg_val, ltpi->membase + REG_LTPI_DETECT_LOCAL_CAPA_OFFSET);

	reg_val = readl(ltpi->membase + REG_LTPI_CONTROL_ADRS_OFFSET);
	reg_val |= LTPI_CONTROL_EN;
	writel(reg_val, ltpi->membase + REG_LTPI_CONTROL_ADRS_OFFSET);

	INIT_DELAYED_WORK(&ltpi->ltpi_link_work, ltpi_link_workqueue);
	mutex_init(&ltpi->lock);
	raw_spin_lock_init(&ltpi->mask_lock);

	ltpi->link_retry = 0;

	/*
	 * The initial state of the LTPI GPIO output can affect how the remote
	 * eFUSE behaves during the power-on sequence. Therefore, it is important
	 * to initialize the GPIO before the LTPI link is established.
	 */
	rc = ltpi_gpio_probe(ltpi);
	if (rc)
		return dev_err_probe(dev, rc, "LTPI GPIO probe fails\n");

	/*
	 * Nothing below may fail: the "link" sysfs attribute is created by the
	 * driver core (dev_groups) after probe returns, and the link work must
	 * never be left queued behind a failed probe.
	 */
	schedule_delayed_work(&ltpi->ltpi_link_work, msecs_to_jiffies(100));

	return 0;
}

static void ltpi_remove(struct platform_device *pdev)
{
	struct ax3000_ltpi *ltpi = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&ltpi->ltpi_link_work);

	/*
	 * The parent IRQ, the gpio chips and the IRQ domain are devm managed:
	 * they are released, in that order, once this callback returns.
	 */
}

static const struct of_device_id ax_ltpi_match[] = {
	{ .compatible = "axiado,ax3000-ltpi" },
	/* Legacy generic compatible, kept for existing device trees */
	{ .compatible = "axiado,ltpi" },
	{ }
};
MODULE_DEVICE_TABLE(of, ax_ltpi_match);

static struct platform_driver ltpi_driver = {
	.driver = {
		.name = "axiado-ltpi",
		.of_match_table = ax_ltpi_match,
		.dev_groups = link_attr_groups,
	},
	.probe = ltpi_probe,
	.remove = ltpi_remove,
};

static int __init ax_ltpi_init(void)
{
	int ret = platform_driver_register(&ltpi_driver);

	if (ret < 0) {
		pr_err("Failed to register LTPI driver\n");
		return ret;
	}
	return 0;
}

static void __exit ax_ltpi_exit(void)
{
	platform_driver_unregister(&ltpi_driver);
}

/*
 * late_initcall() instead of module_init() is deliberate: when built in, it
 * makes this driver register after the drivers it depends on (the parent
 * interrupt controller that provides its interrupt). For a module build it
 * is the same as module_init().
 */
late_initcall(ax_ltpi_init);
module_exit(ax_ltpi_exit);

MODULE_DESCRIPTION("Axiado LTPI Driver");
MODULE_AUTHOR("Axiado Corporation");
MODULE_LICENSE("GPL");
