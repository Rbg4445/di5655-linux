/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DI5655_H
#define DI5655_H

#include <linux/pci.h>
#include <linux/spinlock.h>
#include <linux/tty_port.h>
#include <linux/workqueue.h>

#define DI5655_AT_LINE_MAX	128
#define DI5655_AT_SREGS		13

enum di5655_at_state {
	AT_COMMAND,		/* on-hook, parsing commands */
	AT_CONNECTING,		/* off-hook, waiting for carrier */
	AT_DATA,		/* online, bytes go to the line */
	AT_ONLINE_COMMAND,	/* online, escaped with +++ */
};

struct di5655_at {
	enum di5655_at_state state;
	char line[DI5655_AT_LINE_MAX + 1];
	unsigned int len;
	bool overflow;
	u8 s[DI5655_AT_SREGS];
	bool echo, verbose, quiet;
	u8 dcd_mode, dtr_mode;		/* &C, &D */
	bool dtr, ringing;

	unsigned int plus;		/* '+' seen so far in an escape */
	unsigned long last_tx;		/* jiffies of the last data byte */
	unsigned long deadline;		/* jiffies when timer_work is due */
	struct delayed_work timer_work;	/* carrier timeout, escape guard */
	struct delayed_work ring_work;
};

struct di5655 {
	struct tty_port port;		/* its kref owns this structure */
	struct pci_dev *pdev;
	void __iomem *io;		/* BAR0, I/O ports */
	void __iomem *virt;		/* BAR1, virtual mailbox */
	spinlock_t lock;		/* everything below, and xmit_fifo */
	u32 int_enable;
	bool active;			/* port is open */
	bool throttled;			/* the reader cannot keep up */
	bool rx_stalled;		/* no tty buffer space, retry later */
	struct delayed_work rx_work;
	bool dead;			/* device removed: no more I/O */
	struct di5655_at at;
};

/* di5655_main.c, call with d->lock held */
void di5655_set_int(struct di5655 *d, u32 clear, u32 set);
void di5655_update_rx(struct di5655 *d);
void di5655_set_hook(struct di5655 *d, bool off_hook);
u32 di5655_get_line(struct di5655 *d);			/* DI5655_LINE_* */
void di5655_dial_digit(struct di5655 *d, char digit);

/* di5655_at.c, call with d->lock held unless noted */
void di5655_at_init(struct di5655 *d);			/* no lock needed */
void di5655_at_cancel(struct di5655 *d);		/* no lock, sleeps */
size_t di5655_at_write(struct di5655 *d, const u8 *buf, size_t count);
void di5655_at_line_event(struct di5655 *d, u32 line);
void di5655_at_set_dtr(struct di5655 *d, bool on);
void di5655_at_drop(struct di5655 *d);
bool di5655_at_dcd(struct di5655 *d);

#endif
