/*
 * QEMU model of the Creative Modem Blaster DI5655 (ESS ES2898) PCI modem.
 *
 * BAR0 (I/O ports) follows the known layout of the real card: DSP reset and
 * the IDMA window into DSP memory. No DSP code is executed.
 * BAR1 (MMIO) is an invented mailbox carrying the "phone line" byte stream.
 *
 * The phone line is one of:
 *  - no chardev: every call reaches a loopback;
 *  - chardev=X: the other end is a single peer. Opening the chardev is an
 *    incoming call and closing it hangs up; bytes are passed through as is;
 *  - chardev=X,exchange=on: X leads to scripts/exchange.py, which connects
 *    calls by number. Line signals travel in the byte stream as 0xff + letter,
 *    a data byte 0xff is doubled:
 *      to the exchange:   D<number>\n dial, A answer, H on-hook
 *      from the exchange: R ring, S ring stops, C carrier, B busy,
 *                         N call ended, I on-hook acknowledged
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/ctype.h"
#include "qemu/fifo8.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/pci/pci_device.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "chardev/char-fe.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "di5655_regs.h"

#define TYPE_DI5655 "di5655"
OBJECT_DECLARE_SIMPLE_TYPE(DI5655State, DI5655)

#define ESC             0xff
#define WIRE_SIZE       1024
#define WIRE_RESERVE    256     /* kept free of data, for line signals */

struct DI5655State {
    PCIDevice parent_obj;

    MemoryRegion io;
    MemoryRegion virt;
    CharFrontend chr;
    guint watch;

    uint16_t idma_addr;
    uint8_t ctrl;
    uint16_t dsp_mem[DI5655_DSP_WORDS];

    bool exchange;
    bool mailbox;
    bool off_hook;
    bool carrier;
    bool ring;
    bool busy;
    bool ended;             /* cleared by going on-hook */
    uint32_t line_seen;     /* di5655_line() when last compared */
    bool line_changed;
    char number[DI5655_DIAL_MAX];
    unsigned number_len;

    bool rx_escape;         /* the last byte from the exchange was 0xff */
    unsigned hangups;       /* not yet acknowledged by the exchange */

    uint32_t int_enable;
    Fifo8 rx;
    Fifo8 tx;
    Fifo8 wire;             /* encoded bytes on their way to the chardev */
};

static uint32_t di5655_status(DI5655State *s)
{
    return (fifo8_is_empty(&s->rx) ? 0 : DI5655_INT_RX) |
           (fifo8_is_empty(&s->tx) ? DI5655_INT_TX : 0) |
           (s->line_changed ? DI5655_INT_LINE : 0);
}

static void di5655_update_irq(DI5655State *s)
{
    pci_set_irq(PCI_DEVICE(s), !!(di5655_status(s) & s->int_enable));
}

static void di5655_pump(DI5655State *s);

static gboolean di5655_chr_writable(void *do_not_use, GIOCondition cond,
                                    void *opaque)
{
    DI5655State *s = opaque;

    s->watch = 0;
    di5655_pump(s);
    return G_SOURCE_REMOVE;
}

static void di5655_flush_wire(DI5655State *s)
{
    while (!fifo8_is_empty(&s->wire) && !s->watch) {
        uint32_t n;
        const uint8_t *buf = fifo8_peek_bufptr(&s->wire,
                                               fifo8_num_used(&s->wire), &n);
        int ret = qemu_chr_fe_write(&s->chr, buf, n);

        if (ret > 0) {
            fifo8_drop(&s->wire, ret);
            continue;
        }
        s->watch = qemu_chr_fe_add_watch(&s->chr, G_IO_OUT | G_IO_HUP,
                                         di5655_chr_writable, s);
        if (!s->watch) {
            fifo8_reset(&s->wire);      /* nobody is listening: drop */
        }
    }
}

/* Move bytes from the TX FIFO to the line. */
static void di5655_pump(DI5655State *s)
{
    if (!qemu_chr_fe_backend_connected(&s->chr)) {
        while (!fifo8_is_empty(&s->tx) && !fifo8_is_full(&s->rx)) {
            fifo8_push(&s->rx, fifo8_pop(&s->tx));
        }
    } else {
        do {
            while (!fifo8_is_empty(&s->tx) &&
                   fifo8_num_free(&s->wire) >= WIRE_RESERVE + 2) {
                uint8_t c = fifo8_pop(&s->tx);

                if (s->exchange && c == ESC) {
                    fifo8_push(&s->wire, ESC);
                }
                fifo8_push(&s->wire, c);
            }
            di5655_flush_wire(s);
        } while (!fifo8_is_empty(&s->tx) && !s->watch);
    }
    di5655_update_irq(s);
}

/* ---- phone line ---- */

static uint32_t di5655_line(DI5655State *s)
{
    bool plugged = !s->exchange || qemu_chr_fe_backend_open(&s->chr);

    return (s->off_hook ? DI5655_LINE_OFF_HOOK : 0) |
           (s->carrier ? DI5655_LINE_CARRIER : 0) |
           (s->ring ? DI5655_LINE_RING : 0) |
           (s->busy ? DI5655_LINE_BUSY : 0) |
           (s->ended ? DI5655_LINE_ENDED : 0) |
           (plugged ? DI5655_LINE_DIALTONE : 0);
}

/* Call after touching any line state. */
static void di5655_line_update(DI5655State *s)
{
    uint32_t line = di5655_line(s);

    if (line != s->line_seen) {
        s->line_seen = line;
        s->line_changed = true;
    }
    di5655_update_irq(s);
}

/* Returns false when the signal could not be queued. */
static bool di5655_signal(DI5655State *s, char signal)
{
    if (!qemu_chr_fe_backend_open(&s->chr) ||
        fifo8_num_free(&s->wire) < DI5655_DIAL_MAX + 3) {
        return false;
    }
    fifo8_push(&s->wire, ESC);
    fifo8_push(&s->wire, signal);
    if (signal == 'D') {
        fifo8_push_all(&s->wire, (uint8_t *)s->number, s->number_len);
        fifo8_push(&s->wire, '\n');
    }
    di5655_flush_wire(s);
    return true;
}

static void di5655_set_hook(DI5655State *s, bool off_hook)
{
    bool loopback = !qemu_chr_fe_backend_connected(&s->chr);
    bool was_connected = s->carrier;
    bool was_ringing = s->ring;

    if (off_hook == s->off_hook) {
        return;
    }
    s->off_hook = off_hook;
    s->carrier = s->ring = s->busy = s->ended = false;
    fifo8_reset(&s->rx);
    fifo8_reset(&s->tx);

    if (loopback) {
        s->carrier = off_hook;
    } else if (s->exchange) {
        if (off_hook) {
            s->ended = !di5655_signal(s, was_ringing ? 'A' : 'D');
        } else {
            s->hangups += di5655_signal(s, 'H');
        }
    } else if (off_hook) {
        s->carrier = qemu_chr_fe_backend_open(&s->chr);
    } else if (was_connected) {
        qemu_chr_fe_disconnect(&s->chr);
    }
    s->number_len = 0;
    di5655_line_update(s);
    qemu_chr_fe_accept_input(&s->chr);
}

static void di5655_exchange_signal(DI5655State *s, uint8_t signal)
{
    if (signal == 'I') {
        s->hangups -= s->hangups > 0;
        return;
    }
    if (s->hangups) {
        return;                         /* still about the previous call */
    }
    switch (signal) {
    case 'R':
        s->ring = !s->off_hook;
        break;
    case 'S':
        s->ring = false;
        break;
    case 'C':
        s->carrier = s->off_hook && !s->ended;
        break;
    case 'B':
        s->busy = s->off_hook;
        break;
    case 'N':
        s->carrier = false;
        s->ended = s->off_hook;
        break;
    }
    di5655_line_update(s);
}

static int di5655_chr_can_receive(void *opaque)
{
    DI5655State *s = opaque;

    if (s->carrier) {
        return fifo8_num_free(&s->rx);
    }
    /* Without a carrier only signals matter, unless there are none. */
    return s->exchange ? DI5655_V_FIFO_SIZE : 0;
}

static void di5655_chr_receive(void *opaque, const uint8_t *buf, int size)
{
    DI5655State *s = opaque;

    for (int i = 0; i < size; i++) {
        if (s->exchange) {
            if (!s->rx_escape && buf[i] == ESC) {
                s->rx_escape = true;
                continue;
            }
            if (s->rx_escape && buf[i] != ESC) {
                s->rx_escape = false;
                di5655_exchange_signal(s, buf[i]);
                continue;
            }
            s->rx_escape = false;
        }
        if (s->carrier && !fifo8_is_full(&s->rx)) {
            fifo8_push(&s->rx, buf[i]);
        }
    }
    di5655_update_irq(s);
}

static void di5655_chr_event(void *opaque, QEMUChrEvent event)
{
    DI5655State *s = opaque;

    if (event == CHR_EVENT_OPENED && !s->exchange) {
        s->carrier = s->off_hook && !s->ended;
        s->ring = !s->off_hook;
    } else if (event == CHR_EVENT_CLOSED) {
        s->ended = s->off_hook && (s->carrier || s->exchange);
        s->carrier = s->ring = s->busy = false;
        s->rx_escape = false;
        s->hangups = 0;
        fifo8_reset(&s->wire);
    } else if (event != CHR_EVENT_OPENED) {
        return;
    }
    di5655_line_update(s);
}

/* ---- BAR0: ES2898 I/O ports ---- */

static uint64_t di5655_io_read(void *opaque, hwaddr addr, unsigned size)
{
    DI5655State *s = opaque;
    uint16_t val;

    switch (addr) {
    case DI5655_IDMA_ADDR:
        return s->idma_addr;
    case DI5655_CTRL:
        return s->ctrl;
    case DI5655_IDMA_DATA:
        val = s->dsp_mem[s->idma_addr];
        s->idma_addr = (s->idma_addr + 1) % DI5655_DSP_WORDS;
        return val;
    default:
        qemu_log_mask(LOG_UNIMP, "di5655: unknown I/O read, offset 0x%x\n",
                      (unsigned)addr);
        return 0xffff;
    }
}

static void di5655_io_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    DI5655State *s = opaque;

    switch (addr) {
    case DI5655_IDMA_ADDR:
        s->idma_addr = val % DI5655_DSP_WORDS;
        break;
    case DI5655_CTRL:
        s->ctrl = val;
        if (val & DI5655_CTRL_RESET) {
            s->idma_addr = 0;
        }
        break;
    case DI5655_IDMA_DATA:
        s->dsp_mem[s->idma_addr] = val;
        s->idma_addr = (s->idma_addr + 1) % DI5655_DSP_WORDS;
        break;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "di5655: unknown I/O write, offset 0x%x value 0x%x\n",
                      (unsigned)addr, (unsigned)val);
    }
}

static const MemoryRegionOps di5655_io_ops = {
    .read = di5655_io_read,
    .write = di5655_io_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 2 },
    .impl = { .min_access_size = 1, .max_access_size = 2 },
};

/* ---- BAR1: virtual mailbox ---- */

static uint64_t di5655_virt_read(void *opaque, hwaddr addr, unsigned size)
{
    DI5655State *s = opaque;
    uint8_t c;

    switch (addr) {
    case DI5655_V_MAGIC:
        return DI5655_V_MAGIC_VAL;
    case DI5655_V_STATUS:
        return di5655_status(s);
    case DI5655_V_INT_ENABLE:
        return s->int_enable;
    case DI5655_V_LINE:
        return di5655_line(s);
    case DI5655_V_DATA:
        if (fifo8_is_empty(&s->rx)) {
            return 0;
        }
        c = fifo8_pop(&s->rx);
        di5655_pump(s);     /* loopback may have been waiting for room */
        qemu_chr_fe_accept_input(&s->chr);
        return DI5655_DATA_VALID | c;
    default:
        return 0;
    }
}

static void di5655_virt_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    DI5655State *s = opaque;

    switch (addr) {
    case DI5655_V_INT_ENABLE:
        s->int_enable = val & (DI5655_INT_RX | DI5655_INT_TX |
                               DI5655_INT_LINE);
        di5655_update_irq(s);
        break;
    case DI5655_V_STATUS:
        if (val & DI5655_INT_LINE) {
            s->line_changed = false;
            di5655_update_irq(s);
        }
        break;
    case DI5655_V_LINE:
        di5655_set_hook(s, val & DI5655_LINE_OFF_HOOK);
        break;
    case DI5655_V_DIAL:
        if (s->number_len < sizeof(s->number) &&
            val < 0x80 && (qemu_isdigit(val) || val == '*' || val == '#')) {
            s->number[s->number_len++] = val;
        }
        break;
    case DI5655_V_DATA:
        if (!s->carrier) {
            break;
        }
        if (fifo8_is_full(&s->tx)) {
            qemu_log_mask(LOG_GUEST_ERROR, "di5655: TX FIFO overrun\n");
            break;
        }
        fifo8_push(&s->tx, val);
        di5655_pump(s);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "di5655: bad mailbox write 0x%x\n",
                      (unsigned)addr);
    }
}

static const MemoryRegionOps di5655_virt_ops = {
    .read = di5655_virt_read,
    .write = di5655_virt_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- device ---- */

static void di5655_reset(DeviceState *dev)
{
    DI5655State *s = DI5655(dev);

    s->idma_addr = 0;
    s->ctrl = 0;
    s->int_enable = 0;
    di5655_set_hook(s, false);
    memset(s->dsp_mem, 0, sizeof(s->dsp_mem));
    fifo8_reset(&s->rx);
    fifo8_reset(&s->tx);
    di5655_update_irq(s);
}

static void di5655_realize(PCIDevice *pdev, Error **errp)
{
    DI5655State *s = DI5655(pdev);

    if (s->exchange && !qemu_chr_fe_backend_connected(&s->chr)) {
        error_setg(errp, "exchange=on needs a chardev");
        return;
    }

    pci_config_set_interrupt_pin(pdev->config, 1);      /* INTA# */

    memory_region_init_io(&s->io, OBJECT(s), &di5655_io_ops, s,
                          "di5655-io", DI5655_IO_SIZE);
    pci_register_bar(pdev, DI5655_BAR_IO, PCI_BASE_ADDRESS_SPACE_IO, &s->io);

    memory_region_init_io(&s->virt, OBJECT(s), &di5655_virt_ops, s,
                          "di5655-virt", DI5655_VIRT_SIZE);
    if (s->mailbox) {
        pci_register_bar(pdev, DI5655_BAR_VIRT, PCI_BASE_ADDRESS_SPACE_MEMORY,
                         &s->virt);
    }

    fifo8_create(&s->rx, DI5655_V_FIFO_SIZE);
    fifo8_create(&s->tx, DI5655_V_FIFO_SIZE);
    fifo8_create(&s->wire, WIRE_SIZE);
    qemu_chr_fe_set_handlers(&s->chr, di5655_chr_can_receive,
                             di5655_chr_receive, di5655_chr_event, NULL, s, NULL, true);
}

static void di5655_exit(PCIDevice *pdev)
{
    DI5655State *s = DI5655(pdev);

    g_clear_handle_id(&s->watch, g_source_remove);
    qemu_chr_fe_deinit(&s->chr, false);
    fifo8_destroy(&s->rx);
    fifo8_destroy(&s->tx);
    fifo8_destroy(&s->wire);
}

static const VMStateDescription di5655_vmstate = {
    .name = TYPE_DI5655,
    .unmigratable = 1,
};

static const Property di5655_properties[] = {
    DEFINE_PROP_CHR("chardev", DI5655State, chr),
    DEFINE_PROP_BOOL("exchange", DI5655State, exchange, false),
    /* off: only what the real card has, so nothing but the DSP window */
    DEFINE_PROP_BOOL("mailbox", DI5655State, mailbox, true),
};

static void di5655_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = di5655_realize;
    k->exit = di5655_exit;
    k->vendor_id = DI5655_VENDOR_ID;
    k->device_id = DI5655_DEVICE_ID;
    k->subsystem_vendor_id = DI5655_SUBVENDOR_ID;
    k->subsystem_id = DI5655_SUBDEVICE_ID;
    k->revision = 0x03;
    k->class_id = PCI_CLASS_COMMUNICATION_OTHER;

    dc->desc = "Creative Modem Blaster DI5655 (ESS ES2898)";
    dc->vmsd = &di5655_vmstate;
    device_class_set_legacy_reset(dc, di5655_reset);
    device_class_set_props(dc, di5655_properties);
    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);
}

static const TypeInfo di5655_info = {
    .name = TYPE_DI5655,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(DI5655State),
    .class_init = di5655_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { }
    },
};

static void di5655_register_types(void)
{
    type_register_static(&di5655_info);
}

type_init(di5655_register_types)
