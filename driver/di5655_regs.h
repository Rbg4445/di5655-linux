/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Creative Modem Blaster DI5655 (ESS ES2898) register map.
 * Shared by the Linux driver and the QEMU device: only plain #defines here.
 */
#ifndef DI5655_REGS_H
#define DI5655_REGS_H

#define DI5655_VENDOR_ID	0x125d	/* ESS Technology */
#define DI5655_DEVICE_ID	0x2898	/* ES2898 */
#define DI5655_SUBVENDOR_ID	0x148d	/* Digicom Systems (DSI) */
#define DI5655_SUBDEVICE_ID	0x1030	/* DI5655 */

/*
 * BAR0, I/O ports: REAL hardware.
 * Offsets come from the public ES2898 Linux wrapper (essserial_hw.c).
 * The BAR size and the auto-increment behaviour are ASSUMPTIONS.
 */
#define DI5655_BAR_IO		0
#define DI5655_IO_SIZE		0x10
#define DI5655_IDMA_ADDR	0x00	/* 16 bit: DSP memory address latch */
#define DI5655_CTRL		0x02	/*  8 bit */
#define   DI5655_CTRL_RESET	0x10	/* write 0, RESET, 0 to reset the DSP */
#define DI5655_IDMA_DATA	0x04	/* 16 bit: data at the latched address */
#define DI5655_DSP_WORDS	0x8000

/*
 * BAR1, MMIO: VIRTUAL ONLY. Does not exist on the real card.
 * Test mailbox that stands in for the not yet written DSP data pump.
 * All registers are 32 bit, little endian.
 */
#define DI5655_BAR_VIRT		1
#define DI5655_VIRT_SIZE	0x1000
#define DI5655_V_MAGIC		0x00	/* RO */
#define   DI5655_V_MAGIC_VAL	0x44493536	/* "DI56" */
#define DI5655_V_STATUS		0x04	/* DI5655_INT_*, write 1 to clear INT_LINE */
#define DI5655_V_INT_ENABLE	0x08	/* RW, INTx = STATUS & INT_ENABLE */
#define   DI5655_INT_RX		0x01	/* RX FIFO is not empty */
#define   DI5655_INT_TX		0x02	/* TX FIFO is empty */
#define   DI5655_INT_LINE	0x04	/* V_LINE changed (latched) */
#define DI5655_V_DATA		0x0c	/* R: pop RX byte, W: push TX byte */
#define   DI5655_DATA_VALID	0x100	/* R: clear when the RX FIFO was empty */
#define DI5655_V_LINE		0x10
#define   DI5655_LINE_OFF_HOOK	0x01	/* RW */
#define   DI5655_LINE_CARRIER	0x02	/* RO: connected to the other side */
#define   DI5655_LINE_RING	0x04	/* RO: incoming call */
#define   DI5655_LINE_BUSY	0x08	/* RO: the dialled number is busy */
#define   DI5655_LINE_ENDED	0x10	/* RO: call over, waiting for on-hook */
#define   DI5655_LINE_DIALTONE	0x20	/* RO: a line is plugged in */
#define DI5655_V_DIAL		0x14	/* W: ASCII digit, before going off-hook */
#define   DI5655_DIAL_MAX	32
#define DI5655_V_FIFO_SIZE	256

#endif
