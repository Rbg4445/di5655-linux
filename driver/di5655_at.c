// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * AT command interpreter. The ES2898 has no controller of its own, so this
 * runs on the host for the real card too.
 */
#include <linux/ctype.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kfifo.h>
#include <linux/string.h>
#include <linux/tty.h>
#include <linux/tty_flip.h>

#include "di5655.h"
#include "di5655_regs.h"

#define RING_PERIOD	(6 * HZ)

enum { S_AUTO_ANSWER = 0, S_RINGS = 1, S_ESCAPE = 2, S_CR = 3, S_LF = 4,
       S_BS = 5, S_CARRIER_WAIT = 7, S_GUARD = 12 };

/* Values are the numeric (ATV0) result codes. */
enum at_result { R_OK = 0, R_CONNECT = 1, R_RING = 2, R_NO_CARRIER = 3,
		 R_ERROR = 4, R_NO_DIALTONE = 6, R_BUSY = 7, R_NONE = -1 };

static const char * const result_text[] = {
	[R_OK] = "OK",
	[R_CONNECT] = "CONNECT 115200",	/* DTE rate: the line rate is virtual */
	[R_RING] = "RING",
	[R_NO_CARRIER] = "NO CARRIER",
	[R_ERROR] = "ERROR",
	[R_NO_DIALTONE] = "NO DIALTONE",
	[R_BUSY] = "BUSY",
};

/* ---- output to the terminal -------------------------------------------- */

static void at_puts(struct di5655 *d, const char *str)
{
	if (d->active)
		tty_insert_flip_string(&d->port, str, strlen(str));
}

static void at_info(struct di5655 *d, const char *str)
{
	char buf[80];

	scnprintf(buf, sizeof(buf), "%c%c%s%c%c", d->at.s[S_CR], d->at.s[S_LF],
		  str, d->at.s[S_CR], d->at.s[S_LF]);
	at_puts(d, buf);
}

static void at_result(struct di5655 *d, enum at_result r)
{
	char buf[8];

	if (r != R_NONE && !d->at.quiet) {
		if (d->at.verbose) {
			at_info(d, result_text[r]);
		} else {
			scnprintf(buf, sizeof(buf), "%d%c", r, d->at.s[S_CR]);
			at_puts(d, buf);
		}
	}
	tty_flip_buffer_push(&d->port);
}

/* ---- call control ------------------------------------------------------ */

static void at_timer(struct di5655 *d, unsigned long delay)
{
	d->at.deadline = jiffies + delay;
	mod_delayed_work(system_wq, &d->at.timer_work, delay);
}

static unsigned long at_guard(struct di5655 *d)
{
	return d->at.s[S_GUARD] * HZ / 50;	/* S12 counts 1/50 s */
}

static void at_go_off_hook(struct di5655 *d)
{
	d->at.ringing = false;
	d->at.state = AT_CONNECTING;
	at_timer(d, d->at.s[S_CARRIER_WAIT] * HZ);
	di5655_set_hook(d, true);	/* carrier is reported by interrupt */
}

static void at_go_online(struct di5655 *d)
{
	d->at.state = AT_DATA;
	d->at.plus = 0;
	d->at.last_tx = jiffies;
	di5655_set_int(d, 0, DI5655_INT_RX);
}

/* End the call, or the attempt, without reporting anything. */
void di5655_at_drop(struct di5655 *d)
{
	lockdep_assert_held(&d->lock);

	d->at.len = 0;
	d->at.overflow = false;
	if (d->at.state == AT_COMMAND)
		return;			/* a ringing line keeps ringing */
	d->at.state = AT_COMMAND;
	di5655_set_int(d, DI5655_INT_RX | DI5655_INT_TX, 0);
	di5655_set_hook(d, false);
	if (d->active) {
		kfifo_reset(&d->port.xmit_fifo);
		tty_port_tty_wakeup(&d->port);
	}
}

static void at_defaults(struct di5655 *d)
{
	static const u8 defaults[DI5655_AT_SREGS] = {
		[S_ESCAPE] = '+', [S_CR] = '\r', [S_LF] = '\n', [S_BS] = '\b',
		[6] = 2, [S_CARRIER_WAIT] = 50, [8] = 2, [9] = 6, [10] = 14,
		[11] = 95, [S_GUARD] = 50,
	};

	memcpy(d->at.s, defaults, sizeof(defaults));
	d->at.echo = true;
	d->at.verbose = true;
	d->at.quiet = false;
	d->at.dcd_mode = 1;
	d->at.dtr_mode = 2;
}

/* ---- command parser ---------------------------------------------------- */

/* Optional decimal argument, 0 when absent. Returns -1 above 255. */
static int at_number(const char **p)
{
	int n = 0;

	while (isdigit(**p)) {
		n = n * 10 + (*(*p)++ - '0');
		if (n > 255)
			return -1;
	}
	return n;
}

static bool at_flag(const char **p, bool *flag)
{
	int n = at_number(p);

	if (n < 0 || n > 1)
		return false;
	*flag = n;
	return true;
}

static bool at_sreg(struct di5655 *d, const char **p)
{
	int reg = at_number(p), val;
	char buf[4];

	if (reg < 0 || reg >= DI5655_AT_SREGS)
		return false;
	if (**p == '?') {
		(*p)++;
		scnprintf(buf, sizeof(buf), "%03d", d->at.s[reg]);
		at_info(d, buf);
		return true;
	}
	if (**p != '=')
		return false;
	(*p)++;
	val = at_number(p);
	if (val < 0)
		return false;
	d->at.s[reg] = val;
	return true;
}

static bool at_ampersand(struct di5655 *d, const char **p)
{
	char cmd = **p;
	int n;

	if (cmd)
		(*p)++;
	n = at_number(p);
	switch (cmd) {
	case 'F':
		at_defaults(d);
		return n == 0;
	case 'C':
		if (n < 0 || n > 1)
			return false;
		d->at.dcd_mode = n;
		return true;
	case 'D':
		if (n != 0 && n != 2)
			return false;
		d->at.dtr_mode = n;
		return true;
	case 'K':		/* flow control: nothing to configure */
		return n >= 0;
	default:
		return false;
	}
}

/* Extended commands take the rest of the line up to ';'. */
static bool at_plus(struct di5655 *d, const char **p)
{
	size_t n = strcspn(*p, ";");
	const char *cmd = *p;

	*p += n;
	if (**p == ';')
		(*p)++;
	if (n == 3 && !strncmp(cmd, "GMI", n))
		at_info(d, "Creative Technology, Inc.");
	else if (n == 3 && !strncmp(cmd, "GMM", n))
		at_info(d, "Modem Blaster DI5655");
	else if (n == 7 && !strncmp(cmd, "FCLASS?", n))
		at_info(d, "0");
	else if (n == 8 && !strncmp(cmd, "FCLASS=?", n))
		at_info(d, "0");
	else
		return n == 8 && !strncmp(cmd, "FCLASS=0", n);
	return true;
}

/* @p: upper case, no spaces, without the leading "AT". */
static enum at_result at_execute(struct di5655 *d, const char *p)
{
	bool online = d->at.state == AT_ONLINE_COMMAND;
	int n;

	while (*p) {
		switch (*p++) {
		case 'A':
			if (online)
				return R_ERROR;
			if (!d->at.ringing)
				return R_NO_CARRIER;
			at_go_off_hook(d);
			return R_NONE;
		case 'D':	/* the rest of the line is the number */
			if (online)
				return R_ERROR;
			if (!(di5655_get_line(d) & DI5655_LINE_DIALTONE))
				return R_NO_DIALTONE;
			for (; *p; p++)
				if (isdigit(*p) || *p == '*' || *p == '#')
					di5655_dial_digit(d, *p);
			at_go_off_hook(d);
			return R_NONE;
		case 'O':
			if (at_number(&p) != 0 || !online)
				return R_ERROR;
			at_go_online(d);
			return R_CONNECT;
		case 'H':
			if (at_number(&p) != 0)
				return R_ERROR;
			if (online) {
				di5655_at_drop(d);
				online = false;
			}
			break;
		case 'Z':
			if (at_number(&p) != 0)
				return R_ERROR;
			di5655_at_drop(d);
			at_defaults(d);
			return R_OK;	/* the rest of the line is ignored */
		case 'E':
			if (!at_flag(&p, &d->at.echo))
				return R_ERROR;
			break;
		case 'V':
			if (!at_flag(&p, &d->at.verbose))
				return R_ERROR;
			break;
		case 'Q':
			if (!at_flag(&p, &d->at.quiet))
				return R_ERROR;
			break;
		case 'I':
			n = at_number(&p);
			if (n < 0 || n > 9)
				return R_ERROR;
			at_info(d, "Creative Modem Blaster DI5655 (virtual line)");
			break;
		case 'L':	/* speaker volume, speaker mode, call progress */
		case 'M':
		case 'X':
			n = at_number(&p);
			if (n < 0 || n > 4)
				return R_ERROR;
			break;
		case 'S':
			if (!at_sreg(d, &p))
				return R_ERROR;
			break;
		case '&':
			if (!at_ampersand(d, &p))
				return R_ERROR;
			break;
		case '+':
			if (!at_plus(d, &p))
				return R_ERROR;
			break;
		default:
			return R_ERROR;
		}
	}
	return R_OK;
}

static void at_line_done(struct di5655 *d)
{
	struct di5655_at *at = &d->at;
	unsigned int i, n = 0;
	bool overflow = at->overflow;

	for (i = 0; i < at->len; i++)
		if (at->line[i] != ' ')
			at->line[n++] = toupper(at->line[i]);
	at->line[n] = '\0';
	at->len = 0;
	at->overflow = false;

	if (strncmp(at->line, "AT", 2))
		return;			/* not a command: stay silent */
	at_result(d, overflow ? R_ERROR : at_execute(d, at->line + 2));
}

static void at_command_char(struct di5655 *d, u8 c)
{
	struct di5655_at *at = &d->at;

	c &= 0x7f;
	if (at->state == AT_CONNECTING) {
		if (c == at->s[S_LF])	/* the LF of "ATD...\r\n" */
			return;
		di5655_at_drop(d);	/* any key aborts the call */
		at_result(d, R_NO_CARRIER);
		return;
	}

	if (at->echo && d->active)
		tty_insert_flip_char(&d->port, c, TTY_NORMAL);

	if (c == at->s[S_CR]) {
		at_line_done(d);
	} else if (c == at->s[S_BS] || c == 0x7f) {
		if (at->len)
			at->len--;
	} else if (c >= ' ') {
		if (at->len < DI5655_AT_LINE_MAX)
			at->line[at->len++] = c;
		else
			at->overflow = true;
	}
}

/* Look for: guard time, exactly three escape characters, guard time. */
static void at_watch_escape(struct di5655 *d, const u8 *buf, size_t n)
{
	struct di5655_at *at = &d->at;
	bool guarded = time_after_eq(jiffies, at->last_tx + at_guard(d));
	size_t i;

	at->last_tx = jiffies;
	if (guarded)
		at->plus = 0;
	else if (!at->plus)
		return;

	for (i = 0; i < n && buf[i] == at->s[S_ESCAPE]; i++)
		;
	if (i < n || at->plus + n > 3 || at->s[S_ESCAPE] > 127) {
		at->plus = 0;
		return;
	}
	at->plus += n;
	if (at->plus == 3)
		at_timer(d, at_guard(d));
}

size_t di5655_at_write(struct di5655 *d, const u8 *buf, size_t count)
{
	size_t n = 0, sent;

	lockdep_assert_held(&d->lock);

	while (n < count && d->at.state != AT_DATA)
		at_command_char(d, buf[n++]);
	tty_flip_buffer_push(&d->port);

	if (n < count) {
		sent = kfifo_in(&d->port.xmit_fifo, buf + n, count - n);
		if (sent) {
			at_watch_escape(d, buf + n, sent);
			di5655_set_int(d, 0, DI5655_INT_TX);
		}
		n += sent;
	}
	return n;
}

/* ---- events ------------------------------------------------------------ */

void di5655_at_line_event(struct di5655 *d, u32 line)
{
	struct di5655_at *at = &d->at;
	bool carrier = line & DI5655_LINE_CARRIER;
	bool ring = line & DI5655_LINE_RING;

	lockdep_assert_held(&d->lock);

	switch (at->state) {
	case AT_COMMAND:
		if (ring && !at->ringing) {
			at->s[S_RINGS] = 0;
			mod_delayed_work(system_wq, &at->ring_work, 0);
		}
		at->ringing = ring;
		break;
	case AT_CONNECTING:
		if (carrier) {
			at_go_online(d);
			at_result(d, R_CONNECT);
			wake_up_interruptible(&d->port.open_wait);
		} else if (line & (DI5655_LINE_BUSY | DI5655_LINE_ENDED)) {
			di5655_at_drop(d);
			at_result(d, line & DI5655_LINE_BUSY ? R_BUSY :
							       R_NO_CARRIER);
		}
		break;
	case AT_DATA:
	case AT_ONLINE_COMMAND:
		if (!carrier) {
			di5655_at_drop(d);
			at_result(d, R_NO_CARRIER);
			if (at->dcd_mode)	/* SIGHUP unless CLOCAL */
				tty_port_tty_hangup(&d->port, true);
		}
		break;
	}
}

void di5655_at_set_dtr(struct di5655 *d, bool on)
{
	lockdep_assert_held(&d->lock);

	if (d->at.dtr && !on && d->at.dtr_mode && d->at.state != AT_COMMAND) {
		di5655_at_drop(d);
		at_result(d, R_NO_CARRIER);
	}
	d->at.dtr = on;
}

bool di5655_at_dcd(struct di5655 *d)
{
	return !d->at.dcd_mode || d->at.state == AT_DATA ||
	       d->at.state == AT_ONLINE_COMMAND;
}

static void at_timer_work(struct work_struct *work)
{
	struct di5655 *d = container_of(to_delayed_work(work), struct di5655,
					at.timer_work);

	spin_lock_irq(&d->lock);
	if (d->active && !d->dead && time_after_eq(jiffies, d->at.deadline)) {
		if (d->at.state == AT_CONNECTING) {
			di5655_at_drop(d);
			at_result(d, R_NO_CARRIER);
		} else if (d->at.state == AT_DATA && d->at.plus == 3) {
			d->at.plus = 0;
			d->at.state = AT_ONLINE_COMMAND;
			/* hold received data until ATO */
			di5655_set_int(d, DI5655_INT_RX, 0);
			at_result(d, R_OK);
		}
	}
	spin_unlock_irq(&d->lock);
}

static void at_ring_work(struct work_struct *work)
{
	struct di5655 *d = container_of(to_delayed_work(work), struct di5655,
					at.ring_work);
	struct di5655_at *at = &d->at;

	spin_lock_irq(&d->lock);
	if (d->active && !d->dead && at->ringing) {
		at_result(d, R_RING);
		if (at->s[S_RINGS] < 255)
			at->s[S_RINGS]++;
		if (at->s[S_AUTO_ANSWER] &&
		    at->s[S_RINGS] >= at->s[S_AUTO_ANSWER])
			at_go_off_hook(d);
		else
			mod_delayed_work(system_wq, &at->ring_work, RING_PERIOD);
	}
	spin_unlock_irq(&d->lock);
}

void di5655_at_init(struct di5655 *d)
{
	at_defaults(d);
	INIT_DELAYED_WORK(&d->at.timer_work, at_timer_work);
	INIT_DELAYED_WORK(&d->at.ring_work, at_ring_work);
}

/* The caller has cleared d->active or set d->dead, so nothing requeues. */
void di5655_at_cancel(struct di5655 *d)
{
	cancel_delayed_work_sync(&d->at.timer_work);
	cancel_delayed_work_sync(&d->at.ring_work);
}
