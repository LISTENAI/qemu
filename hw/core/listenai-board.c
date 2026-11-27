/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Board components and connections, independent of the SoC address map. */
#include "qemu/osdep.h"
#include "hw/core/listenai-board.h"
#include "hw/block/listenai_nor.h"
#include "hw/irq.h"
#include "hw/input/quadrature.h"
#include "hw/display/serial_lcd.h"
#include "hw/display/jd79651c.h"
#include "hw/i2c/listenai_extio.h"
#include "hw/i2c/gxa574.h"
#include "hw/gpio/listenai-expander.h"
#include "hw/i2c/husb320.h"
#include "hw/i2c/fs1815.h"
#include "hw/char/listenai_modem.h"
#include "hw/audio/aw8737.h"
#include "hw/sysbus.h"
#include "hw/i2c/cst328.h"
#include "hw/i2c/cst836u.h"
#include "hw/usb/nt26.h"
#include "hw/i2c/bl6138.h"
#include "hw/i2c/sc919_touch.h"
#include "hw/i2c/axs15231e_touch.h"
#include "hw/i2c/ls8500.h"
#include "hw/sd/sdhci.h"
#include "hw/core/split-irq.h"
#include "hw/qdev-properties.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qobject/qjson.h"
#include "qobject/qnum.h"
#include "qobject/qbool.h"
#include "qobject/qlist.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"

static G_NORETURN void invalid(const char *field)
{
    error_report("Invalid board assembly field: %s", field);
    exit(1);
}

static unsigned number(QDict *dict, const char *field, unsigned maximum)
{
    uint64_t n;
    QNum *value = dict ? qobject_to(QNum, qdict_get(dict, field)) : NULL;
    if (!value || !qnum_get_try_uint(value, &n) || n > maximum) {
        invalid(field);
    }
    return n;
}

static bool boolean(QDict *dict, const char *field)
{
    QBool *value = dict ? qobject_to(QBool, qdict_get(dict, field)) : NULL;
    if (!value) { invalid(field); }
    return qbool_get_bool(value);
}

static unsigned pad(QDict *dict, const char *field, unsigned pa, unsigned pb)
{
    unsigned n = number(dict, field, 63);
    if ((n < 32 && n >= pa) || (n >= 32 && n >= 32 + pb)) { invalid(field); }
    return n;
}

static unsigned gpio_endpoint(ListenaiBoard *b, QDict *dict, const char *field, unsigned pa, unsigned pb)
{
    unsigned n = number(dict, field, 95);
    if (n < 64) { return pad(dict, field, pa, pb); }
    unsigned pin = n - 64;
    static const unsigned masks[] = {6, 0, 0x9f, 0x7f};
    if (!b->expander || (b->extio_model && !strcmp(b->extio_model, TYPE_GXA574) ?
        pin >= 8 : !(masks[pin / 8] & (1u << (pin % 8))))) { invalid(field); }
    return n;
}

void listenai_board_load(ListenaiBoard *b, const char *path, const char *chip,
                         unsigned pa_pads, unsigned pb_pads)
{
    b->nor_bytes[0] = LISTENAI_NOR_SIZE;
    g_autofree char *text = NULL;
    gsize length;
    if (!g_file_get_contents(path, &text, &length, NULL) || length > 65536) {
        invalid("file");
    }
    QObject *root = qobject_from_json(text, &error_fatal);
    QDict *dict = qobject_to(QDict, root);
    if (!dict || number(dict, "version", 1) != 1) { invalid("version"); }
    const char *model = qdict_get_try_str(dict, "chip");
    if (!model || strcmp(model, chip)) { invalid("chip"); }
    if (qdict_haskey(dict, "psram_bytes")) {
        b->psram_bytes = number(dict, "psram_bytes", 16 * 1024 * 1024);
        if (strcmp(chip, "venusa") ||
            (b->psram_bytes != 8 * 1024 * 1024 &&
             b->psram_bytes != 16 * 1024 * 1024)) {
            invalid("PSRAM geometry");
        }
    }
    b->expander = qdict_haskey(dict, "extio");
    if (b->expander) {
        QDict *p = qdict_get_qdict(dict, "extio");
        const char *id = p ? qdict_get_try_str(p, "id") : NULL;
        if (!id || !*id || strlen(id) > 64) { invalid("extio ID"); }
        b->extio_id = g_strdup(id);
        b->extio_scl = pad(p, "SCL", pa_pads, pb_pads);
        b->extio_sda = pad(p, "SDA", pa_pads, pb_pads);
        b->extio_address = number(p, "address", 0x7f);
        const char *model = qdict_get_try_str(p, "model");
        b->extio_model = g_strdup(model ? model : TYPE_LISTENAI_EXTIO);
        if (strcmp(b->extio_model, TYPE_GXA574) && strcmp(b->extio_model, TYPE_LISTENAI_EXTIO)) { invalid("GPIO expander model"); }
        if (model && !strcmp(model, TYPE_GXA574)) {
            if (b->extio_address != 0x20) { invalid("GXA574 address"); }
        } else if (b->extio_address != 0x6c && b->extio_address != 0x15) { invalid("extio address strap"); }
    }
    if (qdict_haskey(dict, "hold_reset")) {
        if (strcmp(chip, "ls2684") && strcmp(chip, "ls2663")) {
            invalid("reset chip adapter");
        }
        QDict *p = qdict_get_qdict(dict, "hold_reset");
        b->reset_key_pad = pad(p, "KEY", pa_pads, pb_pads);
        b->reset_hold_ms = number(p, "hold_ms", 60000);
        if (!b->reset_hold_ms) { invalid("hold_ms"); }
        b->reset_active_low = boolean(p, "active_low");
    }
    b->configured = true;
    if (qdict_haskey(dict, "modem")) {
        QDict *p = qdict_get_qdict(dict, "modem");
        const char *id = p ? qdict_get_try_str(p, "id") : NULL;
        if (!id || !*id || strlen(id) > 64 ||
            (strcmp(chip, "ls2684") && strcmp(chip, "ls2663"))) { invalid("modem"); }
        const char *model = qdict_get_try_str(p, "model");
        ObjectClass *klass = model ? object_class_by_name(model) : NULL;
        b->modem_usb = model && !strcmp(model, TYPE_LIERDA_NT26);
        if (!klass || (!b->modem_usb && !object_class_dynamic_cast(klass, TYPE_LISTENAI_MODEM)) ||
            object_class_is_abstract(klass)) {
            invalid("modem model");
        }
        b->modem_model = g_strdup(model);
        b->modem_id = g_strdup(id);
        if (b->modem_usb) {
            number(p, "usb", 0);
            b->modem_dtr = pad(p, "DTR", pa_pads, pb_pads);
            b->modem_pwrkey = pad(p, "PWRKEY", pa_pads, pb_pads);
            b->modem_ri = pad(p, "RI", pa_pads, pb_pads);
            b->modem_pwrkey_inverted = boolean(p, "pwrkey_inverted");
        } else {
            b->modem_tx = pad(p, "TX", pa_pads, pb_pads);
            b->modem_rx = pad(p, "RX", pa_pads, pb_pads);
            if (!((b->modem_tx == 8 && b->modem_rx == 9) ||
                  (b->modem_tx == 39 && b->modem_rx == 38))) { invalid("UART2 pad route"); }
        }
    }
    b->nor_cs1 = qdict_haskey(dict, "nor_cs1");
    if (b->nor_cs1) {
        QDict *p = qdict_get_qdict(dict, "nor_cs1");
        b->nor_cs1_pad = pad(p, "CS", pa_pads, pb_pads);
        if (strcmp(chip, "ls2684") && strcmp(chip, "ls2663")) {
            invalid("secondary NOR chip adapter");
        }
    }
    if (b->nor_cs1) { b->nor_bytes[1] = LISTENAI_NOR_SIZE; }
    if (qdict_haskey(dict, "nor")) {
        QList *chips = qdict_get_qlist(dict, "nor");
        const QListEntry *entry;
        memset(b->nor_bytes, 0, sizeof(b->nor_bytes));
        QLIST_FOREACH_ENTRY(chips, entry) {
            QDict *p = qobject_to(QDict, qlist_entry_obj(entry));
            unsigned cs = number(p, "chip_select", 1);
            uint32_t size = number(p, "capacity_bytes", LISTENAI_NOR_SIZE);
            if (b->nor_bytes[cs] || size < 65536 || (size & (size - 1)) ||
                (cs && !strcmp(chip, "venusa"))) { invalid("NOR geometry"); }
            if (qdict_haskey(p, "part")) {
                const char *part = qdict_get_try_str(p, "part");
                if (!part || strcmp(part, "xm25qh128c") || size != LISTENAI_NOR_SIZE) {
                    invalid("NOR part");
                }
                b->nor_xm25qh128c[cs] = true;
            }
            b->nor_bytes[cs] = size;
        }
        if (!b->nor_bytes[0]) { invalid("missing primary NOR"); }
        b->nor_cs1 = b->nor_bytes[1] != 0;
        if (!qdict_haskey(dict, "nor_cs1")) {
            b->nor_cs1_pad = 11; /* Legacy assembly plans used PA11. */
        }
    }
    b->ls8500 = qdict_haskey(dict, "ls8500");
    if (b->ls8500) {
        if (strcmp(chip, "ls2684") && strcmp(chip, "ls2663")) { invalid("LS8500 chip adapter"); }
        QDict *p = qdict_get_qdict(dict, "ls8500");
        const char *id = qdict_get_try_str(p, "id");
        if (!id || !*id) { invalid("LS8500 device ID"); }
        b->ls8500_id = g_strdup(id);
        b->ls8500_scl = pad(p, "SCL", pa_pads, pb_pads);
        b->ls8500_sda = pad(p, "SDA", pa_pads, pb_pads);
        b->ls8500_irq = pad(p, "INT", pa_pads, pb_pads);
    }
    b->fs1815 = qdict_haskey(dict, "fs1815");
    if (b->fs1815) {
        if (strcmp(chip, "ls2684") && strcmp(chip, "ls2663")) { invalid("FS1815 chip adapter"); }
        QDict *p = qdict_get_qdict(dict, "fs1815");
        const char *id = qdict_get_try_str(p, "id");
        if (!id || !*id) { invalid("FS1815 device ID"); }
        b->fs1815_id = g_strdup(id);
        b->fs1815_scl = pad(p, "SCL", pa_pads, pb_pads);
        b->fs1815_sda = pad(p, "SDA", pa_pads, pb_pads);
        if (qdict_haskey(dict, "amplifier")) { invalid("duplicate amplifier"); }
    }
    b->typec = qdict_haskey(dict, "typec");
    if (b->typec) {
        QDict *p = qdict_get_qdict(dict, "typec");
        b->typec_scl = pad(p, "SCL", pa_pads, pb_pads);
        b->typec_sda = pad(p, "SDA", pa_pads, pb_pads);
        b->typec_address = number(p, "address", 0x7f);
        if (b->typec_address != 0x31 && b->typec_address != 0x21) { invalid("HUSB320 address strap"); }
        b->typec_host = boolean(p, "usb_host");
        b->typec_irq = qdict_haskey(p, "INT_N") ? gpio_endpoint(b, p, "INT_N", pa_pads, pb_pads) : UINT_MAX;
        b->typec_id_pin = qdict_haskey(p, "ID") ? gpio_endpoint(b, p, "ID", pa_pads, pb_pads) : UINT_MAX;
    }
    b->panel = qdict_haskey(dict, "panel");
    b->camera = qdict_haskey(dict, "camera");
    b->sd = qdict_haskey(dict, "sd");
    b->amplifier = qdict_haskey(dict, "amplifier");
    if (b->panel) {
        QDict *p = qdict_get_qdict(dict, "panel");
        const char *controller = qdict_get_try_str(p, "model");
        if (controller && strcmp(controller, TYPE_ST7789) && strcmp(controller, TYPE_JD9853) && strcmp(controller, TYPE_SC919) && strcmp(controller, TYPE_AXS15231E) && strcmp(controller, TYPE_JD79651C)) {
            invalid("display controller model");
        }
        b->epaper = controller && !strcmp(controller, TYPE_JD79651C);
        b->panel_otp_luts = g_strdup(qdict_get_try_str(p, "otp_luts"));
        b->lcd_jd9853 = controller && !strcmp(controller, TYPE_JD9853);
        b->lcd_axs = controller && !strcmp(controller, TYPE_AXS15231E);
        b->lcd_boot_te = qdict_haskey(p, "boot_te") && boolean(p, "boot_te");
        if (qdict_haskey(p, "boot_te") && !b->lcd_axs) { invalid("boot_te requires AXS15231E"); }
        b->lcd_qspi = b->lcd_axs || (controller && !strcmp(controller, "sc919"));
        b->panel_id = g_strdup(qdict_get_try_str(p, "id"));
        b->panel_controller_id = g_strdup(qdict_get_try_str(p, "controller_id"));
        b->backlight_id = g_strdup(qdict_get_try_str(p, "backlight_id"));
        /* Older checked assembly plans lack IDs and remain runnable. They
         * report observation unavailable rather than inventing device IDs. */
        const char *ids[] = {b->panel_id, b->panel_controller_id, b->backlight_id};
        for (unsigned i = 0; i < ARRAY_SIZE(ids); i++) {
            if (ids[i] && (!*ids[i] || strlen(ids[i]) > 64)) { invalid("display device ID"); }
        }
        QDict *pins = p ? qdict_get_qdict(p, "pads") : NULL;
        b->lcd_sck = pad(pins, "SCK", pa_pads, pb_pads);
        if (b->lcd_qspi) {
            for (unsigned i = 0; i < 4; i++) {
                char name[] = {'D', '0' + i, 0};
                b->lcd_data[i] = pad(pins, name, pa_pads, pb_pads);
            }
        } else {
            b->lcd_sdi = pad(pins, "SDI", pa_pads, pb_pads);
            b->lcd_dc = gpio_endpoint(b, pins, "DC", pa_pads, pb_pads);
        }
        b->lcd_cs = gpio_endpoint(b, pins, "CS", pa_pads, pb_pads);
        bool optional_controls = !b->epaper && !b->lcd_qspi;
        b->lcd_reset = optional_controls && !qdict_haskey(pins, "RESET") ? UINT_MAX :
            gpio_endpoint(b, pins, "RESET", pa_pads, pb_pads);
        b->lcd_te = b->epaper ? gpio_endpoint(b, pins, "BUSY", pa_pads, pb_pads) :
            optional_controls && !qdict_haskey(pins, "TE") ? UINT_MAX :
            pad(pins, "TE", pa_pads, pb_pads);
        b->lcd_width = number(p, "width", b->lcd_axs ? 180 : 240);
        b->lcd_height = number(p, "height", b->lcd_axs ? 720 : 320);
        b->lcd_x = number(p, "x_offset", b->lcd_axs ? 179 : 239); b->lcd_y = number(p, "y_offset", b->lcd_axs ? 719 : 319);
        b->lcd_rotation = number(p, "rotation", 270);
        if (!b->lcd_width || !b->lcd_height || b->lcd_rotation % 90 ||
            b->lcd_x + b->lcd_width > (b->epaper ? 176 : b->lcd_axs ? 180 : 240) ||
            b->lcd_y + b->lcd_height > (b->epaper ? 296 : b->lcd_axs ? 720 : 320)) {
            invalid("panel viewport");
        }
        if (b->epaper) {
            if (qdict_haskey(p, "backlight_pad") || b->backlight_id || qdict_haskey(p, "inverted")) {
                invalid("electronic-paper backlight or inversion");
            }
            b->backlight_pad = UINT_MAX;
        } else {
            b->lcd_inverted = boolean(p, "inverted");
            b->backlight_pad = gpio_endpoint(b, p, "backlight_pad", pa_pads, pb_pads);
            b->backlight_active = number(p, "backlight_active", 1);
        }
    }
    if (b->camera) {
        QDict *p = qdict_get_qdict(dict, "camera");
        if (!p) { invalid("camera object"); }
        const char *model = qdict_get_try_str(p, "model");
        if (model && strcmp(model, "gc0328") && strcmp(model, "bf3901") && strcmp(model, "ov2659")) { invalid("camera model"); }
        b->camera_ov2659 = model && !strcmp(model, "ov2659");
        if (b->camera_ov2659 && !strcmp(chip, "venusa")) { invalid("OV2659 chip adapter"); }
        b->camera_bf3901 = model && !strcmp(model, "bf3901");
        QDict *pins = p ? qdict_get_qdict(p, "pads") : NULL;
        static const char *names[] = {"SCL", "SDA", "MCLK", "PCLK", "HSYNC",
            "VSYNC", "D0", "D1", "D2", "D3", "D4", "D5", "D6", "D7"};
        for (unsigned i = 0; i < ARRAY_SIZE(names); i++) {
            if (b->camera_bf3901 && (i == LISTENAI_CAM_HSYNC || i > LISTENAI_CAM_D0)) {
                b->camera_pads[i] = UINT_MAX;
            } else { b->camera_pads[i] = pad(pins, names[i], pa_pads, pb_pads); }
        }
        b->camera_pads[LISTENAI_CAM_RESET] = qdict_haskey(pins, "RESET") ? gpio_endpoint(b, pins, "RESET", pa_pads, pb_pads) : UINT_MAX;
        b->camera_pads[LISTENAI_CAM_PWDN] = qdict_haskey(pins, "PWDN") ? gpio_endpoint(b, pins, "PWDN", pa_pads, pb_pads) : UINT_MAX;
        if (qdict_haskey(p, "pwdn_strap")) {
            if (!b->camera_ov2659 || b->camera_pads[LISTENAI_CAM_PWDN] != UINT_MAX) {
                invalid("camera PWDN strap");
            }
            b->camera_pwdn_strap = boolean(p, "pwdn_strap");
        }
    }
    if (b->amplifier) {
        QDict *p = qdict_get_qdict(dict, "amplifier");
        b->amplifier_fixed = qdict_haskey(p, "enabled");
        if (b->amplifier_fixed) {
            if (qdict_haskey(p, "pad") || qdict_haskey(p, "active_level") ||
                qdict_haskey(p, "model")) { invalid("fixed amplifier enable"); }
            b->amplifier_enabled = boolean(p, "enabled");
            b->amplifier_pad = UINT_MAX;
        } else {
            b->amplifier_pad = gpio_endpoint(b, p, "pad", pa_pads, pb_pads);
            b->amplifier_active = number(p, "active_level", 1);
        }
        const char *model = qdict_get_try_str(p, "model");
        if (model) {
            if (strcmp(model, TYPE_AW8737) ||
                (strcmp(chip, "ls2684") && strcmp(chip, "ls2663"))) {
                invalid("amplifier model or chip adapter");
            }
            b->aw8737 = true;
            const char *id = qdict_get_try_str(p, "id");
            if (!id || !*id) { invalid("AW8737A device ID"); }
            b->aw8737_id = g_strdup(id);
        }
    }
    if (b->sd) {
        QDict *p = qdict_get_qdict(dict, "sd");
        QDict *pins = p ? qdict_get_qdict(p, "pads") : NULL;
        b->sd_detect = qdict_haskey(p, "card_detect") && boolean(p, "card_detect");
        b->sd_external_detect = qdict_haskey(p, "detect_endpoint");
        if (b->sd_external_detect) {
            b->sd_detect_endpoint = gpio_endpoint(b, p, "detect_endpoint", pa_pads, pb_pads);
            b->sd_detect_active = number(p, "detect_active_level", 1);
        }
        static const char *names[] = {"CLK", "CMD", "DAT0", "DAT1", "DAT2", "DAT3"};
        unsigned width = qdict_haskey(p, "bus_width") ? number(p, "bus_width", 4) : 4;
        if ((width != 1 && width != 4) || !pins) { invalid("SD bus width"); }
        b->sd_single_lane = width == 1;
        for (unsigned i = 0; i < ARRAY_SIZE(names); i++) {
            if (i < width + 2) {
                pad(pins, names[i], pa_pads, pb_pads);
            } else if (qdict_haskey(pins, names[i])) {
                invalid("unwired SD data lane");
            }
        }
    }
    if (qdict_haskey(dict, "pwm_leds")) {
        if (strcmp(chip, "ls2684") && strcmp(chip, "ls2663")) { invalid("PWM LED chip adapter"); }
        QList *list = qdict_get_qlist(dict, "pwm_leds");
        const QListEntry *entry;
        QLIST_FOREACH_ENTRY(list, entry) {
            QDict *p = qobject_to(QDict, qlist_entry_obj(entry));
            const char *id = p ? qdict_get_try_str(p, "id") : NULL;
            if (!id || !*id || b->pwm_led_count == 8) { invalid("PWM LED identity/count"); }
            unsigned pin = pad(p, "pad", pa_pads, pb_pads);
            if (pin != 0 && pin != 1 && pin != 21) { invalid("PWM LED pad route"); }
            for (unsigned i = 0; i < b->pwm_led_count; i++) {
                if (!strcmp(id, b->pwm_leds[i].id)) { invalid("duplicate PWM LED"); }
            }
            unsigned i = b->pwm_led_count++;
            b->pwm_leds[i].id = g_strdup(id); b->pwm_leds[i].pad = pin;
            b->pwm_leds[i].active = number(p, "active_level", 1);
        }
    }
    b->touch = qdict_haskey(dict, "touch");
    if (b->touch) {
        QDict *p = qdict_get_qdict(dict, "touch");
        const char *model = qdict_get_try_str(p, "model");
        if (model && strcmp(model, "cst328") && strcmp(model, "sc919-touch-v1") && strcmp(model, TYPE_AXS15231E_TOUCH) && strcmp(model, TYPE_BL6138) && strcmp(model, TYPE_CST836U)) { invalid("touch model"); }
        b->touch_sc919 = model && !strcmp(model, "sc919-touch-v1");
        b->touch_bl6138 = model && !strcmp(model, TYPE_BL6138);
        b->touch_axs = model && !strcmp(model, TYPE_AXS15231E_TOUCH);
        b->touch_cst836u = model && !strcmp(model, TYPE_CST836U);
        if (b->touch_cst836u) {
            b->touch_address = qdict_haskey(p, "address") ? number(p, "address", 0x77) : 0x15;
            if (b->touch_address < 8) { invalid("touch address"); }
            b->touch_chip_type = qdict_haskey(p, "chip_type") ? number(p, "chip_type", 65535) : UINT_MAX;
            b->touch_reset = qdict_haskey(p, "RESET") ? pad(p, "RESET", pa_pads, pb_pads) : UINT_MAX;
        }
        if (b->touch_axs || b->touch_cst836u) {
            b->touch_width = number(p, "width", 4096);
            b->touch_height = number(p, "height", 4096);
            if (!b->touch_width || !b->touch_height) { invalid("touch dimensions"); }
        }
        if (b->touch_sc919 || b->touch_axs || b->touch_bl6138) { b->touch_reset = pad(p, "RESET", pa_pads, pb_pads); }
        b->touch_scl = pad(p, "SCL", pa_pads, pb_pads);
        b->touch_sda = pad(p, "SDA", pa_pads, pb_pads);
        b->touch_irq = pad(p, "INT", pa_pads, pb_pads);
    }
    b->keypad = qdict_haskey(dict, "keypad");
    if (b->keypad) {
        QDict *p = qdict_get_qdict(dict, "keypad");
        b->keypad_channel = number(p, "channel", 15);
        b->keypad_supply_uv = number(p, "supply_uv", 5000000);
        b->keypad_pull_up_ohms = number(p, "pull_up_ohms", 1000000);
        if (!b->keypad_supply_uv || !b->keypad_pull_up_ohms) { invalid("keypad supply/pull-up"); }
    }
    QList *pulls = qdict_get_qlist(dict, "pulls");
    const QListEntry *pull_entry;
    if (pulls) {
        QLIST_FOREACH_ENTRY(pulls, pull_entry) {
            QDict *p = qobject_to(QDict, qlist_entry_obj(pull_entry));
            unsigned n = gpio_endpoint(b, p, "pad", pa_pads, pb_pads);
            b->pull_mask |= UINT64_C(1) << n;
            if (boolean(p, "level")) { b->pull_levels |= UINT64_C(1) << n; }
        }
    }
    QList *buttons = qdict_get_qlist(dict, "buttons");
    if (!buttons || qlist_size(buttons) > LISTENAI_BOARD_BUTTONS) { invalid("buttons"); }
    const QListEntry *entry;
    QLIST_FOREACH_ENTRY(buttons, entry) {
        QDict *p = qobject_to(QDict, qlist_entry_obj(entry));
        const char *id = p ? qdict_get_try_str(p, "id") : NULL;
        if (!id || !*id || strlen(id) > 64) { invalid("button ID"); }
        ListenaiBoardButton *button = &b->buttons[b->button_count++];
        button->id = g_strdup(id);
        button->pad = gpio_endpoint(b, p, "pad", pa_pads, pb_pads);
        button->analog = qdict_haskey(p, "resistance_ohms");
        if (button->analog) {
            if (!b->keypad) { invalid("button ADC receiver"); }
            button->resistance_ohms = number(p, "resistance_ohms", 1000000);
            if (qdict_haskey(p, "diode_drop_uv")) {
                button->diode_drop_uv = number(p, "diode_drop_uv", b->keypad_supply_uv);
                if (button->diode_drop_uv && button->resistance_ohms) {
                    invalid("diode keypad branch with series resistance");
                }
            }
        }
        button->pressed_level = number(p, "pressed_level", 1);
        button->released_level = number(p, "released_level", 1);
        if (button->pressed_level == button->released_level) { invalid("button polarity"); }
    }
    if (b->reset_hold_ms) {
        bool connected = false;
        for (unsigned i = 0; i < b->button_count; i++) {
            connected |= !b->buttons[i].analog && b->buttons[i].pad == b->reset_key_pad;
        }
        if (!connected) { invalid("reset key button"); }
    }
    QList *rotaries = qdict_get_qlist(dict, "rotaries");
    if (rotaries) {
        if (qlist_size(rotaries) > ARRAY_SIZE(b->rotaries)) { invalid("rotaries"); }
        QLIST_FOREACH_ENTRY(rotaries, entry) {
            QDict *p = qobject_to(QDict, qlist_entry_obj(entry));
            const char *id = p ? qdict_get_try_str(p, "id") : NULL;
            if (!id || !*id || strlen(id) > 64) { invalid("rotary ID"); }
            typeof(b->rotaries[0]) *r = &b->rotaries[b->rotary_count++];
            r->id = g_strdup(id);
            r->a = pad(p, "A", pa_pads, pb_pads);
            r->b = pad(p, "B", pa_pads, pb_pads);
            r->edges_per_detent = number(p, "edges_per_detent", 4);
            if (r->a == r->b || (r->edges_per_detent != 2 && r->edges_per_detent != 4)) {
                invalid("rotary geometry");
            }
        }
    }
    qobject_unref(root);
}

static SSIBus *panel_bus(void *opaque)
{
    typeof(((ListenaiBoard *)0)->spi_routes[0]) *route = opaque;
    ListenaiBoard *b = route->board;
    ListenaiSPI *spi = route->spi;
    /* CS/DC/RESET are actual digital nets and may be driven as GPIO. */
    return route->selected(route->opaque, LISTENAI_SPI_CLOCK, b->lcd_sck) &&
           route->selected(route->opaque, LISTENAI_SPI_MOSI, b->lcd_sdi)
        ? b->panel_bus : spi->bus;
}

void listenai_board_attach_spi(ListenaiBoard *b, DeviceState *soc,
                              DeviceState *panel, ListenaiSPI **controllers,
                              void **opaque, unsigned count,
                              bool (*selected)(void *, unsigned, unsigned))
{
    assert(count <= ARRAY_SIZE(b->spi_routes));
    b->panel_bus = ssi_create_bus(soc, "board-lcd-spi");
    ssi_realize_and_unref(panel, b->panel_bus, &error_fatal);
    for (unsigned i = 0; i < count; i++) {
        b->spi_routes[i].board = b;
        b->spi_routes[i].spi = controllers[i];
        b->spi_routes[i].opaque = opaque[i];
        b->spi_routes[i].selected = selected;
        controllers[i]->board_bus = panel_bus;
        controllers[i]->board_opaque = &b->spi_routes[i];
    }
}

void listenai_board_connect_pad(DeviceState *soc, unsigned pad, qemu_irq input)
{
    qemu_irq previous = qdev_get_gpio_out_connector(DEVICE(soc), "pad-out", pad);
    if (previous) {
        DeviceState *split = qdev_new(TYPE_SPLIT_IRQ);
        qdev_prop_set_uint16(split, "num-lines", 2);
        qdev_realize_and_unref(split, NULL, &error_fatal);
        qdev_connect_gpio_out(split, 0, previous);
        qdev_connect_gpio_out(split, 1, input);
        input = qdev_get_gpio_in(split, 0);
    }
    qdev_connect_gpio_out_named(DEVICE(soc), "pad-out", pad, input);
}

void listenai_board_cleanup(ListenaiBoard *b)
{
    g_free(b->modem_id);
    g_free(b->modem_model);
    listenai_signal_trace_destroy(&b->signal_trace);
    for (unsigned i = 0; i < b->button_count; i++) { g_free(b->buttons[i].id); }
    for (unsigned i = 0; i < b->rotary_count; i++) { g_free(b->rotaries[i].id); }
    for (unsigned i = 0; i < b->pwm_led_count; i++) { g_free(b->pwm_leds[i].id); }
    g_free(b->fs1815_id);
    g_free(b->aw8737_id);
    g_free(b->extio_id);
    g_free(b->extio_model);
    g_free(b->ls8500_id);
    g_free(b->panel_id); g_free(b->panel_controller_id); g_free(b->backlight_id);
    g_free(b->panel_otp_luts);
}

void listenai_board_attach_modem(ListenaiBoard *b, Object *owner, DeviceState *soc, BusState *usb)
{
    if (!b->modem_id) { return; }
    b->modem_device = qdev_new(b->modem_model);
    object_property_add_child(owner, "modem", OBJECT(b->modem_device));
    if (b->modem_usb) {
        qdev_prop_set_string(b->modem_device, "port", "1");
        qdev_realize_and_unref(b->modem_device, usb, &error_fatal);
        qemu_irq key = qdev_get_gpio_in_named(b->modem_device, "pwrkey", 0);
        listenai_board_connect_pad(soc, b->modem_pwrkey,
                                   b->modem_pwrkey_inverted ? qemu_irq_invert(key) : key);
        listenai_board_connect_pad(soc, b->modem_dtr,
                                   qdev_get_gpio_in_named(b->modem_device, "dtr", 0));
        qdev_connect_gpio_out_named(b->modem_device, "ri", 0,
                                    qdev_get_gpio_in_named(soc, "pad-in", b->modem_ri));
        object_property_add_alias(owner, "x-lisem-nt26-control", OBJECT(b->modem_device), "run-control");
    } else {
        qdev_prop_set_bit(b->modem_device, "host-network",
                         !g_strcmp0(getenv("LISEM_MODEM_NETWORK"), "1"));
        qdev_realize_and_unref(b->modem_device, NULL, &error_fatal);
        b->modem_uart = listenai_modem_uart(b->modem_device);
        object_property_add_alias(owner, "x-lisem-modem-sim-present", OBJECT(b->modem_device), "sim-present");
    }
    object_property_add_alias(owner, "x-lisem-modem-status", OBJECT(b->modem_device), "status");
}

QDict *listenai_board_display_snapshot(ListenaiBoard *b)
{
    QDict *result = qdict_new(), *displays = qdict_new();
    bool available = !b->panel || (b->panel_device && b->panel_id &&
                                  b->panel_controller_id && (b->epaper || b->backlight_id));
    qdict_put_bool(result, "available", available);
    qdict_put_int(result, "sampled_virtual_ns", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    qdict_put_obj(result, "displays", QOBJECT(displays));
    if (!available) {
        qdict_put_str(result, "reason", "Display device IDs or model are unavailable");
    } else if (b->panel) {
        QDict *panel = b->epaper ? jd79651c_display_state(b->panel_device)
                                 : serial_lcd_display_state(b->panel_device);
        QDict *light = qdict_new();
        qdict_put_bool(panel, "available", true);
        qdict_put_str(panel, "controller_id", b->panel_controller_id);
        if (b->epaper) {
            qdict_put_bool(light, "available", false);
            qdict_put_str(light, "reason", "Reflective panel has no backlight");
        } else {
            qdict_put_str(light, "device_id", b->backlight_id);
            qdict_put_bool(light, "available", true);
            qdict_put_str(light, "unit", "ratio");
            qdict_put_obj(light, "drive_duty", qobject_ref(qdict_get(panel, "drive_duty")));
            qdict_put_obj(light, "effective_duty", qobject_ref(qdict_get(panel, "effective_duty")));
            qdict_del(panel, "drive_duty"); qdict_del(panel, "effective_duty");
        }
        qdict_put_obj(panel, "backlight", QOBJECT(light));
        qdict_put_obj(displays, b->panel_id, QOBJECT(panel));
    }
    return result;
}

static void display_observer_get(Object *obj, Visitor *visitor, const char *name,
                                 void *opaque, Error **errp)
{
    QDict *state = listenai_board_display_snapshot(opaque);
    GString *json = qobject_to_json(QOBJECT(state));
    char *text = json->str;
    visit_type_str(visitor, name, &text, errp);
    g_string_free(json, true); qobject_unref(state);
}

void listenai_board_display_observer_init(ListenaiBoard *b, Object *owner)
{
    object_property_add(owner, "x-lisem-display-status", "str", display_observer_get,
                        NULL, NULL, b);
}

void listenai_board_attach_typec(ListenaiBoard *b, Object *owner, DeviceState *soc, I2CBus *bus)
{
    if (!b->typec) { return; }
    DeviceState *dev = qdev_new(TYPE_HUSB320_BA);
    b->typec_device = dev;
    object_property_add_child(owner, "typec", OBJECT(dev));
    qdev_prop_set_uint8(dev, "address", b->typec_address);
    qdev_realize_and_unref(dev, BUS(bus), &error_fatal);
    if (b->typec_irq != UINT_MAX) {
        qdev_connect_gpio_out_named(dev, "int-n", 0, b->typec_irq < 64 ?
            qdev_get_gpio_in_named(soc, "pad-in", b->typec_irq) :
            qdev_get_gpio_in_named(b->extio, "pin-in", b->typec_irq - 64));
    }
    if (b->typec_id_pin != UINT_MAX) {
        qdev_connect_gpio_out_named(dev, "id", 0, b->typec_id_pin < 64 ?
            qdev_get_gpio_in_named(soc, "pad-in", b->typec_id_pin) :
            qdev_get_gpio_in_named(b->extio, "pin-in", b->typec_id_pin - 64));
    }
    if (b->typec_host) {
        qdev_connect_gpio_out_named(soc, "usb-host-connected", 0,
            qdev_get_gpio_in_named(dev, "host-connected", 0));
    }
}

DeviceState *listenai_board_panel_new(ListenaiBoard *b, Object *owner)
{
    DeviceState *panel = qdev_new(b->epaper ? TYPE_JD79651C : (b->lcd_axs ? TYPE_AXS15231E : b->lcd_qspi ? TYPE_SC919 : b->lcd_jd9853 ? TYPE_JD9853 : TYPE_ST7789));
    b->panel_device = panel;
    object_property_add_child(owner, "screen", OBJECT(panel));
    if (b->lcd_axs) { qdev_prop_set_bit(panel, "boot-te", b->lcd_boot_te); }
    qdev_prop_set_uint32(panel, "width", b->lcd_width);
    qdev_prop_set_uint32(panel, "height", b->lcd_height);
    qdev_prop_set_uint32(panel, "x-offset", b->lcd_x);
    qdev_prop_set_uint32(panel, "y-offset", b->lcd_y);
    qdev_prop_set_uint32(panel, "rotation", b->lcd_rotation);
    if (b->epaper) {
        if (b->panel_otp_luts) { qdev_prop_set_string(panel, "otp-luts", b->panel_otp_luts); }
    } else { qdev_prop_set_bit(panel, "panel-inverted", b->lcd_inverted); }
    return panel;
}

uint32_t listenai_board_keypad_voltage(ListenaiBoard *b)
{
    unsigned clamp_uv = b->keypad_supply_uv;
    double load = 1.0;
    for (unsigned i = 0; i < b->button_count; i++) {
        if (b->buttons[i].analog && b->buttons[i].pressed) {
            unsigned resistance = b->buttons[i].resistance_ohms;
            if (!resistance) {
                clamp_uv = MIN(clamp_uv, b->buttons[i].diode_drop_uv);
            } else {
                load += (double)b->keypad_pull_up_ohms / resistance;
            }
        }
    }
    return MIN(clamp_uv, b->keypad_supply_uv / load);
}

void listenai_board_panel_wire(ListenaiBoard *b, DeviceState *soc, DeviceState *panel)
{
    listenai_board_connect_gpio(b, soc, b->lcd_cs, qdev_get_gpio_in_named(panel, SSI_GPIO_CS, 0));
    if (!b->lcd_qspi) { listenai_board_connect_gpio(b, soc, b->lcd_dc, qdev_get_gpio_in(panel, 0)); }
    if (b->lcd_reset != UINT_MAX) {
        listenai_board_connect_gpio(b, soc, b->lcd_reset, qdev_get_gpio_in(panel, 1));
    }
    if (b->lcd_te != UINT_MAX) {
        qdev_connect_gpio_out_named(panel, b->epaper ? "busy-n" : "te", 0,
            b->lcd_te < 64 ? qdev_get_gpio_in_named(soc, "pad-in", b->lcd_te) :
                            qdev_get_gpio_in_named(b->extio, "pin-in", b->lcd_te - 64));
    }
}

void listenai_board_camera_wire(ListenaiBoard *b, DeviceState *soc, DeviceState *sensor)
{
    static const unsigned controls[] = {LISTENAI_CAM_RESET, LISTENAI_CAM_PWDN};
    for (unsigned i = 0; i < ARRAY_SIZE(controls); i++) {
        unsigned pad = b->camera_pads[controls[i]];
        if (pad != UINT_MAX) {
            listenai_board_connect_gpio(b, soc, pad, qdev_get_gpio_in_named(sensor, "control", i));
        } else if (controls[i] == LISTENAI_CAM_PWDN && b->camera_ov2659) {
            qemu_set_irq(qdev_get_gpio_in_named(sensor, "control", i), b->camera_pwdn_strap);
        }
    }
}

void listenai_board_attach_extio(ListenaiBoard *b, Object *owner, I2CBus *bus)
{
    if (!b->expander) { return; }
    const char *type = b->extio_model && !strcmp(b->extio_model, TYPE_GXA574)
        ? TYPE_GXA574 : TYPE_LISTENAI_EXTIO;
    I2CSlave *dev = i2c_slave_new(type, b->extio_address);
    b->extio = DEVICE(dev);
    object_property_add_child(owner, "extio", OBJECT(dev));
    i2c_slave_realize_and_unref(dev, bus, &error_fatal);
}

void listenai_board_connect_gpio(ListenaiBoard *b, DeviceState *soc, unsigned endpoint, qemu_irq input)
{
    if (endpoint < 64) { listenai_board_connect_pad(soc, endpoint, input); return; }
    assert(b->extio);
    unsigned pin = endpoint - 64;
    qemu_irq previous = qdev_get_gpio_out_connector(b->extio, "pin-out", pin);
    if (previous) {
        DeviceState *split = qdev_new(TYPE_SPLIT_IRQ);
        qdev_prop_set_uint16(split, "num-lines", 2);
        qdev_realize_and_unref(split, NULL, &error_fatal);
        qdev_connect_gpio_out(split, 0, previous); qdev_connect_gpio_out(split, 1, input);
        input = qdev_get_gpio_in(split, 0);
    }
    qdev_connect_gpio_out_named(b->extio, "pin-out", pin, input);
}

void listenai_board_attach_aw8737(ListenaiBoard *b, Object *owner, DeviceState *soc)
{
    if (!b->aw8737) { return; }
    DeviceState *dev = qdev_new(TYPE_AW8737);
    object_property_add_child(owner, "aw8737", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    b->aw8737_device = dev;
    listenai_board_connect_gpio(b, soc, b->amplifier_pad,
                               qdev_get_gpio_in_named(dev, "shdn", 0));
}

void listenai_board_gpio_input(ListenaiBoard *b, DeviceState *soc, unsigned endpoint, bool level)
{
    if (b->hold_reset && endpoint == b->reset_key_pad) {
        /* Chip reset reapplies pulls before held buttons. The external circuit
         * observes the physical contact, not those transient routing updates. */
        for (unsigned i = 0; i < b->button_count; i++) {
            ListenaiBoardButton *key = &b->buttons[i];
            if (!key->analog && key->pad == endpoint) {
                qemu_set_irq(qdev_get_gpio_in(b->hold_reset, 0),
                             key->pressed ? key->pressed_level : key->released_level);
                break;
            }
        }
    }
    assert(endpoint < 64 || b->extio);
    qemu_set_irq(endpoint < 64 ? qdev_get_gpio_in_named(soc, "pad-in", endpoint) :
                 qdev_get_gpio_in_named(b->extio, "pin-in", endpoint - 64), level);
}

QDict *listenai_board_devices_snapshot(ListenaiBoard *b)
{
    QDict *devices = qdict_new();
    if (b->modem_device) {
        qdict_put_obj(devices, b->modem_id,
                      QOBJECT(b->modem_usb ? nt26_snapshot(b->modem_device) : listenai_modem_snapshot(b->modem_device)));
    }
    if (b->aw8737_device) {
        qdict_put_obj(devices, b->aw8737_id,
                      QOBJECT(aw8737_snapshot(b->aw8737_device)));
    }
    if (b->ls8500_device) {
        qdict_put_obj(devices, b->ls8500_id, QOBJECT(ls8500_snapshot(b->ls8500_device)));
    }
    for (unsigned i = 0; i < b->pwm_led_count; i++) {
        double duty = b->output_duty ? b->output_duty(b->output_opaque, b->pwm_leds[i].pad) : -1;
        QDict *device = qdict_new();
        qdict_put_bool(device, "driven", duty >= 0);
        if (duty >= 0) {
            double effective = b->pwm_leds[i].active ? duty : 1 - duty;
            qdict_put_obj(device, "drive_duty", QOBJECT(qnum_from_double(duty)));
            qdict_put_obj(device, "effective_duty", QOBJECT(qnum_from_double(effective)));
            qdict_put_bool(device, "enabled", effective > 0);
        }
        qdict_put_obj(devices, b->pwm_leds[i].id, QOBJECT(device));
    }
    if (b->fs1815_device) {
        QDict *device = qdict_new();
        qdict_put_bool(device, "enabled", fs1815_enabled(b->fs1815_device));
        qdict_put_obj(devices, b->fs1815_id, QOBJECT(device));
    }
    for (unsigned i = 0; i < b->rotary_count; i++) {
        qdict_put_obj(devices, b->rotaries[i].id,
                      QOBJECT(quadrature_snapshot(b->rotaries[i].device)));
    }
    if (b->extio) {
        QDict *device = qdict_new(), *pads = qdict_new();
        for (unsigned i = 0; i < 4; i++) {
            uint32_t driven, levels;
            listenai_expander_outputs(b->extio, i, &driven, &levels);
            QDict *bank = qdict_new(); char name[] = {'A' + i, 0};
            qdict_put_int(bank, "driven", driven); qdict_put_int(bank, "levels", levels);
            qdict_put_obj(pads, name, QOBJECT(bank));
        }
        qdict_put_obj(device, "pads", QOBJECT(pads));
        qdict_put_obj(devices, b->extio_id, QOBJECT(device));
    }
    return devices;
}

static void rotary_get(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    ListenaiBoard *b = opaque;
    QDict *result = qdict_new();
    for (unsigned i = 0; i < b->rotary_count; i++) {
        qdict_put_obj(result, b->rotaries[i].id,
                      QOBJECT(quadrature_snapshot(b->rotaries[i].device)));
    }
    char *value = g_string_free(qobject_to_json(QOBJECT(result)), false);
    visit_type_str(v, name, &value, errp);
    g_free(value); qobject_unref(result);
}

static void rotary_set(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    ListenaiBoard *b = opaque;
    char *value = NULL;
    if (!visit_type_str(v, name, &value, errp)) { return; }
    QObject *root = qobject_from_json(value, errp);
    QDict *command = qobject_to(QDict, root);
    const char *id = command ? qdict_get_try_str(command, "rotary") : NULL;
    if (root) {
        bool found = false;
        for (unsigned i = 0; id && i < b->rotary_count; i++) {
            if (!strcmp(id, b->rotaries[i].id)) {
                quadrature_command(b->rotaries[i].device, command, errp);
                found = true; break;
            }
        }
        if (!found) { error_setg(errp, "Unknown rotary encoder"); }
    }
    qobject_unref(root); g_free(value);
}

void listenai_board_rotaries_init(ListenaiBoard *b, Object *owner, DeviceState *soc)
{
    for (unsigned i = 0; i < b->rotary_count; i++) {
        typeof(b->rotaries[0]) *r = &b->rotaries[i];
        r->device = qdev_new(TYPE_QUADRATURE);
        g_autofree char *name = g_strdup_printf("rotary-%u", i);
        object_property_add_child(owner, name, OBJECT(r->device));
        qdev_prop_set_uint32(r->device, "edges-per-detent", r->edges_per_detent);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(r->device), &error_fatal);
        qdev_connect_gpio_out(r->device, 0, qdev_get_gpio_in_named(soc, "pad-in", r->a));
        qdev_connect_gpio_out(r->device, 1, qdev_get_gpio_in_named(soc, "pad-in", r->b));
    }
    object_property_add(owner, "x-lisem-rotary", "str", rotary_get, rotary_set, NULL, b);
}

void listenai_board_rotaries_drive(ListenaiBoard *b)
{
    for (unsigned i = 0; i < b->rotary_count; i++) {
        quadrature_drive(b->rotaries[i].device);
    }
}

void listenai_board_sd_wire(ListenaiBoard *b, DeviceState *soc, DeviceState *sd_host)
{
    SYSBUS_SDHCI(sd_host)->single_lane = b->sd_single_lane;
    if (!b->sd_external_detect) { return; }
    unsigned endpoint = b->sd_detect_endpoint;
    qemu_irq input = endpoint < 64 ? qdev_get_gpio_in_named(soc, "pad-in", endpoint) :
        qdev_get_gpio_in_named(b->extio, "pin-in", endpoint - 64);
    if (!b->sd_detect_active) { input = qemu_irq_invert(input); }
    qdev_connect_gpio_out_named(sd_host, "media-present", 0, input);
    qemu_set_irq(input, sdbus_get_inserted(&SYSBUS_SDHCI(sd_host)->sdbus));
}

void listenai_board_pulls_apply(ListenaiBoard *b, DeviceState *soc)
{
    for (unsigned i = 0; i < 64; i++) {
        if (b->pull_mask & (UINT64_C(1) << i)) {
            qemu_set_irq(qdev_get_gpio_in_named(soc, "pad-pull", i),
                         !!(b->pull_levels & (UINT64_C(1) << i)));
        }
    }
    for (unsigned i = 0; i < 32; i++) {
        if (b->extio_pull_mask & (1u << i)) {
            listenai_board_gpio_input(b, soc, 64 + i, !!(b->extio_pull_levels & (1u << i)));
        }
    }
    /* Peripheral reset can precede the receiving GPIO controller's reset. */
    if (b->bl6138_device) { bl6138_redrive(b->bl6138_device); }
    if (b->panel_device) {
        if (b->epaper) { jd79651c_redrive(b->panel_device); }
        else { serial_lcd_redrive(b->panel_device); }
    }
}

void listenai_board_panel_failure_callback(ListenaiBoard *b,
    void (*fn)(void *, const char *), void *opaque)
{
    if (b->epaper) { jd79651c_failure_callback(b->panel_device, fn, opaque); }
    else { serial_lcd_failure_callback(b->panel_device, fn, opaque); }
}

void listenai_board_panel_report(ListenaiBoard *b, FILE *stream)
{
    if (b->epaper) { jd79651c_report(b->panel_device, stream); }
    else { serial_lcd_report(b->panel_device, stream); }
}

void listenai_board_panel_save(ListenaiBoard *b, const char *path)
{
    if (b->epaper) { jd79651c_save(b->panel_device, path); }
    else { serial_lcd_save(b->panel_device, path); }
}

DeviceState *listenai_board_touch_new(ListenaiBoard *b, Object *owner,
                                     DeviceState *soc, I2CBus *bus)
{
    I2CSlave *touch = i2c_slave_new(b->touch_cst836u ? TYPE_CST836U : b->touch_axs ? TYPE_AXS15231E_TOUCH : b->touch_sc919 ? TYPE_SC919_TOUCH : b->touch_bl6138 ? TYPE_BL6138 : TYPE_CST328,
                                   b->touch_cst836u ? b->touch_address : b->touch_axs ? 0x3b : b->touch_sc919 ? 0x28 : b->touch_bl6138 ? 0x2c : 0x1d);
    if (b->touch_cst836u) { qdev_prop_set_uint32(DEVICE(touch), "chip-type", b->touch_chip_type); }
    if (b->touch_axs || b->touch_cst836u) {
        qdev_prop_set_uint32(DEVICE(touch), "width", b->touch_width);
        qdev_prop_set_uint32(DEVICE(touch), "height", b->touch_height);
    }
    if (b->touch_bl6138) {
        b->bl6138_device = DEVICE(touch);
        if (b->touch_flash_file) {
            qdev_prop_set_string(DEVICE(touch), "flash-file", b->touch_flash_file);
        }
    }
    object_property_add_child(owner, "touch", OBJECT(touch));
    i2c_slave_realize_and_unref(touch, bus, &error_fatal);
    qdev_connect_gpio_out_named(DEVICE(touch), "int", 0,
                                qdev_get_gpio_in_named(soc, "pad-in", b->touch_irq));
    if (b->touch_bl6138) {
        listenai_board_connect_pad(soc, b->touch_irq,
                                   qdev_get_gpio_in_named(DEVICE(touch), "int-level", 0));
    }
    if (b->touch_sc919 || b->touch_axs || b->touch_bl6138 ||
        (b->touch_cst836u && b->touch_reset != UINT_MAX)) {
        listenai_board_connect_pad(soc, b->touch_reset,
                                  qdev_get_gpio_in_named(DEVICE(touch), "reset", 0));
    }
    return DEVICE(touch);
}

void listenai_board_touch_input(ListenaiBoard *b, Object *owner, DeviceState *touch)
{
    if (b->touch_cst836u) { cst836u_add_input(owner, touch, "x-lisa-touch"); }
    else if (b->touch_bl6138) { bl6138_add_input(owner, touch, "x-lisa-touch"); }
    else if (b->touch_axs) { axs15231e_touch_add_input(owner, touch, "x-lisa-touch"); }
    else if (b->touch_sc919) { sc919_touch_add_input(owner, touch, "x-lisa-touch"); }
    else { cst328_add_input(owner, touch, "x-lisa-touch"); }
}

void listenai_board_attach_ls8500(ListenaiBoard *b, Object *owner, DeviceState *soc, I2CBus *bus)
{
    I2CSlave *dev = i2c_slave_new(TYPE_LS8500, 0x54);
    b->ls8500_device = DEVICE(dev);
    object_property_add_child(owner, "ls8500", OBJECT(dev));
    i2c_slave_realize_and_unref(dev, bus, &error_fatal);
    qdev_connect_gpio_out_named(DEVICE(dev), "int", 0,
                               qdev_get_gpio_in_named(soc, "pad-in", b->ls8500_irq));
}

void listenai_board_attach_fs1815(ListenaiBoard *b, Object *owner, I2CBus *bus)
{
    I2CSlave *dev = i2c_slave_new(TYPE_FS1815, 0x34);
    b->fs1815_device = DEVICE(dev);
    object_property_add_child(owner, "fs1815", OBJECT(dev));
    i2c_slave_realize_and_unref(dev, bus, &error_fatal);
}

void listenai_board_reset_init(ListenaiBoard *b, Object *owner, qemu_irq reset)
{
    if (!b->reset_hold_ms) { return; }
    DeviceState *dev = qdev_new("listenai-hold-reset");
    object_property_add_child(owner, "hold-reset", OBJECT(dev));
    qdev_prop_set_uint32(dev, "hold-ms", b->reset_hold_ms);
    qdev_prop_set_bit(dev, "active-low", b->reset_active_low);
    qdev_realize_and_unref(dev, NULL, &error_fatal);
    qdev_connect_gpio_out(dev, 0, reset);
    b->hold_reset = dev;
}
