/*
 * ESP32-C3 USB Serial JTAG emulation
 *
 * Copyright (c) 2023 Espressif Systems (Shanghai) Co. Ltd.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 or
 * (at your option) any later version.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/error-report.h"
#include "chardev/char-fe.h"
#include "hw/hw.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "hw/sysbus.h"
#include "hw/misc/esp32c3_jtag.h"

#define USB_SERIAL_JTAG_EP1_REG       0x00
#define USB_SERIAL_JTAG_EP1_CONF_REG  0x04
#define USB_SERIAL_JTAG_INT_RAW_REG   0x08
#define USB_SERIAL_JTAG_INT_ST_REG    0x0c
#define USB_SERIAL_JTAG_INT_ENA_REG   0x10
#define USB_SERIAL_JTAG_INT_CLR_REG   0x14

#define USB_SERIAL_JTAG_WR_DONE                  BIT(0)
#define USB_SERIAL_JTAG_SERIAL_IN_EP_DATA_FREE   BIT(1)
#define USB_SERIAL_JTAG_SERIAL_OUT_EP_DATA_AVAIL BIT(2)

#define USB_SERIAL_JTAG_SERIAL_OUT_RECV_PKT_INT  BIT(2)
#define USB_SERIAL_JTAG_SERIAL_IN_EMPTY_INT      BIT(3)

static void esp32c3_jtag_update_irq(ESP32C3UsbJtagState *s)
{
    qemu_set_irq(s->irq,
                 (s->regs[USB_SERIAL_JTAG_INT_RAW_REG / 4] &
                  s->regs[USB_SERIAL_JTAG_INT_ENA_REG / 4]) != 0);
}

static void esp32c3_jtag_flush_tx(ESP32C3UsbJtagState *s)
{
    uint8_t buffer[ESP32C3_JTAG_FIFO_SIZE];
    unsigned count = 0;

    while (!fifo8_is_empty(&s->tx_fifo)) {
        buffer[count++] = fifo8_pop(&s->tx_fifo);
    }
    if (count != 0 && qemu_chr_fe_backend_open(&s->chr)) {
        qemu_chr_fe_write_all(&s->chr, buffer, count);
    }

    /*
     * The character backend consumes a packet synchronously. Model the USB
     * host collecting it immediately and signal that the IN endpoint is free
     * for another packet.
     */
    s->regs[USB_SERIAL_JTAG_INT_RAW_REG / 4] |=
        USB_SERIAL_JTAG_SERIAL_IN_EMPTY_INT;
    esp32c3_jtag_update_irq(s);
}

static uint64_t esp32c3_jtag_read(void *opaque, hwaddr addr, unsigned int size)
{
    ESP32C3UsbJtagState *s = ESP32C3_JTAG(opaque);
    uint32_t value = 0;

    switch (addr) {
    case USB_SERIAL_JTAG_EP1_REG:
        if (!fifo8_is_empty(&s->rx_fifo)) {
            value = fifo8_pop(&s->rx_fifo);
            qemu_chr_fe_accept_input(&s->chr);
        }
        break;
    case USB_SERIAL_JTAG_EP1_CONF_REG:
        if (!fifo8_is_empty(&s->rx_fifo)) {
            value |= USB_SERIAL_JTAG_SERIAL_OUT_EP_DATA_AVAIL;
        }
        if (!fifo8_is_full(&s->tx_fifo)) {
            value |= USB_SERIAL_JTAG_SERIAL_IN_EP_DATA_FREE;
        }
        break;
    case USB_SERIAL_JTAG_INT_ST_REG:
        value = s->regs[USB_SERIAL_JTAG_INT_RAW_REG / 4] &
                s->regs[USB_SERIAL_JTAG_INT_ENA_REG / 4];
        break;
    default:
        if (addr < ESP32C3_JTAG_REGS_SIZE) {
            value = s->regs[addr / 4];
        } else {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "esp32c3_jtag: read outside register range: "
                          "0x%" HWADDR_PRIx "\n",
                          addr);
        }
        break;
    }

    return value;
}

static void esp32c3_jtag_write(void *opaque, hwaddr addr, uint64_t value, unsigned int size)
{
    ESP32C3UsbJtagState *s = ESP32C3_JTAG(opaque);

    switch (addr) {
    case USB_SERIAL_JTAG_EP1_REG:
        if (!fifo8_is_full(&s->tx_fifo)) {
            fifo8_push(&s->tx_fifo, value & 0xff);
            if (fifo8_is_full(&s->tx_fifo)) {
                esp32c3_jtag_flush_tx(s);
            }
        }
        break;
    case USB_SERIAL_JTAG_EP1_CONF_REG:
        if (value & USB_SERIAL_JTAG_WR_DONE) {
            esp32c3_jtag_flush_tx(s);
        }
        break;
    case USB_SERIAL_JTAG_INT_ENA_REG:
        s->regs[addr / 4] = value;
        esp32c3_jtag_update_irq(s);
        break;
    case USB_SERIAL_JTAG_INT_CLR_REG:
        s->regs[USB_SERIAL_JTAG_INT_RAW_REG / 4] &= ~value;
        esp32c3_jtag_update_irq(s);
        break;
    case USB_SERIAL_JTAG_INT_RAW_REG:
    case USB_SERIAL_JTAG_INT_ST_REG:
        break;
    default:
        if (addr < ESP32C3_JTAG_REGS_SIZE) {
            s->regs[addr / 4] = value;
        } else {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "esp32c3_jtag: write outside register range: "
                          "0x%" HWADDR_PRIx "\n",
                          addr);
        }
        break;
    }
}

static const MemoryRegionOps esp32c3_jtag_ops = {
    .read =  esp32c3_jtag_read,
    .write = esp32c3_jtag_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void esp32c3_jtag_reset_hold(Object *obj, ResetType type)
{
    ESP32C3UsbJtagState *s = ESP32C3_JTAG(obj);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[USB_SERIAL_JTAG_INT_RAW_REG / 4] =
        USB_SERIAL_JTAG_SERIAL_IN_EMPTY_INT;
    fifo8_reset(&s->rx_fifo);
    fifo8_reset(&s->tx_fifo);
    qemu_irq_lower(s->irq);
}

static int esp32c3_jtag_can_receive(void *opaque)
{
    ESP32C3UsbJtagState *s = ESP32C3_JTAG(opaque);
    return fifo8_num_free(&s->rx_fifo);
}

static void esp32c3_jtag_receive(void *opaque, const uint8_t *buffer, int size)
{
    ESP32C3UsbJtagState *s = ESP32C3_JTAG(opaque);

    for (int i = 0; i < size && !fifo8_is_full(&s->rx_fifo); i++) {
        fifo8_push(&s->rx_fifo, buffer[i]);
    }
    if (!fifo8_is_empty(&s->rx_fifo)) {
        s->regs[USB_SERIAL_JTAG_INT_RAW_REG / 4] |=
            USB_SERIAL_JTAG_SERIAL_OUT_RECV_PKT_INT;
        esp32c3_jtag_update_irq(s);
    }
}

static void esp32c3_jtag_realize(DeviceState *dev, Error **errp)
{
    ESP32C3UsbJtagState *s = ESP32C3_JTAG(dev);

    fifo8_create(&s->rx_fifo, ESP32C3_JTAG_FIFO_SIZE);
    fifo8_create(&s->tx_fifo, ESP32C3_JTAG_FIFO_SIZE);
    qemu_chr_fe_set_handlers(&s->chr, esp32c3_jtag_can_receive,
                             esp32c3_jtag_receive, NULL, NULL, s, NULL, true);
}

static void esp32c3_jtag_unrealize(DeviceState *dev)
{
    ESP32C3UsbJtagState *s = ESP32C3_JTAG(dev);

    qemu_chr_fe_deinit(&s->chr, false);
    fifo8_destroy(&s->rx_fifo);
    fifo8_destroy(&s->tx_fifo);
}

static void esp32c3_jtag_init(Object *obj)
{
    ESP32C3UsbJtagState *s = ESP32C3_JTAG(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &esp32c3_jtag_ops, s,
                          TYPE_ESP32C3_JTAG, ESP32C3_JTAG_REGS_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
}

static Property esp32c3_jtag_properties[] = {
    DEFINE_PROP_CHR("chardev", ESP32C3UsbJtagState, chr),
    DEFINE_PROP_END_OF_LIST(),
};

static void esp32c3_jtag_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = esp32c3_jtag_reset_hold;
    dc->realize = esp32c3_jtag_realize;
    dc->unrealize = esp32c3_jtag_unrealize;
    device_class_set_props(dc, esp32c3_jtag_properties);
}

static const TypeInfo esp32c3_jtag_info = {
    .name = TYPE_ESP32C3_JTAG,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ESP32C3UsbJtagState),
    .instance_init = esp32c3_jtag_init,
    .class_init = esp32c3_jtag_class_init
};

static void esp32c3_jtag_types(void)
{
    type_register_static(&esp32c3_jtag_info);
}

type_init(esp32c3_jtag_types)
