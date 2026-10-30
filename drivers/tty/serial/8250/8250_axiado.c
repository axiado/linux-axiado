// SPDX-License-Identifier: GPL-2.0-only
/*
 * Axiado eSPI UART driver: host UART0 <-> BMC UART1, back to back
 *
 * Copyright (c) 2025 Axiado Corporation
 */

#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/limits.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/serial_8250.h>
#include <linux/serial_core.h>
#include <linux/serial_reg.h>
#include <linux/wordpart.h>

#include "8250.h"

#define DRIVER_NAME "axiado-espi-uart"

/* Maximum number of UART channels */
#define ESPI_UART_COUNT			4
#define ESPI_UART_PERIF_BASE		0x1000	/* perif block offset in the parent's window */
#define ESPI_UART_NR_REGS		8	/* one host I/O port per register */

/* Peripheral (Section B): BMC-side UART n (CPU 0x330d1040 for UART0) */
#define ESPI_PERIF_UART(ch)		(0x040 + ((ch) * 0x20))

/* Register offsets within each UART block (16750 layout) */
#define ESPI_UART_RBR_THR		0x00
#define ESPI_UART_IER			0x04
#define ESPI_UART_IIR_FCR		0x08
#define ESPI_UART_LCR			0x0C
#define ESPI_UART_MCR			0x10
#define ESPI_UART_LSR			0x14
#define ESPI_UART_MSR			0x18
#define ESPI_UART_SCR			0x1C
/* When LCR[7] = 1 (DLAB), RBR/THR and IER become DLL/DLM */
#define ESPI_UART_DLL			0x00
#define ESPI_UART_DLM			0x04

/* CSR (Section C): ATU tables 0-3 are KCS0-3, 4-7 are UART0-3 */
#define ESPI_CSR_ATU_UART_SLOT(ch)	(4 + (ch))
#define ESPI_CSR_ATU_REG_START_LSB(n)	(0x000 + ((n) * 8))
#define ESPI_CSR_ATU_REG_START_MSB(n)	(0x004 + ((n) * 8))
#define ESPI_CSR_ATU_REG_END_LSB(n)	(0x088 + ((n) * 8))
#define ESPI_CSR_ATU_REG_END_MSB(n)	(0x08C + ((n) * 8))
#define ESPI_CSR_ATU_EN			0x150
#define ESPI_CSR_UART_CLKDIV		0x164	/* shared by all UART channels */
#define   ESPI_CSR_UART_CLKDIV_EN	BIT(8)

/* BMC-side (UART1 in the design doc) FIFO depth */
#define ESPI_UART1_FIFO_SIZE		64

#define ESPI_UART_DEFAULT_BAUD		115200
#define ESPI_UART_DEFAULT_DLL		0x01
#define ESPI_UART_DEFAULT_DLM		0x00
#define ESPI_UART_DEFAULT_LCR		UART_LCR_WLEN8

/**
 * struct ax_espi_uart - UART driver data with virtual IRQ support
 * @dev: Platform device
 * @perif_regmap: Regmap for the eSPI peripheral (Section B) registers
 * @csr_regmap: Regmap for the eSPI ATU/CSR (Section C) registers
 * @uart_port: Standard 8250 UART port
 * @index: UART channel index (0-3)
 * @io_addr: I/O port address from host perspective
 * @cpu_fifo_size: CPU side FIFO size
 * @irq_cpu: Virtual IRQ for CPU side interrupt
 * @line: TTY line number
 * @clk: UART clock
 */
struct ax_espi_uart {
	struct device *dev;
	struct regmap *perif_regmap;
	struct regmap *csr_regmap;
	struct uart_8250_port *uart_port;
	int index;
	u32 io_addr;
	u32 cpu_fifo_size;
	int irq_cpu;
	int line;
	struct clk *clk;
};

/**
 * ax_espi_uart_read_cpu_reg - Read a register from UART 1 (CPU side)
 * @uart: UART driver data
 * @reg: Register offset within UART block
 *
 * Return: Register value
 */
static u32 ax_espi_uart_read_cpu_reg(struct ax_espi_uart *uart, u32 reg)
{
	u32 offset = ESPI_PERIF_UART(uart->index) + reg;
	u32 value;
	int ret;

	/* SCR (0x1C) is the last register */
	if (reg > ESPI_UART_SCR) {
		dev_err(uart->dev,
			"Invalid UART register offset: 0x%x (max: 0x%x)\n", reg,
			ESPI_UART_SCR);
		return 0;
	}

	ret = regmap_read(uart->perif_regmap, offset, &value);

	if (ret) {
		dev_err(uart->dev,
			"Failed to read CPU UART register 0x%x: %d\n", offset,
			ret);
		return 0;
	}

	return value & U8_MAX; /* UART registers are 8-bit */
}

/**
 * ax_espi_uart_write_cpu_reg - Write a register to UART 1 (CPU side)
 * @uart: UART driver data
 * @reg: Register offset within UART block
 * @value: Value to write
 */
static void ax_espi_uart_write_cpu_reg(struct ax_espi_uart *uart, u32 reg, u8 value)
{
	u32 offset = ESPI_PERIF_UART(uart->index) + reg;
	int ret;

	/* SCR (0x1C) is the last register */
	if (reg > ESPI_UART_SCR) {
		dev_err(uart->dev,
			"Invalid UART register offset: 0x%x (max: 0x%x)\n", reg,
			ESPI_UART_SCR);
		return;
	}

	ret = regmap_write(uart->perif_regmap, offset, value);
	if (ret) {
		dev_err(uart->dev,
			"Failed to write CPU UART register 0x%x: %d\n", offset,
			ret);
	}
}

/**
 * ax_espi_uart_configure_atu - Route the host's eight UART ports to this channel
 * @uart: UART driver data
 *
 * Return: 0 on success, negative error code on failure
 */
static int ax_espi_uart_configure_atu(struct ax_espi_uart *uart)
{
	u32 slot = ESPI_CSR_ATU_UART_SLOT(uart->index);
	u64 start = uart->io_addr;
	u64 end = start + ESPI_UART_NR_REGS - 1;
	const struct reg_sequence range[] = {
		{ ESPI_CSR_ATU_REG_START_LSB(slot), lower_32_bits(start) },
		{ ESPI_CSR_ATU_REG_START_MSB(slot), upper_32_bits(start) },
		{ ESPI_CSR_ATU_REG_END_LSB(slot), lower_32_bits(end) },
		{ ESPI_CSR_ATU_REG_END_MSB(slot), upper_32_bits(end) },
	};
	int ret;

	ret = regmap_multi_reg_write(uart->csr_regmap, range, ARRAY_SIZE(range));
	if (ret)
		return ret;

	return regmap_update_bits(uart->csr_regmap, ESPI_CSR_ATU_EN, BIT(slot), BIT(slot));
}

/**
 * ax_espi_uart_disable_atu - Disable ATU for UART channel
 * @data: UART driver data
 */
static void ax_espi_uart_disable_atu(void *data)
{
	struct ax_espi_uart *uart = data;
	u32 atu_en_bit = BIT(ESPI_CSR_ATU_UART_SLOT(uart->index));

	regmap_update_bits(uart->csr_regmap, ESPI_CSR_ATU_EN, atu_en_bit, 0);
}

/**
 * ax_espi_uart_setup_fifos - Setup FIFO configuration for both UARTs
 * @uart: UART driver data
 */
static void ax_espi_uart_setup_fifos(struct ax_espi_uart *uart)
{
	u8 fcr_value;

	/* Configure UART 1 (CPU side) - 64-byte FIFO */
	fcr_value = UART_FCR_ENABLE_FIFO | UART_FCR_CLEAR_RCVR |
		    UART_FCR_CLEAR_XMIT;
	if (uart->cpu_fifo_size == 64)
		fcr_value |= UART_FCR_TRIGGER_14; /* Trigger at 56 bytes */
	else
		fcr_value |= UART_FCR_TRIGGER_8; /* Trigger at half-full */

	ax_espi_uart_write_cpu_reg(uart, ESPI_UART_IIR_FCR, fcr_value);
}

/**
 * ax_espi_uart_isr - CPU side UART interrupt handler
 * @irq: Virtual IRQ number
 * @data: The uart_port
 *
 * Return: IRQ_NONE when nothing is pending, so a stuck source shows up
 */
static irqreturn_t ax_espi_uart_isr(int irq, void *data)
{
	struct uart_port *port = data;

	/* Serves RX and TX in one pass, as the stock 8250 handler does */
	return IRQ_RETVAL(serial8250_handle_irq(port, serial_port_in(port, UART_IIR)));
}

static void ax_espi_uart_serial_out(struct uart_port *port, unsigned int offset, u32 value)
{
	struct ax_espi_uart *uart = port->private_data;

	ax_espi_uart_write_cpu_reg(uart, offset * sizeof(u32), value);
}

static u32 ax_espi_uart_serial_in(struct uart_port *port, unsigned int offset)
{
	struct ax_espi_uart *uart = port->private_data;
	u32 val;

	val = ax_espi_uart_read_cpu_reg(uart, offset * sizeof(u32));

	return val;
}

/**
 * ax_espi_uart_startup - UART port startup callback
 * @port: UART port
 *
 * Return: 0 on success, negative error code on failure
 */
static int ax_espi_uart_startup(struct uart_port *port)
{
	struct ax_espi_uart *uart = port->private_data;
	struct uart_8250_port *up = up_to_u8250p(port);
	unsigned long flags;
	u8 dll, dlm, lcr;

	dll = ESPI_UART_DEFAULT_DLL;
	dlm = ESPI_UART_DEFAULT_DLM;
	lcr = ESPI_UART_DEFAULT_LCR;

	ax_espi_uart_write_cpu_reg(uart, ESPI_UART_LCR, UART_LCR_DLAB);
	ax_espi_uart_write_cpu_reg(uart, ESPI_UART_DLL, dll);
	ax_espi_uart_write_cpu_reg(uart, ESPI_UART_DLM, dlm);

	/* clear DLAB */
	ax_espi_uart_write_cpu_reg(uart, ESPI_UART_LCR, lcr);

	/* FIFO last: FCR with only the enable bit means a 1-byte RX trigger */
	ax_espi_uart_setup_fifos(uart);

	/* THRI is set only while data is queued: an idle THRI never clears */
	uart_port_lock_irqsave(port, &flags);
	up->ier = UART_IER_RDI | UART_IER_RLSI;
	serial_port_out(port, UART_IER, up->ier);
	uart_port_unlock_irqrestore(port, flags);

	return 0;
}

/**
 * ax_espi_uart_shutdown - UART port shutdown callback
 * @port: UART port
 */
static void ax_espi_uart_shutdown(struct uart_port *port)
{
	struct uart_8250_port *up = up_to_u8250p(port);
	unsigned long flags;

	uart_port_lock_irqsave(port, &flags);
	up->ier = 0;
	serial_port_out(port, UART_IER, 0);
	uart_port_unlock_irqrestore(port, flags);
}

/**
 * ax_espi_uart_set_termios - Set terminal parameters
 * @port: UART port
 * @termios: New terminal settings
 * @old: Old terminal settings
 */
static void ax_espi_uart_set_termios(struct uart_port *port,
				     struct ktermios *termios,
				     const struct ktermios *old)
{
	struct ax_espi_uart *uart = port->private_data;
	unsigned long flags;
	unsigned char lcr;

	/* Set data bits, parity, and stop bits */
	switch (termios->c_cflag & CSIZE) {
	case CS5:
		lcr = UART_LCR_WLEN5;
		break;
	case CS6:
		lcr = UART_LCR_WLEN6;
		break;
	case CS7:
		lcr = UART_LCR_WLEN7;
		break;
	case CS8:
	default:
		lcr = UART_LCR_WLEN8;
		break;
	}

	if (termios->c_cflag & CSTOPB)
		lcr |= UART_LCR_STOP;
	if (termios->c_cflag & PARENB) {
		lcr |= UART_LCR_PARITY;
		if (!(termios->c_cflag & PARODD))
			lcr |= UART_LCR_EPAR;
		if (termios->c_cflag & CMSPAR)
			lcr |= UART_LCR_SPAR;
	}

	uart_port_lock_irqsave(port, &flags);

	ax_espi_uart_write_cpu_reg(uart, ESPI_UART_LCR, lcr);

	/* TODO: baud rate (needs the UART clock from RTL) */
	uart_update_timeout(port, termios->c_cflag, ESPI_UART_DEFAULT_BAUD);

	uart_port_unlock_irqrestore(port, flags);
}

static void ax_espi_uart_set_mctrl(struct uart_port *port, unsigned int mctrl_data)
{
}

/* No modem lines on this virtual UART: always connected */
static unsigned int ax_espi_uart_get_mctrl(struct uart_port *port)
{
	return TIOCM_CAR | TIOCM_DSR | TIOCM_CTS;
}

/**
 * ax_espi_uart_probe - Probe UART driver
 * @pdev: Platform device
 *
 * Return: 0 on success, negative error code on failure
 */
static int ax_espi_uart_probe(struct platform_device *pdev)
{
	struct ax_espi_uart *uart;
	struct uart_8250_port up;
	struct resource *res;
	const char *irq_name;
	int index;
	u32 reg, io_addr;
	int ret;

	ret = device_property_read_u32(&pdev->dev, "reg", &reg);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "Missing reg\n");
	for (index = 0; index < ESPI_UART_COUNT; index++)
		if (reg == ESPI_UART_PERIF_BASE + ESPI_PERIF_UART(index))
			break;
	if (index == ESPI_UART_COUNT)
		return dev_err_probe(&pdev->dev, -EINVAL, "Bad reg 0x%x\n", reg);

	ret = device_property_read_u32(&pdev->dev, "axiado,io-addr", &io_addr);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "Missing axiado,io-addr\n");
	/* Host I/O ports are 16 bits: all eight UART ports must fit */
	if (io_addr > U16_MAX - (ESPI_UART_NR_REGS - 1))
		return dev_err_probe(&pdev->dev, -EINVAL, "Bad axiado,io-addr 0x%x\n",
				     io_addr);

	uart = devm_kzalloc(&pdev->dev, sizeof(*uart), GFP_KERNEL);
	if (!uart)
		return -ENOMEM;

	uart->dev = &pdev->dev;
	uart->index = index;
	uart->io_addr = io_addr;
	uart->cpu_fifo_size = ESPI_UART1_FIFO_SIZE;

	uart->perif_regmap = dev_get_regmap(pdev->dev.parent, "perif");
	uart->csr_regmap = dev_get_regmap(pdev->dev.parent, "csr");
	if (!uart->perif_regmap || !uart->csr_regmap)
		return dev_err_probe(&pdev->dev, -ENODEV,
				     "Missing parent regmaps\n");

	/* Every channel sets the shared enable bit; none clears it */
	ret = regmap_set_bits(uart->csr_regmap, ESPI_CSR_UART_CLKDIV, ESPI_CSR_UART_CLKDIV_EN);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "Failed to enable the UART clock divider\n");

	uart->irq_cpu = platform_get_irq(pdev, 0);
	if (uart->irq_cpu < 0)
		return uart->irq_cpu;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return dev_err_probe(&pdev->dev, -EINVAL, "Missing reg\n");

	uart->clk = devm_clk_get(&pdev->dev, NULL);
	if (IS_ERR(uart->clk)) {
		dev_err(&pdev->dev, "Failed to get UART clock\n");
		return PTR_ERR(uart->clk);
	}

	memset(&up, 0, sizeof(up));

	up.port.dev = &pdev->dev;
	up.port.private_data = uart;
	up.port.type = PORT_16750;
	up.port.iotype = UPIO_MEM32;
	/* A unique mapbase keeps the 8250 core from merging two channels */
	up.port.mapbase = res->start;
	up.port.mapsize = resource_size(res);
	/* Shown in /proc only: this driver requests the IRQ itself */
	up.port.irq = uart->irq_cpu;
	up.port.flags = UPF_BOOT_AUTOCONF | UPF_FIXED_TYPE | UPF_FIXED_PORT;
	up.port.fifosize = ESPI_UART1_FIFO_SIZE;
	up.port.line = index;
	up.port.uartclk = clk_get_rate(uart->clk);
	up.capabilities = UART_CAP_FIFO | UART_CAP_AFE;
	up.bugs = UART_BUG_NOMSR;

	up.port.serial_in = ax_espi_uart_serial_in;
	up.port.serial_out = ax_espi_uart_serial_out;
	up.port.set_mctrl = ax_espi_uart_set_mctrl;
	up.port.get_mctrl = ax_espi_uart_get_mctrl;
	up.port.startup = ax_espi_uart_startup;
	up.port.shutdown = ax_espi_uart_shutdown;
	up.port.set_termios = ax_espi_uart_set_termios;

	ret = serial8250_register_8250_port(&up);
	if (ret < 0)
		return dev_err_probe(&pdev->dev, ret, "Failed to register 8250 port\n");
	uart->line = ret;
	uart->uart_port = serial8250_get_port(uart->line);

	irq_name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "%s%d", DRIVER_NAME, index);
	if (!irq_name) {
		ret = -ENOMEM;
		goto err_port_cleanup;
	}

	ret = devm_request_threaded_irq(&pdev->dev, uart->irq_cpu, NULL,
					ax_espi_uart_isr, IRQF_ONESHOT,
					irq_name, &uart->uart_port->port);

	if (ret) {
		dev_err(&pdev->dev, "Failed to request CPU side IRQ: %d\n",
			ret);
		goto err_port_cleanup;
	}

	/* Route the host's ports only once the port and its IRQ are ready */
	ret = ax_espi_uart_configure_atu(uart);
	if (ret) {
		dev_err(&pdev->dev, "ATU setup failed: %d\n", ret);
		goto err_port_cleanup;
	}

	ret = devm_add_action_or_reset(&pdev->dev, ax_espi_uart_disable_atu, uart);
	if (ret)
		goto err_port_cleanup;

	platform_set_drvdata(pdev, uart);

	dev_info(&pdev->dev, "channel %d at IO address 0x%x\n", index, io_addr);
	return 0;

err_port_cleanup:
	serial8250_unregister_port(uart->line);
	return ret;
}

/**
 * ax_espi_uart_remove - Remove UART driver
 * @pdev: Platform device
 */
static void ax_espi_uart_remove(struct platform_device *pdev)
{
	struct ax_espi_uart *uart = platform_get_drvdata(pdev);

	serial8250_unregister_port(uart->line);
}

static const struct of_device_id ax_espi_uart_of_match[] = {
	{
		.compatible = "axiado,ax3005-espi-uart",
	},
	{},
};
MODULE_DEVICE_TABLE(of, ax_espi_uart_of_match);

static struct platform_driver ax_espi_uart_driver = {
	.probe = ax_espi_uart_probe,
	.remove = ax_espi_uart_remove,
	.driver = {
		.name = DRIVER_NAME,
		.of_match_table = ax_espi_uart_of_match,
		.suppress_bind_attrs = true,
	},
};

module_platform_driver(ax_espi_uart_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Axiado Corporation");
MODULE_DESCRIPTION("Axiado eSPI UART Driver");
