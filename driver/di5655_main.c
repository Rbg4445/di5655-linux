// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Skeleton driver for the Creative Modem Blaster PCI DI5655 (ESS ES2898).
 *
 * Works with the QEMU model in ../qemu-device. On a real card it stops in
 * probe(), because the DSP firmware and data pump are not implemented.
 *
 * Needs Linux 6.6 or later (tty_operations::write signature).
 */
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kfifo.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/tty.h>
#include <linux/tty_driver.h>
#include <linux/tty_flip.h>

#include "di5655.h"
#include "di5655_regs.h"

#define DRV_NAME "di5655"
#define DI5655_WAKEUP_CHARS 256

static struct tty_driver *di5655_tty_driver;

static struct di5655 *to_di5655(struct tty_port *port)
{
	return container_of(port, struct di5655, port);
}

/* ---- hardware ---------------------------------------------------------- */

static void di5655_dsp_reset(struct di5655 *d)
{
	iowrite8(0, d->io + DI5655_CTRL);
	msleep(20);
	iowrite8(DI5655_CTRL_RESET, d->io + DI5655_CTRL);
	msleep(20);
	iowrite8(0, d->io + DI5655_CTRL);
	msleep(20);
}

/* Write a pattern to DSP memory through the IDMA port and read it back. */
static int di5655_dsp_selftest(struct di5655 *d)
{
	static const u16 pattern[] = { 0x55aa, 0xaa55, 0x2898, 0x5655 };
	unsigned int i;

	iowrite16(0, d->io + DI5655_IDMA_ADDR);
	for (i = 0; i < ARRAY_SIZE(pattern); i++)
		iowrite16(pattern[i], d->io + DI5655_IDMA_DATA);

	iowrite16(0, d->io + DI5655_IDMA_ADDR);
	for (i = 0; i < ARRAY_SIZE(pattern); i++) {
		u16 val = ioread16(d->io + DI5655_IDMA_DATA);

		if (val != pattern[i])
			return dev_err_probe(&d->pdev->dev, -EIO,
					     "DSP word %u: wrote %04x, read %04x\n",
					     i, pattern[i], val);
	}
	return 0;
}

void di5655_set_int(struct di5655 *d, u32 clear, u32 set)
{
	lockdep_assert_held(&d->lock);

	if (d->dead)
		return;
	d->int_enable = (d->int_enable & ~clear) | set;
	iowrite32(d->int_enable, d->virt + DI5655_V_INT_ENABLE);
}

void di5655_set_hook(struct di5655 *d, bool off_hook)
{
	lockdep_assert_held(&d->lock);

	if (!d->dead)
		iowrite32(off_hook ? DI5655_LINE_OFF_HOOK : 0,
			  d->virt + DI5655_V_LINE);
}

u32 di5655_get_line(struct di5655 *d)
{
	lockdep_assert_held(&d->lock);

	return d->dead ? 0 : ioread32(d->virt + DI5655_V_LINE);
}

void di5655_dial_digit(struct di5655 *d, char digit)
{
	lockdep_assert_held(&d->lock);

	if (!d->dead)
		iowrite32(digit, d->virt + DI5655_V_DIAL);
}

/* ---- interrupt --------------------------------------------------------- */

static void di5655_rx(struct di5655 *d)
{
	unsigned int budget = DI5655_V_FIFO_SIZE;

	while (budget-- &&
	       (ioread32(d->virt + DI5655_V_STATUS) & DI5655_INT_RX))
		tty_insert_flip_char(&d->port,
				     ioread32(d->virt + DI5655_V_DATA),
				     TTY_NORMAL);
	tty_flip_buffer_push(&d->port);
}

/* Called with the TX FIFO empty, so a full FIFO of bytes always fits. */
static void di5655_tx(struct di5655 *d)
{
	unsigned int n;
	u8 c;

	for (n = 0; n < DI5655_V_FIFO_SIZE; n++) {
		if (!kfifo_get(&d->port.xmit_fifo, &c))
			break;
		iowrite32(c, d->virt + DI5655_V_DATA);
	}
	if (kfifo_is_empty(&d->port.xmit_fifo))
		di5655_set_int(d, DI5655_INT_TX, 0);
	if (kfifo_len(&d->port.xmit_fifo) < DI5655_WAKEUP_CHARS)
		tty_port_tty_wakeup(&d->port);
}

static irqreturn_t di5655_irq(int irq, void *data)
{
	struct di5655 *d = data;
	unsigned long flags;
	u32 pending;

	spin_lock_irqsave(&d->lock, flags);
	pending = ioread32(d->virt + DI5655_V_STATUS) & d->int_enable;
	if (pending & DI5655_INT_RX)
		di5655_rx(d);
	if (pending & DI5655_INT_TX)
		di5655_tx(d);
	if (pending & DI5655_INT_LINE) {	/* after RX: data first */
		iowrite32(DI5655_INT_LINE, d->virt + DI5655_V_STATUS);
		di5655_at_line_event(d, di5655_get_line(d));
	}
	spin_unlock_irqrestore(&d->lock, flags);

	return pending ? IRQ_HANDLED : IRQ_NONE;	/* INTx is shared */
}

/* ---- tty_port ---------------------------------------------------------- */

static int di5655_port_activate(struct tty_port *port, struct tty_struct *tty)
{
	struct di5655 *d = to_di5655(port);
	int ret = tty_port_alloc_xmit_buf(port);

	if (ret)
		return ret;

	spin_lock_irq(&d->lock);
	d->active = true;
	if (!d->dead) {
		di5655_set_int(d, 0, DI5655_INT_LINE);
		di5655_at_line_event(d, di5655_get_line(d));		/* may be ringing already */
	}
	spin_unlock_irq(&d->lock);
	return 0;
}

static void di5655_port_shutdown(struct tty_port *port)
{
	struct di5655 *d = to_di5655(port);

	spin_lock_irq(&d->lock);
	di5655_at_drop(d);
	di5655_set_int(d, ~0u, 0);
	d->active = false;
	d->at.ringing = false;
	spin_unlock_irq(&d->lock);
	di5655_at_cancel(d);
	/* xmit_fifo is only used under d->lock while d->active is set. */
	tty_port_free_xmit_buf(port);
}

static void di5655_port_destruct(struct tty_port *port)
{
	kfree(to_di5655(port));
}

static bool di5655_carrier_raised(struct tty_port *port)
{
	struct di5655 *d = to_di5655(port);
	bool dcd;

	spin_lock_irq(&d->lock);
	dcd = di5655_at_dcd(d);
	spin_unlock_irq(&d->lock);
	return dcd;
}

static void di5655_dtr_rts(struct tty_port *port, bool active)
{
	struct di5655 *d = to_di5655(port);

	spin_lock_irq(&d->lock);
	di5655_at_set_dtr(d, active);
	spin_unlock_irq(&d->lock);
}

static const struct tty_port_operations di5655_port_ops = {
	.carrier_raised = di5655_carrier_raised,
	.dtr_rts = di5655_dtr_rts,
	.activate = di5655_port_activate,
	.shutdown = di5655_port_shutdown,
	.destruct = di5655_port_destruct,
};

/* ---- tty --------------------------------------------------------------- */

static int di5655_install(struct tty_driver *driver, struct tty_struct *tty)
{
	struct tty_port *port = driver->ports[tty->index];
	struct di5655 *d;
	int ret;

	if (!port)
		return -ENODEV;
	d = to_di5655(port);

	tty_port_get(&d->port);		/* dropped in cleanup() */
	ret = tty_port_install(&d->port, driver, tty);
	if (ret) {
		tty_port_put(&d->port);
		return ret;
	}
	tty->driver_data = d;
	return 0;
}

static void di5655_cleanup(struct tty_struct *tty)
{
	struct di5655 *d = tty->driver_data;

	tty_port_put(&d->port);
}

static int di5655_open(struct tty_struct *tty, struct file *filp)
{
	struct di5655 *d = tty->driver_data;

	return tty_port_open(&d->port, tty, filp);
}

static void di5655_close(struct tty_struct *tty, struct file *filp)
{
	struct di5655 *d = tty->driver_data;

	tty_port_close(&d->port, tty, filp);
}

static void di5655_hangup(struct tty_struct *tty)
{
	struct di5655 *d = tty->driver_data;

	tty_port_hangup(&d->port);
}

static ssize_t di5655_write(struct tty_struct *tty, const u8 *buf, size_t count)
{
	struct di5655 *d = tty->driver_data;
	unsigned long flags;
	size_t n = 0;

	spin_lock_irqsave(&d->lock, flags);
	if (d->active && !d->dead)
		n = di5655_at_write(d, buf, count);
	spin_unlock_irqrestore(&d->lock, flags);
	return n;
}

static unsigned int di5655_write_room(struct tty_struct *tty)
{
	struct di5655 *d = tty->driver_data;
	unsigned long flags;
	unsigned int n = 0;

	spin_lock_irqsave(&d->lock, flags);
	if (d->active)
		n = kfifo_avail(&d->port.xmit_fifo);
	spin_unlock_irqrestore(&d->lock, flags);
	return n;
}

static unsigned int di5655_chars_in_buffer(struct tty_struct *tty)
{
	struct di5655 *d = tty->driver_data;
	unsigned long flags;
	unsigned int n = 0;

	spin_lock_irqsave(&d->lock, flags);
	if (d->active)
		n = kfifo_len(&d->port.xmit_fifo);
	spin_unlock_irqrestore(&d->lock, flags);
	return n;
}

static int di5655_tiocmget(struct tty_struct *tty)
{
	struct di5655 *d = tty->driver_data;
	int ret = TIOCM_DSR | TIOCM_CTS;

	spin_lock_irq(&d->lock);
	if (d->at.dtr)
		ret |= TIOCM_DTR | TIOCM_RTS;
	if (di5655_at_dcd(d))
		ret |= TIOCM_CAR;
	if (d->at.ringing)
		ret |= TIOCM_RI;
	spin_unlock_irq(&d->lock);
	return ret;
}

static int di5655_tiocmset(struct tty_struct *tty, unsigned int set,
			   unsigned int clear)
{
	struct di5655 *d = tty->driver_data;

	spin_lock_irq(&d->lock);
	if ((set | clear) & TIOCM_DTR)
		di5655_at_set_dtr(d, set & TIOCM_DTR);
	spin_unlock_irq(&d->lock);
	return 0;
}

/* The baud rate has no effect, but B0 means "drop DTR". */
static void di5655_set_termios(struct tty_struct *tty,
			       const struct ktermios *old)
{
	bool was_b0 = old && (old->c_cflag & CBAUD) == B0;
	bool is_b0 = C_BAUD(tty) == B0;

	if (was_b0 != is_b0)
		di5655_dtr_rts(tty->port, !is_b0);
}

static const struct tty_operations di5655_tty_ops = {
	.install	 = di5655_install,
	.cleanup	 = di5655_cleanup,
	.open		 = di5655_open,
	.close		 = di5655_close,
	.hangup		 = di5655_hangup,
	.write		 = di5655_write,
	.write_room	 = di5655_write_room,
	.chars_in_buffer = di5655_chars_in_buffer,
	.tiocmget	 = di5655_tiocmget,
	.tiocmset	 = di5655_tiocmset,
	.set_termios	 = di5655_set_termios,
};

/* ---- PCI --------------------------------------------------------------- */

static int di5655_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct device *dev = &pdev->dev;
	struct device *tty_dev;
	struct di5655 *d;
	int ret;

	/* The node name has no number, so only one card is supported. */
	if (di5655_tty_driver->ports[0])
		return dev_err_probe(dev, -EBUSY, "only one card is supported\n");

	ret = pci_enable_device(pdev);
	if (ret)
		return ret;

	ret = pci_request_regions(pdev, DRV_NAME);
	if (ret)
		goto err_disable;

	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d) {
		ret = -ENOMEM;
		goto err_regions;
	}
	d->pdev = pdev;
	spin_lock_init(&d->lock);
	di5655_at_init(d);
	tty_port_init(&d->port);
	d->port.ops = &di5655_port_ops;

	/* No BAR1 mailbox means real hardware: leave it untouched. */
	if (!(pci_resource_flags(pdev, DI5655_BAR_VIRT) & IORESOURCE_MEM)) {
		ret = dev_err_probe(dev, -ENODEV,
				    "real ES2898 found, data pump not implemented yet\n");
		goto err_port;
	}

	/* pci_iomap() handles both the I/O port BAR and the MMIO BAR. */
	d->io = pci_iomap(pdev, DI5655_BAR_IO, DI5655_IO_SIZE);
	d->virt = pci_iomap(pdev, DI5655_BAR_VIRT, DI5655_VIRT_SIZE);
	if (!d->io || !d->virt) {
		ret = -ENOMEM;
		goto err_unmap;
	}

	if (ioread32(d->virt + DI5655_V_MAGIC) != DI5655_V_MAGIC_VAL) {
		ret = dev_err_probe(dev, -ENODEV, "bad mailbox magic\n");
		goto err_unmap;
	}

	di5655_dsp_reset(d);
	ret = di5655_dsp_selftest(d);
	if (ret)
		goto err_unmap;

	iowrite32(0, d->virt + DI5655_V_INT_ENABLE);
	ret = request_irq(pdev->irq, di5655_irq, IRQF_SHARED, DRV_NAME, d);
	if (ret)
		goto err_unmap;

	pci_set_drvdata(pdev, d);
	tty_dev = tty_port_register_device(&d->port, di5655_tty_driver, 0, dev);
	if (IS_ERR(tty_dev)) {
		ret = PTR_ERR(tty_dev);
		di5655_tty_driver->ports[0] = NULL;
		goto err_irq;
	}

	dev_info(dev, "virtual DI5655 (ES2898) ready, irq %d, /dev/ttyDI5655\n",
		 pdev->irq);
	return 0;

err_irq:
	free_irq(pdev->irq, d);
err_unmap:
	if (d->virt)
		pci_iounmap(pdev, d->virt);
	if (d->io)
		pci_iounmap(pdev, d->io);
err_port:
	tty_port_put(&d->port);		/* frees d */
err_regions:
	pci_release_regions(pdev);
err_disable:
	pci_disable_device(pdev);
	return ret;
}

static void di5655_remove(struct pci_dev *pdev)
{
	struct di5655 *d = pci_get_drvdata(pdev);

	tty_unregister_device(di5655_tty_driver, 0);
	tty_port_tty_hangup(&d->port, false);

	/* An open file may outlive the device: block any further I/O first. */
	spin_lock_irq(&d->lock);
	di5655_at_drop(d);
	di5655_set_int(d, ~0u, 0);
	d->dead = true;
	spin_unlock_irq(&d->lock);

	free_irq(pdev->irq, d);
	di5655_at_cancel(d);
	pci_iounmap(pdev, d->virt);
	pci_iounmap(pdev, d->io);
	pci_release_regions(pdev);
	pci_disable_device(pdev);

	di5655_tty_driver->ports[0] = NULL;
	tty_port_put(&d->port);
}

static const struct pci_device_id di5655_ids[] = {
	{ PCI_DEVICE_SUB(DI5655_VENDOR_ID, DI5655_DEVICE_ID,
			 DI5655_SUBVENDOR_ID, DI5655_SUBDEVICE_ID) },
	{ }
};
MODULE_DEVICE_TABLE(pci, di5655_ids);

static struct pci_driver di5655_pci_driver = {
	.name	  = DRV_NAME,
	.id_table = di5655_ids,
	.probe	  = di5655_probe,
	.remove	  = di5655_remove,
};

/* ---- module ------------------------------------------------------------ */

static int __init di5655_init(void)
{
	struct tty_driver *drv;
	int ret;

	/* UNNUMBERED_NODE: /dev/ttyDI5655 rather than /dev/ttyDI56550 */
	drv = tty_alloc_driver(1, TTY_DRIVER_REAL_RAW | TTY_DRIVER_DYNAMIC_DEV |
				  TTY_DRIVER_UNNUMBERED_NODE);
	if (IS_ERR(drv))
		return PTR_ERR(drv);

	drv->driver_name = DRV_NAME;
	drv->name = "ttyDI5655";
	drv->major = 0;			/* dynamic */
	drv->type = TTY_DRIVER_TYPE_SERIAL;
	drv->subtype = SERIAL_TYPE_NORMAL;
	drv->init_termios = tty_std_termios;
	drv->init_termios.c_cflag = B115200 | CS8 | CREAD | HUPCL | CLOCAL;
	drv->init_termios.c_ispeed = 115200;
	drv->init_termios.c_ospeed = 115200;
	tty_set_operations(drv, &di5655_tty_ops);

	ret = tty_register_driver(drv);
	if (ret)
		goto err_put;

	di5655_tty_driver = drv;
	ret = pci_register_driver(&di5655_pci_driver);
	if (ret)
		goto err_unregister;
	return 0;

err_unregister:
	tty_unregister_driver(drv);
err_put:
	tty_driver_kref_put(drv);
	return ret;
}

static void __exit di5655_exit(void)
{
	pci_unregister_driver(&di5655_pci_driver);
	tty_unregister_driver(di5655_tty_driver);
	tty_driver_kref_put(di5655_tty_driver);
}

module_init(di5655_init);
module_exit(di5655_exit);

MODULE_DESCRIPTION("Creative Modem Blaster DI5655 (ESS ES2898) skeleton driver");
MODULE_VERSION("0.1.0");
MODULE_LICENSE("GPL");
