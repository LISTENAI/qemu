/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_GPIO_LISTENAI_GPIO_H
#define HW_GPIO_LISTENAI_GPIO_H

#include "hw/sysbus.h"

typedef struct ListenaiGPIO ListenaiGPIO;
typedef struct ListenaiGPIOCallbacks {
    void *opaque;
    void (*fail)(void *opaque, hwaddr address, unsigned size, bool write,
                 uint64_t value);
    void (*irq)(void *opaque, unsigned first_pad, bool level);
    void (*output)(void *opaque, unsigned pad, bool level);
    bool (*forced_output)(void *opaque, unsigned pad, bool *level);
    /* Push-pull drive state: -1 releases the pad, 0/1 actively drive it. */
    void (*drive)(void *opaque, unsigned pad, int level);
} ListenaiGPIOCallbacks;

typedef struct ListenaiPinmux {
    MemoryRegion io;
    uint32_t base, count, function_mask;
    uint64_t gpio_zero, gpio_one;
    bool (*pad_connected)(void *, unsigned);
    void *pad_opaque;
    uint32_t config[64], peripheral_valid[64], peripheral_level[64];
    ListenaiGPIOCallbacks callbacks;
    ListenaiGPIO *banks[8];
    unsigned bank_count;
    /* Materialize connected lazy digital inputs before observation/change. */
    void (*sync_inputs)(void *);
    void *sync_opaque;
} ListenaiPinmux;

struct ListenaiGPIO {
    MemoryRegion io;
    ListenaiPinmux *pinmux;
    uint32_t base, first_pad, inputs, pending;
    uint32_t sampled_inputs, pull_enable_reset;
    bool latch_output_inputs, disconnected_input_high;
    uint32_t input_driven, input_levels, pull_present, pull_levels, floating;
    uint32_t regs[0x78 / 4];
    ListenaiGPIOCallbacks callbacks;
    void (*observe)(void *opaque, unsigned first, uint32_t driven, uint32_t levels);
    void *observe_opaque;
};

void listenai_pinmux_refresh(ListenaiPinmux *s);
void listenai_pinmux_sync_inputs(ListenaiPinmux *s);
void listenai_pinmux_init_unmapped(ListenaiPinmux *s, unsigned count,
                                  ListenaiGPIOCallbacks callbacks);
uint32_t listenai_pinmux_config(ListenaiPinmux *s, unsigned pin);
void listenai_pinmux_configure(ListenaiPinmux *s, unsigned pin, uint32_t value);
void listenai_pinmux_init(ListenaiPinmux *s, Object *owner, const char *name,
                         hwaddr base, unsigned count,
                         ListenaiGPIOCallbacks callbacks);
void listenai_gpio_init(ListenaiGPIO *s, Object *owner, const char *name,
                       hwaddr base, unsigned first_pad, ListenaiPinmux *pinmux,
                       ListenaiGPIOCallbacks callbacks);
void listenai_gpio_input(ListenaiGPIO *s, unsigned pin, int value);
void listenai_gpio_pull(ListenaiGPIO *s, unsigned pin, int value);
void listenai_gpio_reset(ListenaiGPIO *s, uint32_t inputs);
void listenai_pinmux_reset(ListenaiPinmux *s);
void listenai_gpio_outputs_snapshot(ListenaiGPIO *s, uint32_t *driven,
                                   uint32_t *levels);
void listenai_gpio_observe(ListenaiGPIO *s,
                          void (*observe)(void *, unsigned, uint32_t, uint32_t),
                          void *opaque);
void listenai_pinmux_output(ListenaiPinmux *s, unsigned pin, unsigned function,
                           bool value);
/* Withdraw one peripheral output without changing PinMux or its saved level. */
void listenai_pinmux_release_output(ListenaiPinmux *s, unsigned pin,
                                    unsigned function);
bool listenai_pinmux_function(ListenaiPinmux *s, unsigned pin,
                             unsigned function);
#endif
