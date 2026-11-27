/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ARCS GPIO address, interrupt and pad routing. */
#include "qemu/osdep.h"
#include "hw/riscv/arcs/arcs.h"
#include "hw/irq.h"

static void gpio_fail(void *opaque, hwaddr address, unsigned size,
                      bool write, uint64_t value)
{
    arcs_soc_fail(opaque, address, size, write, value);
}
static void gpio_irq(void *opaque, unsigned first_pad, bool level)
{
    arcs_soc_irq(opaque, first_pad ? 38 : 37, level);
}
/* LS26 AON_IOMUX PB0..PB9 have their own FSEL/OEN/OUT force controls. */
static bool aon_forced_output(void *opaque, unsigned pad, bool *level)
{
    ArcsSoC *soc = opaque;
    if (pad < 32 || pad >= 42) {
        return false;
    }
    uint32_t config = soc->pinmux[1].config[pad - 32];
    if ((config & 0x016001ff) != 0x01400002) {
        return false;
    }
    *level = !!(config & (1U << 23));
    return true;
}

static void gpio_output(void *opaque, unsigned pad, bool level)
{
    ArcsSoC *soc = opaque;
    if (pad >= 12 && pad <= 15) {
        arcs_i2s_pins_changed(soc);
    }
    arcs_spi_pins_changed(soc);
    qemu_set_irq(soc->pad_out[pad], level);
}
static void input(void *opaque, int pin, int value)
{
    ArcsSoC *soc = opaque;
    listenai_gpio_input(&soc->gpio[pin / 32], pin % 32, value);
    value = !!(soc->gpio[pin / 32].inputs & (1u << (pin % 32)));
    arcs_i2s_pad_input(soc, pin, value);
    arcs_spi_pad_input(soc, pin, value);
}
static void pull(void *opaque, int pin, int value)
{
    ArcsSoC *soc = opaque;
    listenai_gpio_pull(&soc->gpio[pin / 32], pin % 32, value);
}
static void drive(void *opaque, unsigned pad, int value)
{
    ArcsSoC *soc = opaque;
    qemu_set_irq(soc->pad_drive[pad], value);
}
void arcs_gpio_outputs_snapshot(ArcsGPIO *s, uint32_t *driven, uint32_t *levels)
{
    listenai_gpio_outputs_snapshot(s, driven, levels);
}
void arcs_pinmux_output(ArcsPinmux *s, unsigned pin, unsigned function, bool value)
{
    listenai_pinmux_output(s, pin, function, value);
}
bool arcs_pinmux_function(ArcsPinmux *s, unsigned pin, unsigned function)
{
    return listenai_pinmux_function(s, pin, function);
}
void arcs_gpio_init(ArcsSoC *soc)
{
    ListenaiGPIOCallbacks callbacks = {
        .opaque = soc, .fail = gpio_fail, .irq = gpio_irq,
        .output = gpio_output, .drive = drive,
        .forced_output = aon_forced_output,
    };
    qdev_init_gpio_in_named(DEVICE(soc), input, "pad-in", 64);
    qdev_init_gpio_in_named(DEVICE(soc), pull, "pad-pull", 64);
    qdev_init_gpio_out_named(DEVICE(soc), soc->pad_out, "pad-out", 64);
    qdev_init_gpio_out_named(DEVICE(soc), soc->pad_drive, "pad-drive", 64);
    for (unsigned i = 0; i < 2; i++) {
        listenai_pinmux_init(&soc->pinmux[i], OBJECT(soc),
                            i ? "arcs-aon-pinmux" : "arcs-pinmux",
                            i ? 0x48100000 : 0x47500000, 64, callbacks);
        listenai_gpio_init(&soc->gpio[i], OBJECT(soc),
                          i ? "arcs-gpio-b" : "arcs-gpio-a",
                          0x46700000 + i * 0x100000, i * 32,
                          &soc->pinmux[0], callbacks);
    }
    soc->pinmux[1].banks[soc->pinmux[1].bank_count++] = &soc->gpio[1];
}
void arcs_gpio_reset(ArcsSoC *soc)
{
    for (unsigned i = 0; i < 2; i++) {
        listenai_pinmux_reset(&soc->pinmux[i]);
        listenai_gpio_reset(&soc->gpio[i], UINT32_MAX);
    }
}
