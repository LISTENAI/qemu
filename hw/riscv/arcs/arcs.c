/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ARCS Mini board: external storage, wiring and bounded bring-up harness. */
#include "qemu/osdep.h"
#include "hw/sd/sdhci.h"
#include "hw/i2c/fs1815.h"
#include "hw/audio/aw8737.h"
#include "hw/boards.h"
#include "hw/loader.h"
#include "hw/qdev-properties.h"
#include "hw/riscv/arcs/arcs.h"
#include "hw/riscv/arcs/arcs_board.h"
#include "hw/core/listenai-board-inputs.h"
#include "hw/gpio/listenai-expander.h"
#include "hw/riscv/arcs/arcs_wifi_ap.h"
#include "hw/riscv/arcs/arcs_network.h"
#include "hw/display/serial_lcd.h"
#include "hw/i2c/gc0328.h"
#include "hw/i2c/ov2659.h"
#include "hw/i2c/bf3901.h"
#include "ui/lisa_display.h"
#include "hw/audio/lisa_stream.h"
#include "hw/audio/pcm_feedback.h"
#include "hw/irq.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "exec/icount.h"
#include "system/qtest.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "hw/core/listenai-camera-scene.h"
#include "hw/core/listenai-ble-central.h"
#include "qobject/qjson.h"
#include "qobject/qdict.h"
#include "qobject/qnum.h"
#include "qobject/qlist.h"
#include "qobject/qbool.h"
#include "qapi/visitor.h"

#define TYPE_ARCS_MACHINE MACHINE_TYPE_NAME("arcs-mini")
#define TYPE_ARCS_EVB_MACHINE MACHINE_TYPE_NAME("arcs-evb")
#define TYPE_ARCS_BOARD_MACHINE MACHINE_TYPE_NAME("arcs-board")
OBJECT_DECLARE_SIMPLE_TYPE(ArcsMachine, ARCS_MACHINE)
struct ArcsMachine {
    MachineState parent;
    ArcsSoC soc;
    ListenaiBoard board;
    ListenAIXccela psram;
    ArcsNOR flash, flash_cs1;
    DeviceState *screen;
    DeviceState *camera;
    ArcsSPI *serial_camera_spi;
    DeviceState *touch;
    bool evb;
    ListenaiBoardInputs inputs;
    ListenaiCameraScene camera_scene;
    QEMUTimer *deadline;
    QEMUTimer *power_button;
    QEMUTimer *boot_pin;
    int64_t boot_release_ns;
    bool boot_asserted;
    int64_t press_ns, release_ns;
    uint64_t budget;
    int64_t started;
    const char *report;
    bool reported;
    uint8_t *pcm_input;
    size_t pcm_length, pcm_position;
    uint64_t input_sequence;
    bool input_cancelled;
    bool input_file_mode;
    FILE *input_file;
    QEMUTimer *input_prefetch;
    size_t input_loaded;
    const char *input_error;
    GByteArray *audio_tap;
    uint64_t tap_sequence, tap_offset, tap_started_ns, tap_ended_ns;
    bool tap_active;
    const char *tap_error;
    QEMUTimer *tap_lease;
    unsigned pcm_rate, pcm_channels, output_rate;
    uint64_t input_frames, nonzero_samples;
    GByteArray *pcm_output;
    uint64_t output_samples, output_last_ns, output_nonzero_ns, output_pa_samples;
    unsigned output_peak;
    LisaHostAudio host_audio;
    PCMFeedback speaker_feedback;
    GByteArray *wifi_capture;
    unsigned wifi_frames;
    const char *desktop_directory;
    bool desktop_pressed;
    QEMUTimer *button_timer;
    uint64_t button_sequence;
    QEMUTimer *event_timer;
    QList *event_actions;
    uint64_t event_sequence, event_button_sequence, event_audio_sequence;
    unsigned event_index, event_channel, event_pattern_length, event_window_length;
    uint8_t event_pattern[128], event_window[128];
    int64_t event_origin, event_last_ns;
    const char *event_status, *event_reason;
    char *event_error;
    bool event_dispatching;
    unsigned button_count, button_completed;
    unsigned button_id;
    bool evb_button_pressed;
    int64_t button_hold_ns, button_gap_ns, button_next_ns;
    int64_t button_started_ns, button_finished_ns;
    const char *button_status, *button_reason;
    size_t desktop_pcm_written;
    uint64_t desktop_samples;
    unsigned desktop_rate;
    ArcsWiFiAP access_points[ARCS_WIFI_AP_MAX];
    bool access_points_present;
    ArcsNetwork network;
    const char *wifi_rx_status;
    GString *ble_capture;
    uint64_t ble_dropped;
    uint64_t ble_frames;
    QEMUTimer *ble_input;
    QEMUTimer *br_input;
    ArcsBRPacket br_packet;
    const char *br_input_status;
    GString *br_capture;
    char *br_window;
    uint64_t br_frames, br_dropped;
    bool br_peer_stop;
    uint8_t ble_pdu[257];
    unsigned ble_length, ble_channel;
    uint32_t ble_access_address;
    bool ble_crc;
    const char *ble_input_status;
    bool ble_tx_stop, ble_peer_stop;
    ListenaiBRPeer *br_peer;
    char *br_peer_reply;
    ListenaiBLECentral *ble_central;
    char *ble_central_reply;
};

static void report(void *opaque, const char *status);
static void desktop_init(ArcsMachine *s);
static void desktop_capture(ArcsMachine *s);
static void button_cancel(ArcsMachine *s, const char *reason, bool release);
static void button_drive(ArcsMachine *s, bool pressed);
static void keypad_drive(ArcsMachine *s);
static bool evb_button_get(ArcsMachine *s, unsigned id);
static char *button_sequence_get(Object *obj, Error **errp);

#include "arcs_events.inc"

static void reset_radio(ArcsMachine *s)
{
    uint8_t header[24] = { 0 };
    stl_le_p(header, 0xa1b2c3d4); stw_le_p(header + 4, 2); stw_le_p(header + 6, 4);
    stl_le_p(header + 16, 4096); stl_le_p(header + 20, 105);
    g_byte_array_set_size(s->wifi_capture, 0);
    g_byte_array_append(s->wifi_capture, header, sizeof(header)); s->wifi_frames = 0;
}

static bool radio_transmit(void *opaque, const uint8_t *frame, unsigned length, uint64_t us)
{
    ArcsMachine *s = opaque;
    if (s->wifi_capture) {
        if (s->wifi_frames == 4096) {
            error_report("ARCS Wi-Fi capture capacity reached"); report(s, "radio-error"); exit(1);
        }
        uint8_t record[16];
        stl_le_p(record, us / 1000000); stl_le_p(record + 4, us % 1000000);
        stl_le_p(record + 8, length); stl_le_p(record + 12, length);
        g_byte_array_append(s->wifi_capture, record, sizeof(record));
        g_byte_array_append(s->wifi_capture, frame, length); s->wifi_frames++;
    }
    bool acknowledged = false;
    for (unsigned i = 0; i < ARCS_WIFI_AP_MAX; i++) {
        acknowledged |= arcs_wifi_ap_transmit(&s->access_points[i], frame, length);
        if (length >= 24 && s->access_points[i].associated && !memcmp(frame + 4, s->access_points[i].bssid, 6)) {
            /* One station has one active association; retain no stale uplink. */
            for (unsigned j = 0; j < ARCS_WIFI_AP_MAX; j++) {
                if (j != i) { s->access_points[j].associated = false; }
            }
        }
    }
    return acknowledged;
}

static char *wifi_rx_get(Object *obj, Error **errp)
{
    return g_strdup(ARCS_MACHINE(obj)->wifi_rx_status);
}

static void wifi_rx_set(Object *obj, const char *value, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    g_auto(GStrv) fields = NULL;
    if (strlen(value) > 4620) { goto invalid; }
    fields = g_strsplit(value, ",", -1);
    int rssi;
    if (g_strv_length(fields) != 2 || qemu_strtoi(fields[0], NULL, 10, &rssi) || rssi < -512 || rssi > 511) { goto invalid; }
    size_t length = strlen(fields[1]);
    if (length < 48 || length > 4608 || (length & 1)) { goto invalid; }
    uint8_t frame[2304];
    for (unsigned i = 0; i < length / 2; i++) {
        int hi = g_ascii_xdigit_value(fields[1][2 * i]), lo = g_ascii_xdigit_value(fields[1][2 * i + 1]);
        if (hi < 0 || lo < 0) { goto invalid; }
        frame[i] = hi * 16 + lo;
    }
    s->wifi_rx_status = arcs_wifi_receive(&s->soc.wifi, frame, length / 2, rssi) ? "accepted" : "filtered-or-full";
    return;
invalid:
    error_setg(errp, "Expected signed_rssi,hex_mpdu_without_fcs; RSSI -512..511 and MPDU 24..2304 bytes");
}

static char *wifi_ap_get(Object *obj, Error **errp)
{
    ArcsWiFiAP *s = &ARCS_MACHINE(obj)->access_points[0];
    return g_strndup((const char *)s->ssid, s->ssid_length);
}

static void wifi_apply_presence(ArcsMachine *s)
{
    for (unsigned i = 0; i < ARCS_WIFI_AP_MAX; i++) {
        ArcsWiFiAP *ap = &s->access_points[i];
        bool running = s->access_points_present && ap->ssid_length != 0;
        if (ap->running != running) {
            ap->running = running;
            arcs_wifi_ap_reset(ap);
        }
    }
}

static void wifi_ap_set(Object *obj, const char *value, Error **errp)
{
    size_t length = strlen(value);
    if (length > 32 || !g_utf8_validate(value, length, NULL)) {
        error_setg(errp, "Logical AP SSID must contain at most 32 UTF-8 bytes"); return;
    }
    ArcsMachine *s = ARCS_MACHINE(obj);
    arcs_wifi_ap_configure(&s->access_points[0], (const uint8_t *)value, length);
    wifi_apply_presence(s);
}

static char *wifi_environment_get(Object *obj, Error **errp)
{
    return arcs_wifi_environment_json(ARCS_MACHINE(obj)->access_points);
}

static char *wifi_status_get(Object *obj, Error **errp)
{
    return arcs_wifi_environment_status(ARCS_MACHINE(obj)->access_points);
}

static char *wifi_observation_get(Object *obj, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    g_autofree char *status = arcs_wifi_environment_status(s->access_points);
    QObject *root = qobject_from_json(status, &error_abort);
    QDict *value = qobject_to(QDict, root);
    qdict_put_bool(value, "present", s->access_points_present);
    qdict_put_int(value, "sampled_virtual_ns", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    GString *text = qobject_to_json(root);
    qobject_unref(root);
    return g_string_free(text, false);
}

static void wifi_environment_set(Object *obj, const char *value, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    if (arcs_wifi_environment_configure(s->access_points, value, errp)) {
        wifi_apply_presence(s);
    }
}

static bool wifi_ap_present_get(Object *obj, Error **errp)
{
    return ARCS_MACHINE(obj)->access_points_present;
}

static void wifi_ap_present_set(Object *obj, bool present, Error **errp)
{
    ArcsMachine *machine = ARCS_MACHINE(obj);
    if (present == machine->access_points_present) { return; }
    machine->access_points_present = present;
    wifi_apply_presence(machine);
    /* Remove the peer without touching the chip's MAC, IRQs or registers. */
    if (machine->network.library) { arcs_network_reset(&machine->network); }
}

static bool network_get(Object *obj, Error **errp)
{
    return ARCS_MACHINE(obj)->network.enabled;
}

static void network_set(Object *obj, bool enabled, Error **errp)
{
    ArcsNetwork *s = &ARCS_MACHINE(obj)->network;
    if (enabled && !s->library) { error_setg(errp, "Host network library is not configured"); return; }
    arcs_network_enable(s, enabled);
}

static char *network_version_get(Object *obj, Error **errp)
{
    const char *version = ARCS_MACHINE(obj)->network.version;
    return g_strdup(version ? version : "disabled");
}

static void ble_pause(void)
{
    qemu_system_vmstop_request_prepare();
    qemu_system_vmstop_request(RUN_STATE_PAUSED);
}

static void ble_transmit(void *opaque, const uint8_t *pdu, unsigned length,
                         unsigned channel, uint32_t address, uint64_t half_us)
{
    ArcsMachine *s = opaque;
    if (s->ble_frames >= 4096) {
        if (getenv("ARCS_QEMU_BLE_CAPTURE")) {
            error_report("ARCS BLE capture capacity reached"); report(s, "radio-error"); exit(1);
        }
        char *end = strchr(s->ble_capture->str, '\n');
        assert(end);
        g_string_erase(s->ble_capture, 0, end + 1 - s->ble_capture->str);
        s->ble_dropped++;
    }
    g_string_append_printf(s->ble_capture, "{\"half_microseconds\":%" PRIu64
                           ",\"channel\":%u,\"pdu\":\"", half_us, channel);
    for (unsigned i = 0; i < length; i++) { g_string_append_printf(s->ble_capture, "%02x", pdu[i]); }
    g_string_append_printf(s->ble_capture, "\",\"access_address\":%u}\n", address);
    s->ble_frames++;
    listenai_ble_central_transmit(s->ble_central, pdu, length, channel,
                                 address, half_us);
    if (s->ble_peer_stop || (s->ble_tx_stop && (pdu[0] & 15) == 0)) {
        /* Debug-only lockstep for an out-of-process peer. All virtual events
         * retain their deadlines; host pause time is not a performance result. */
        ble_pause();
    }
}

static G_NORETURN void audio_error(ArcsMachine *s, const char *message)
{
    error_report("ARCS PCM: %s", message);
    report(s, "audio-error"); exit(1);
}

static G_NORETURN void audio_transport_error(ArcsMachine *s)
{
    LisaAudioStream *p = s->host_audio.stream;
    g_autofree char *message = g_strdup_printf(
        "host audio transport failed (host=%" PRIu64 ", guest=%" PRIu64 ")",
        lisa_audio_load(&p->host_error), lisa_audio_load(&p->guest_error));
    audio_error(s, message);
}

static void br_window(void *opaque, unsigned format, unsigned synchronous,
                       unsigned lt, const uint8_t address[6],
                       uint64_t start, uint64_t end)
{
    ArcsMachine *s = opaque;
    listenai_br_peer_window(s->br_peer, format, synchronous, lt, address, start, end);
    g_free(s->br_window);
    s->br_window = g_strdup_printf("{\"format\":%u,\"synchronous\":%u,\"lt\":%u,\"start\":%" PRIu64
        ",\"end\":%" PRIu64 ",\"address\":\"%02x%02x%02x%02x%02x%02x\"}",
        format, synchronous, lt, start, end, address[0], address[1], address[2], address[3], address[4], address[5]);
    if (s->br_peer_stop) { ble_pause(); }
}

static char *br_window_get(Object *obj, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    return g_strdup(s->br_window ? s->br_window : "{}");
}

static void br_transmit(void *opaque, const ArcsBRPacket *p, uint64_t half_us)
{
    ArcsMachine *s = opaque;
    listenai_br_peer_transmit(s->br_peer, p, half_us);
    if (s->br_frames == 4096) {
        char *end = strchr(s->br_capture->str, '\n');
        assert(end);
        g_string_erase(s->br_capture, 0, end + 1 - s->br_capture->str);
        s->br_frames--; s->br_dropped++;
    }
    g_string_append_printf(s->br_capture, "{\"half_microseconds\":%" PRIu64
        ",\"header\":%u,\"payload_header\":%u,\"channel\":%u,\"synchronous\":%u,\"rate\":%u,\"payload\":\"",
        half_us, p->header, p->payload_header, p->channel, p->synchronous, p->rate);
    for (unsigned i = 0; i < p->length; i++) {
        g_string_append_printf(s->br_capture, "%02x", p->payload[i]);
    }
    g_string_append(s->br_capture, "\",\"wire\":\"");
    for (unsigned i = 0; i < p->wire_length; i++) {
        g_string_append_printf(s->br_capture, "%02x", p->wire[i]);
    }
    g_string_append(s->br_capture, "\"}\n"); s->br_frames++;
    if (s->br_peer_stop) { ble_pause(); }
}

static char *br_capture_get(Object *obj, Error **errp)
{
    return g_strdup(ARCS_MACHINE(obj)->br_capture->str);
}

static bool br_stop_get(Object *obj, Error **errp)
{
    return ARCS_MACHINE(obj)->br_peer_stop;
}

static void br_stop_set(Object *obj, bool value, Error **errp)
{
    if (value && listenai_br_peer_active(ARCS_MACHINE(obj)->br_peer)) {
        error_setg(errp, "BR diagnostic lockstep conflicts with the native peer"); return;
    }
    ARCS_MACHINE(obj)->br_peer_stop = value;
}

static void br_input(void *opaque)
{
    ArcsMachine *s = opaque;
    s->br_input_status = arcs_bluetooth_br_receive(&s->soc.bluetooth, &s->br_packet) ?
        "accepted" : "filtered";
    if (s->br_peer_stop) { ble_pause(); }
}

/* Diagnostic decoded-packet medium. One bounded scheduled packet; reads do
 * not advance virtual time. All descriptor writes remain in the controller. */
static void br_input_set(Object *obj, const char *value, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    if (listenai_br_peer_active(s->br_peer) || strlen(value) > 4300 || timer_pending(s->br_input)) {
        error_setg(errp, "BR input is oversized or a packet start is pending"); return;
    }
    g_auto(GStrv) f = g_strsplit(value, ",", -1);
    uint64_t n[5];
    unsigned fields = g_strv_length(f);
    if (fields != 7 && fields != 8 && fields != 9) { goto invalid; }
    unsigned indexes[] = {0, 1, 2, 4, 5};
    for (unsigned i = 0; i < G_N_ELEMENTS(indexes); i++) {
        const char *field = f[indexes[i]];
        if (!g_ascii_isdigit(field[0]) || qemu_strtou64(field, NULL, 10, &n[i])) { goto invalid; }
    }
    if (n[0] > (INT64_MAX - s->soc.bluetooth.epoch) / 500 || n[1] > 78 ||
        n[2] > 1 || n[3] > ARCS_BR_ID || n[4] > 0x1fff || strlen(f[3]) != 12) { goto invalid; }
    int64_t at = s->soc.bluetooth.epoch + n[0] * 500;
    if (at < qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) || at >= s->budget) { goto invalid; }
    size_t length = strlen(f[6]);
    if (length > 2042 || (length & 1)) { goto invalid; }
    ArcsBRPacket p = { .channel = n[1], .crc_valid = n[2], .header = n[3],
                       .payload_header = n[4], .length = length / 2 };
    if (fields == 9) {
        if (!strcmp(f[8], "sco")) { p.synchronous = 1; }
        else if (!strcmp(f[8], "esco")) { p.synchronous = 2; }
        else if (!strcmp(f[8], "esco2")) { p.synchronous = 2; p.rate = 2; }
        else if (!strcmp(f[8], "esco3")) { p.synchronous = 2; p.rate = 3; }
        else { goto invalid; }
        if (p.payload_header) { goto invalid; }
    }
    for (unsigned field = 0; field < 2; field++) {
        const char *hex = f[field ? 6 : 3];
        uint8_t *bytes = field ? p.payload : p.address;
        unsigned size = field ? p.length : 6;
        for (unsigned i = 0; i < size; i++) {
            int hi = g_ascii_xdigit_value(hex[i * 2]), lo = g_ascii_xdigit_value(hex[i * 2 + 1]);
            if (hi < 0 || lo < 0) { goto invalid; }
            bytes[i] = hi * 16 + lo;
        }
    }
    if (fields >= 8 && f[7][0]) {
        size_t nwire = strlen(f[7]);
        unsigned type = (p.header >> 3) & 15;
        if (p.length || p.payload_header || nwire < 2 || nwire > sizeof(p.wire) * 2 ||
            (nwire & 1) || (!p.synchronous && (nwire < 8 || nwire > 60 ||
             (type != 3 && type != 4)))) { goto invalid; }
        p.wire_length = nwire / 2;
        unsigned overhead = p.synchronous == 1 ? 0 : p.synchronous == 2 ? 2 : 3;
        if (p.wire_length <= overhead || p.wire_length - overhead > sizeof(p.payload)) { goto invalid; }
        p.length = p.wire_length - overhead;
        for (unsigned i = 0; i < p.wire_length; i++) {
            int hi = g_ascii_xdigit_value(f[7][i * 2]);
            int lo = g_ascii_xdigit_value(f[7][i * 2 + 1]);
            if (hi < 0 || lo < 0) { goto invalid; }
            p.wire[i] = hi * 16 + lo;
        }
    }
    s->br_packet = p; s->br_input_status = "pending";
    timer_mod(s->br_input, at); return;
invalid:
    error_setg(errp, "Expected half_us,channel,crc,hex_address,header,payload_header,hex_payload within the run budget");
}

static char *br_input_get(Object *obj, Error **errp)
{
    return g_strdup(ARCS_MACHINE(obj)->br_input_status);
}

static char *br_stats_get(Object *obj, Error **errp)
{
    ArcsBluetooth *s = &ARCS_MACHINE(obj)->soc.bluetooth;
    return g_strdup_printf("{\"received\":%" PRIu64 ",\"filtered\":%" PRIu64
                           ",\"no_space\":%" PRIu64 ",\"invalid\":%" PRIu64 "}",
                           s->br_received, s->br_filtered, s->br_no_space, s->br_invalid);
}

static void ble_input(void *opaque)
{
    ArcsMachine *s = opaque;
    bool accepted = arcs_bluetooth_receive(&s->soc.bluetooth, s->ble_pdu, s->ble_length,
                                            s->ble_channel, s->ble_access_address, s->ble_crc);
    s->ble_input_status = accepted ? "accepted" : "filtered";
    if (s->ble_peer_stop) { ble_pause(); }
}

/* QOM exposes the logical medium, never EM or a firmware callback. The caller
 * schedules packet starts against the DM epoch and supplies CRC validity. */
static void ble_input_set(Object *obj, const char *value, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    if (strlen(value) > 600 || timer_pending(s->ble_input)) {
        error_setg(errp, "BLE input is oversized or a packet start is pending"); return;
    }
    g_auto(GStrv) fields = g_strsplit(value, ",", -1);
    uint64_t number[4];
    if (g_strv_length(fields) != 5) { goto invalid; }
    for (unsigned i = 0; i < 4; i++) {
        if (!g_ascii_isdigit(fields[i][0]) || qemu_strtou64(fields[i], NULL, 10, &number[i])) { goto invalid; }
    }
    if (number[0] > (INT64_MAX - s->soc.bluetooth.epoch) / 500 ||
        number[1] > 39 || number[2] > UINT32_MAX || number[3] > 1) { goto invalid; }
    int64_t at = s->soc.bluetooth.epoch + number[0] * 500;
    if (at < qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) || at >= s->budget) { goto invalid; }
    size_t length = strlen(fields[4]);
    if (length < 4 || length > 514 || (length & 1)) { goto invalid; }
    uint8_t pdu[257];
    for (unsigned i = 0; i < length / 2; i++) {
        int hi = g_ascii_xdigit_value(fields[4][2 * i]), lo = g_ascii_xdigit_value(fields[4][2 * i + 1]);
        if (hi < 0 || lo < 0) { goto invalid; }
        pdu[i] = hi * 16 + lo;
    }
    memcpy(s->ble_pdu, pdu, length / 2); s->ble_length = length / 2;
    s->ble_channel = number[1]; s->ble_access_address = number[2]; s->ble_crc = number[3];
    s->ble_input_status = "pending"; timer_mod(s->ble_input, at); return;
invalid:
    error_setg(errp, "Expected half_us,channel,decimal_access_address,crc,hex_pdu within the run budget");
}

static char *ble_input_get(Object *obj, Error **errp)
{
    return g_strdup(ARCS_MACHINE(obj)->ble_input_status);
}

static char *ble_capture_get(Object *obj, Error **errp)
{
    return g_strdup(ARCS_MACHINE(obj)->ble_capture->str);
}

static char *ble_clock_get(Object *obj, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    return g_strdup_printf("%" PRId64, (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->soc.bluetooth.epoch) / 500);
}

static bool ble_stop_get(Object *obj, Error **errp)
{
    return ARCS_MACHINE(obj)->ble_tx_stop;
}

static void ble_stop_set(Object *obj, bool value, Error **errp)
{
    ARCS_MACHINE(obj)->ble_tx_stop = value;
}

static bool ble_peer_stop_get(Object *obj, Error **errp)
{
    return ARCS_MACHINE(obj)->ble_peer_stop;
}

static void ble_peer_stop_set(Object *obj, bool value, Error **errp)
{
    ARCS_MACHINE(obj)->ble_peer_stop = value;
}

static bool br_peer_receive(void *opaque, const ListenaiBRPacket *packet)
{
    return arcs_bluetooth_br_receive(&ARCS_MACHINE(opaque)->soc.bluetooth, packet);
}

static void br_peer_set(Object *obj, const char *value, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    if (s->br_peer_stop || timer_pending(s->br_input)) {
        error_setg(errp, "BR native peer conflicts with the diagnostic medium"); return;
    }
    char *reply = listenai_br_peer_command(s->br_peer, value, errp);
    if (reply) { g_free(s->br_peer_reply); s->br_peer_reply = reply; }
}

static char *br_peer_get(Object *obj, Error **errp)
{
    return g_strdup(ARCS_MACHINE(obj)->br_peer_reply ?: "{}");
}

static bool ble_central_receive(void *opaque, const uint8_t *pdu,
                                unsigned length, unsigned channel,
                                uint32_t address)
{
    ArcsMachine *s = opaque;
    return arcs_bluetooth_receive(&s->soc.bluetooth, pdu, length, channel,
                                  address, true);
}

static void ble_central_set(Object *obj, const char *value, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    if (strlen(value) > 2048 || s->ble_tx_stop || s->ble_peer_stop) {
        error_setg(errp,
                   "BLE central requires bounded requests without debug lockstep");
        return;
    }
    char *reply = listenai_ble_central_command(s->ble_central, value, errp);
    if (reply) {
        g_free(s->ble_central_reply);
        s->ble_central_reply = reply;
    }
}

static char *ble_central_get(Object *obj, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    return g_strdup(s->ble_central_reply ? s->ble_central_reply : "{}");
}

static bool pa_enabled(ArcsMachine *s)
{
    if (s->board.aw8737_device) { return aw8737_enabled(s->board.aw8737_device); }
    if (s->board.fs1815_device) { return fs1815_enabled(s->board.fs1815_device); }
    if (!s->board.amplifier) { return false; }
    if (s->board.amplifier_fixed) { return s->board.amplifier_enabled; }
    uint32_t driven, levels;
    unsigned pin = s->board.amplifier_pad;
    if (pin >= 64) {
        return listenai_expander_active(s->board.extio, pin - 64, s->board.amplifier_active);
    } else { arcs_gpio_outputs_snapshot(&s->soc.gpio[pin / 32], &driven, &levels); pin %= 32; }
    return (driven & (1u << (pin % 32))) &&
           !!(levels & (1u << (pin % 32))) == s->board.amplifier_active;
}

static void pcm_input(void *opaque, unsigned rate, int16_t values[2])
{
    ArcsMachine *s = opaque;
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    /* Mini MIC1 is wired to SPK+/SPK- after the PA. This is normalized
     * electrical feedback, not a model of PA gain or the analog RC network.
     * A stereo fixture supplies an independently recorded MIC1 instead. */
    values[1] = pcm_feedback_read(&s->speaker_feedback, now, pa_enabled(s));
    if (s->host_audio.stream && lisa_audio_load(&s->host_audio.stream->capture)) {
        LisaAudioStream *p = s->host_audio.stream;
        if (rate != LISA_AUDIO_RATE) {
            lisa_audio_store(&p->guest_error, LISA_AUDIO_FORMAT);
            audio_error(s, "host microphone requires 16 kHz ADC");
        }
        if (lisa_audio_load(&p->host_error) || lisa_audio_load(&p->guest_error)) {
            audio_transport_error(s);
        }
        lisa_host_audio_epoch(&s->host_audio, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        values[0] = lisa_audio_adc(p, now);
        values[1] = lisa_audio_adc_reference(p, now);
        s->input_frames++;
        return;
    }
    if (s->pcm_input && s->pcm_position < s->pcm_length && !s->input_cancelled && !s->input_error && rate != s->pcm_rate) { audio_error(s, "input rate differs from ADC; resampling unsupported"); }
    if (s->input_file_mode && !s->input_cancelled && !s->input_error && s->pcm_position < s->pcm_length) {
        if (s->input_loaded < s->pcm_position + 2) {
            s->input_error = "Audio input buffer underrun";
        } else {
            values[0] = lduw_le_p(s->pcm_input + s->pcm_position % 65536);
            s->pcm_position += 2;
        }
        s->input_frames++;
        return;
    }
    if (!s->input_file_mode && !s->input_cancelled && s->pcm_position < s->pcm_length) {
        values[0] = lduw_le_p(s->pcm_input + s->pcm_position); s->pcm_position += 2;
        if (s->pcm_channels == 2) {
            values[1] = lduw_le_p(s->pcm_input + s->pcm_position); s->pcm_position += 2;
        }
        if (s->input_sequence && s->pcm_position == s->pcm_length) { g_clear_pointer(&s->pcm_input, g_free); }
    }
    s->input_frames++;
}

static void pcm_output(void *opaque, unsigned rate, int sample)
{
    ArcsMachine *s = opaque;
    if (s->pcm_output && s->output_rate && rate != s->output_rate) { audio_error(s, "output rate changed during capture"); }
    if (s->pcm_output && s->pcm_output->len == 32000000) { audio_error(s, "capture capacity reached"); }
    s->output_rate = rate;
    int16_t value = MAX(INT16_MIN, MIN(INT16_MAX, sample));
    s->output_last_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (value) { s->output_nonzero_ns = s->output_last_ns; }
    s->output_peak = MAX(s->output_peak, abs((int)value));
    if (pa_enabled(s)) { s->output_pa_samples++; }
    int16_t speaker = s->board.fs1815_device ?
        fs1815_amplify(s->board.fs1815_device, value) : value;
    pcm_feedback_write(&s->speaker_feedback, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), rate,
                       pa_enabled(s) ? speaker : 0);
    if (s->host_audio.stream) {
        LisaAudioStream *p = s->host_audio.stream;
        lisa_host_audio_epoch(&s->host_audio, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        /* Board gain and host conversion do not alter raw DAC capture. */
        if (lisa_audio_load(&p->host_error) || lisa_audio_load(&p->guest_error) ||
            !lisa_host_audio_output(&s->host_audio, s->output_last_ns, rate, speaker, pa_enabled(s))) {
            audio_transport_error(s);
        }
    }
    if (s->pcm_output) {
        uint8_t bytes[2]; stw_le_p(bytes, value); g_byte_array_append(s->pcm_output, bytes, 2);
    } else {
        s->desktop_rate = rate;
    }
    /* Explicit diagnostic observer, independent of playback and PA gating.
     * Never block the Codec callback; an overrun fails only the recording. */
    if (s->tap_active) {
        if (s->audio_tap->len >= 1024 * 1024) {
            s->tap_error = "Audio recording buffer overflow"; s->tap_active = false;
            s->tap_ended_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        } else {
            uint8_t frame[16] = {0};
            stq_le_p(frame, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
            stl_le_p(frame + 8, rate); stw_le_p(frame + 12, value);
            frame[14] = pa_enabled(s);
            g_byte_array_append(s->audio_tap, frame, sizeof(frame));
        }
    }
    s->output_samples++;
    s->desktop_samples++;

    if (value) { s->nonzero_samples++; }
}

static void pcm_save(ArcsMachine *s)
{
    const char *path = getenv("ARCS_QEMU_AUDIO_OUTPUT");
    if (!path || !s->pcm_output) { return; }
    unsigned length = s->pcm_output->len, rate = s->output_rate ? s->output_rate : 16000;
    uint8_t header[44] = { 0 };
    memcpy(header, "RIFF", 4); stl_le_p(header + 4, 36 + length);
    memcpy(header + 8, "WAVEfmt ", 8); stl_le_p(header + 16, 16);
    stw_le_p(header + 20, 1); stw_le_p(header + 22, 1);
    stl_le_p(header + 24, rate); stl_le_p(header + 28, rate * 2);
    stw_le_p(header + 32, 2); stw_le_p(header + 34, 16);
    memcpy(header + 36, "data", 4); stl_le_p(header + 40, length);
    FILE *f = fopen(path, "wb");
    if (!f || fwrite(header, 1, 44, f) != 44 ||
        fwrite(s->pcm_output->data, 1, length, f) != length || fclose(f)) {
        perror("ARCS PCM output"); exit(1);
    }
}

static void connect_pcm(ArcsMachine *s)
{
    if (getenv("ARCS_QEMU_AUDIO_OUTPUT")) { s->pcm_output = g_byte_array_new(); }
    const char *path = getenv("ARCS_QEMU_AUDIO_INPUT");
    const char *host = getenv("ARCS_QEMU_HOST_AUDIO");
    lisa_host_audio_init(&s->host_audio, host);
    if (host && lisa_audio_load(&s->host_audio.stream->capture) && path) { audio_error(s, "host microphone cannot share file ADC input"); }
    if (path) {
        const char *format = getenv("ARCS_QEMU_AUDIO_FORMAT"); char extra;
        int size = get_image_size(path);
        if (!format || sscanf(format, "%u,%u%c", &s->pcm_rate, &s->pcm_channels, &extra) != 2 ||
            !s->pcm_rate || s->pcm_rate > 192000 || !s->pcm_channels || s->pcm_channels > 2 ||
            size < 0 || size > 64000000 || size % (2 * s->pcm_channels)) {
            audio_error(s, "invalid PCM16 input format or size");
        }
        s->pcm_length = size; s->pcm_input = g_malloc(MAX(1, size));
        if (load_image_size(path, s->pcm_input, size) != size) { audio_error(s, "cannot load PCM input"); }
    }
    s->soc.codec.pcm_opaque = s;
    s->soc.codec.input = pcm_input; s->soc.codec.output = pcm_output;
}

static void dump_memory(ArcsMachine *s)
{
    const char *directory = getenv("ARCS_QEMU_MEMORY");
    if (!directory) { return; }
    MemoryRegion *regions[] = { &s->soc.memory[0], &s->soc.memory[1], &s->soc.memory[2],
                               &s->soc.memory[3], &s->soc.memory[4], &s->psram.ram };
    for (unsigned i = 0; i < G_N_ELEMENTS(regions); i++) {
        MemoryRegion *mr = regions[i];
        g_autofree char *path = g_strdup_printf("%s/%s.bin", directory, memory_region_name(mr));
        FILE *f = fopen(path, "wb");
        if (!f) { perror("ARCS memory dump"); exit(1); }
        size_t length = memory_region_size(mr);
        if (fwrite(memory_region_get_ram_ptr(mr), 1, length, f) != length || fclose(f)) {
            perror("ARCS memory dump"); exit(1);
        }
    }
}

static char *input_status(ArcsMachine *s, bool ended)
{
    const char *status = !s->input_sequence ? "idle" : s->input_error ? "failed" :
        s->input_cancelled ? "cancelled" : s->pcm_position == s->pcm_length ? "completed" :
        ended ? "interrupted" : "running";
    return g_strdup_printf("{\"sequence\":%" PRIu64 ",\"samples\":%zu,\"consumed\":%zu,"
        "\"status\":\"%s\",\"error\":\"%s\"}", s->input_sequence, s->pcm_length / 2,
        s->pcm_position / 2, status, s->input_error ? s->input_error : "");
}

static void report(void *opaque, const char *status)
{
    ArcsMachine *s = opaque;
    if (!s->report || s->reported) { return; }
    FILE *f = !strcmp(s->report, "-") ? stdout : fopen(s->report, "w");
    if (!f) { perror("ARCS report"); exit(1); }
    s->reported = true;
    button_cancel(s, "run-ended", true);
    g_autofree char *events = event_get(OBJECT(s), NULL);
    g_autofree char *sequence = button_sequence_get(OBJECT(s), NULL);
    lisa_host_audio_finish(&s->host_audio, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    desktop_capture(s);
    listenai_signal_trace_stop(&s->board.signal_trace, "runtime-ended");
    if (s->board.signal_trace.id[0]) {
        g_autofree char *trace = listenai_signal_trace_json(&s->board.signal_trace);
        fprintf(f, "{\"signal_trace\":%s,", trace);
    } else { fputc('{', f); }
    fprintf(f, "\"chip_roms\":{\"ap\":{\"address\":0,\"size\":65536,\"sha256\":\"%s\"},"
            "\"cp\":{\"address\":2097152,\"size\":32768,\"sha256\":\"%s\"}},",
            arcs_soc_rom_sha256(0), arcs_soc_rom_sha256(1));
    g_autofree char *input = input_status(s, true);
    fprintf(f, "\"audio_input\":%s,\"events\":%s,\"button_sequence\":%s,", input, events, sequence);
    fprintf(f, "\"status\":\"%s\",\"virtual_ns\":%" PRId64
            ",\"wall_seconds\":%.9f,\"aggregate_instructions\":%" PRId64 ",\"cores\":[",
            status, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
            (g_get_monotonic_time() - s->started) / 1000000.0,
            icount_enabled() ? icount_get_raw() : 0);
    for (unsigned i = 0; i < 2; i++) {
        CPURISCVState *env = &s->soc.cpu[i].env;
        NucleiN300State *n = env->nuclei_state;
        fprintf(f, "%s{\"hart\":%u,\"pc\":%u,\"a0\":%u,\"mcause\":%u,\"mepc\":%u,"
                "\"instructions\":%" PRId64 ",\"mtval\":%u,\"exceptions\":%" PRIu64 ",\"interrupts\":%" PRIu64 ",\"gpr\":[",
                i ? "," : "", i, (uint32_t)env->pc, (uint32_t)env->gpr[10],
                (uint32_t)env->mcause, (uint32_t)env->mepc,
                qatomic_read_i64(&CPU(&s->soc.cpu[i])->icount_executed), (uint32_t)env->mtval,
                n->exceptions, n->interrupts);
        for (unsigned g = 0; g < 32; g++) {
            fprintf(f, "%s%u", g ? "," : "", (uint32_t)env->gpr[g]);
        }
        ArcsTimer *t = &s->soc.timer[i];
        fprintf(f, "],\"mstatus\":%" PRIu64 ",\"mtvec\":%u,\"clic_level\":%u,\"clic_threshold\":%u,"
                "\"timer_irq\":[%u,%u,%u,%u],\"mtime\":{\"value\":%" PRIu64 ",\"phase\":%" PRIu64
                ",\"epoch\":%" PRId64 ",\"compare\":%" PRIu64 ",\"frequency\":%u,\"control\":%u,\"clock\":%s}}",
                (uint64_t)env->mstatus, (uint32_t)env->mtvec, n->level, n->threshold,
                n->irq[7][0], n->irq[7][1], n->irq[7][2], n->irq[7][3],
                t->value, t->phase, t->epoch, t->compare, t->frequency, t->control,
                t->clock_enabled ? "true" : "false");
    }
    fprintf(f, "],\"uart_tx_bytes\":[%" PRIu64 ",%" PRIu64 ",%" PRIu64 "],\"spi_frames\":[%" PRIu64 ",%" PRIu64 ",%" PRIu64 "]",
            s->soc.uart[0].device.tx_bytes, s->soc.uart[1].device.tx_bytes, s->soc.uart[2].device.tx_bytes,
            s->soc.spi[0].device.frames, s->soc.spi[1].device.frames, s->soc.spi[2].device.frames);
    if (CPU(&s->soc.cpu[0])->icount_hz) {
        fprintf(f, ",\"cpu_clock_experiment\":[");
        for (unsigned i = 0; i < 2; i++) {
            CPUState *cpu = CPU(&s->soc.cpu[i]);
            int64_t frontier_ns;
            uint64_t phase;
            icount_clock_snapshot(cpu, &frontier_ns, &phase);
            fprintf(f, "%s{\"hz\":%" PRIu64 ",\"hz_numerator\":%" PRIu64
                    ",\"hz_denominator\":%u,\"frontier_ns\":%" PRId64
                    ",\"phase\":%" PRIu64 ",\"cycles\":%" PRId64 "}",
                    i ? "," : "", cpu->icount_hz / cpu->icount_hz_den,
                    cpu->icount_hz, cpu->icount_hz_den, frontier_ns, phase,
                    icount_get_cpu_cycles(cpu));
        }
        fprintf(f, "]");
    }
    if (s->soc.sysctl.follow_hclk) {
        ArcsSysctl *c = &s->soc.sysctl;
        fprintf(f, ",\"soc_clock_experiment\":{\"hclk_n\":%u,\"hclk_m\":%u,"
                "\"changes\":%" PRIu64 ",\"bus_cfg0\":%u,\"syspll_cfg0\":%u,"
                "\"syspll_cfg1\":%u,\"syspll_cfg4\":%u}",
                c->hclk_n, c->hclk_m, c->hclk_changes, c->pll_regs[0],
                c->pll_regs[2], c->pll_regs[3], c->pll_regs[6]);
    }
    if (s->screen) {
        fprintf(f, ",\"screen\":"); listenai_board_panel_report(&s->board, f);
        const char *path = getenv("ARCS_QEMU_SCREEN");
        if (path) { listenai_board_panel_save(&s->board, path); }
    }
    LisemLunaStatus luna = lisem_luna_status(s->soc.luna.backend);
    fprintf(f, ",\"luna\":{\"completed\":%" PRIu64 ",\"busy\":%s,\"api\":%u,\"param\":%u}",
            luna.completed, luna.busy ? "true" : "false", luna.api, luna.param);
    fprintf(f, ",\"wifi_dma\":{\"bytes\":%" PRIu64 ",\"descriptors\":%" PRIu64
            ",\"pending\":%u,\"unmask\":%u,\"root\":%u,\"intc_raw\":%" PRIu64 "}",
            s->soc.wifi_dma.bytes, s->soc.wifi_dma.descriptors, s->soc.wifi_dma.pending,
            s->soc.wifi_dma.unmask, s->soc.wifi_dma.roots[4], s->soc.wifi.raw);
    fprintf(f, ",\"audio\":{\"adc_frames\":%" PRIu64 ",\"dac_samples\":%" PRIu64
            ",\"underruns\":%" PRIu64 ",\"dma_bytes\":%" PRIu64 ",\"dma_blocks\":%" PRIu64
            ",\"input_frames\":%" PRIu64 ",\"output_samples\":%u,\"output_rate\":%u,\"nonzero_samples\":%" PRIu64 "}",
            s->soc.codec.adc_frames, s->soc.codec.dac_samples, s->soc.codec.underruns,
            s->soc.gpdma.bytes, s->soc.gpdma.blocks, s->input_frames,
            (unsigned)s->output_samples, s->output_rate, s->nonzero_samples);
    fprintf(f, ",\"wifi_tx\":{\"captured\":%u,\"ac1_completed\":%" PRIu64
            ",\"ac3_completed\":%" PRIu64 ",\"busy\":[%s,%s]}", s->wifi_frames,
            s->soc.wifi.tx[0].completed, s->soc.wifi.tx[1].completed,
            s->soc.wifi.tx[0].current ? "true" : "false", s->soc.wifi.tx[1].current ? "true" : "false");
    fprintf(f, ",\"wifi_rx\":{\"accepted\":%" PRIu64 ",\"filtered\":%" PRIu64 ",\"no_space\":%" PRIu64 "}",
            s->soc.wifi.rx_accepted, s->soc.wifi.rx_filtered, s->soc.wifi.rx_no_space);
    fprintf(f, ",\"wifi_power_save\":{\"state\":%u,\"doze_entries\":%" PRIu64
            ",\"timer_wakes\":%" PRIu64 ",\"software_wakes\":%" PRIu64
            ",\"wake_control\":%u,\"beacon_synced\":%s}",
            s->soc.wifi.core[0x38 / 4] & 15, s->soc.wifi.doze_entries,
            s->soc.wifi.doze_wakes, s->soc.wifi.software_wakes,
            s->soc.wifi.control[0x158 / 4], s->soc.wifi.beacon_synced ? "true" : "false");
    fprintf(f, ",\"hsu\":{\"completed\":%" PRIu64 ",\"bytes\":%" PRIu64 ",\"busy\":%s}",
            s->soc.hsu.completed, s->soc.hsu.bytes, s->soc.hsu.busy ? "true" : "false");
    fprintf(f, ",\"legacy_random_probe_reads\":%" PRIu64, s->soc.legacy_random_probe_reads);
    fprintf(f, ",\"rf_bypass_mock\":{\"completed\":%" PRIu64 "}", s->soc.wifi.bypass_completed);
    fprintf(f, ",\"trng\":{\"generated\":%" PRIu64 ",\"consumed\":%" PRIu64
            ",\"status_reads\":%" PRIu64 ",\"rejected_keys\":%" PRIu64 ",\"pending\":%s,\"ready\":%s}",
            s->soc.trng.generated, s->soc.trng.consumed, s->soc.trng.status_reads,
            s->soc.trng.rejected_keys, s->soc.trng.pending ? "true" : "false", s->soc.trng.ready ? "true" : "false");
    fprintf(f, ",\"host_network\":{\"enabled\":%s,\"transmitted\":%" PRIu64
            ",\"received\":%" PRIu64 ",\"dropped\":%" PRIu64 "}",
            s->network.enabled ? "true" : "false", s->network.transmitted, s->network.received,
            s->network.context ? s->network.dropped(s->network.context) : 0);
    arcs_network_save(&s->network, getenv("ARCS_QEMU_NETWORK_CAPTURE"));
    ArcsWiFiAP *ap = &s->access_points[0];
    fprintf(f, ",\"wifi_ap\":{\"running\":%s,\"associated\":%s,\"accepted\":%" PRIu64
            ",\"dropped\":%" PRIu64 ",\"retried\":%" PRIu64 ",\"queued\":%u,\"dhcp_offers\":%" PRIu64 ",\"dhcp_acks\":%" PRIu64 "}",
            ap->running ? "true" : "false", ap->associated ? "true" : "false", ap->accepted,
            ap->dropped, ap->retried, ap->queue.length, ap->dhcp_offers, ap->dhcp_acks);
    fprintf(f, ",\"wifi_security\":{\"authorized\":%s,\"authentication_failures\":%" PRIu64
            ",\"mic_failures\":%" PRIu64 ",\"authentication_requests\":%" PRIu64
            ",\"association_requests\":%" PRIu64 ",\"association_status\":%u"
            ",\"association_rejections\":%" PRIu64 ",\"last_association_rejection\":%u"
            ",\"handshake_state\":%u,\"eapol_received\":%" PRIu64
            ",\"station_rsn_size\":%u,\"station_rsn_caps\":%u}",
            ap->authorized ? "true" : "false", ap->authentication_failures,
            ap->mic_failures, ap->authentication_requests, ap->association_requests,
            ap->association_status, ap->association_rejections, ap->last_association_rejection,
            ap->handshake_state, ap->eapol_received,
            ap->station_rsn_size, ap->station_rsn_caps);
    fprintf(f, ",\"bluetooth\":{\"captured\":%" PRIu64 ",\"submitted\":%" PRIu64
            ",\"completed\":%" PRIu64 ",\"fifo_count\":%u}", s->ble_frames,
            s->soc.bluetooth.submitted, s->soc.bluetooth.completed, s->soc.bluetooth.fifo_count);
    fprintf(f, ",\"bluetooth_rx\":{\"accepted\":%" PRIu64 ",\"no_space\":%" PRIu64
            ",\"invalid\":%" PRIu64 ",\"filtered\":%" PRIu64 "}",
            s->soc.bluetooth.rx_accepted, s->soc.bluetooth.rx_no_space,
            s->soc.bluetooth.rx_invalid, s->soc.bluetooth.rx_filtered);
    fprintf(f, ",\"bluetooth_link\":{\"acknowledged\":%" PRIu64 ",\"retransmissions\":%" PRIu64 "}",
            s->soc.bluetooth.tx_acknowledged, s->soc.bluetooth.retransmissions);
    fprintf(f, ",\"bluetooth_channel_diagnostic_reads\":%" PRIu64, s->soc.bluetooth.channel_status_reads);
    lisa_host_audio_report(&s->host_audio, f);
    fprintf(f, "}\n");
    if (f == stdout) { fflush(f); } else { fclose(f); }
    pcm_save(s);
    const char *capture = getenv("ARCS_QEMU_WIFI_CAPTURE");
    if (capture && s->wifi_capture && !g_file_set_contents(capture,
        (const char *)s->wifi_capture->data, s->wifi_capture->len, NULL)) {
        error_report("Cannot save ARCS Wi-Fi capture"); exit(1);
    }
    dump_memory(s);
    const char *ble_capture = getenv("ARCS_QEMU_BLE_CAPTURE");
    if (ble_capture && s->ble_capture && !g_file_set_contents(ble_capture,
        s->ble_capture->str, s->ble_capture->len, NULL)) {
        error_report("Cannot save ARCS BLE capture"); exit(1);
    }
}

static bool lcd_route_valid(void *opaque)
{
    ArcsMachine *s = opaque;
    if (s->evb) {
        return arcs_pinmux_function(&s->soc.pinmux[0], 35, 6) &&
               arcs_pinmux_function(&s->soc.pinmux[0], 33, 6);
    }
    return arcs_pinmux_function(&s->soc.pinmux[0], 24, 5) &&
           arcs_pinmux_function(&s->soc.pinmux[0], 25, 5);
}

static void lcd_cs(void *opaque, int pin, int level)
{
    ArcsMachine *s = opaque;
    arcs_pinmux_output(&s->soc.pinmux[0], s->evb ? 37 : 22, s->evb ? 0 : 5, level);
}

static void backlight(void *opaque)
{
    ArcsMachine *s = opaque;
    if (s->screen && !s->board.epaper) {
        serial_lcd_backlight(s->screen, arcs_board_backlight(&s->board, &s->soc));
    }
}

static void backlight_pad(void *opaque, int pin, int level) { backlight(opaque); }

static void connect_panel(ArcsMachine *s)
{
    DeviceState *soc = DEVICE(&s->soc);
    ListenaiBoard *b = &s->board;
    if (!b->panel) { return; }
    s->screen = listenai_board_panel_new(b, OBJECT(s));
    listenai_board_panel_failure_callback(b, report, s);
    unsigned spi = s->evb ? 1 : 0;
    if (b->configured) {
        arcs_board_attach_spi(b, &s->soc, s->screen);
    } else {
        ssi_realize_and_unref(s->screen, s->soc.spi[spi].device.bus, &error_fatal);
        s->soc.spi[spi].device.route_valid = lcd_route_valid;
        s->soc.spi[spi].device.route_opaque = s;
    }
    /* Mini routes CS through the SPI peripheral function. EVB uses a GPIO
     * software CS on B5, so leaving the SPI CS output disconnected preserves
     * the firmware's GPIO writes. */
    if (!s->evb && !b->configured) {
        qdev_connect_gpio_out_named(soc, "spi-cs", spi, qemu_allocate_irq(lcd_cs, s, 0));
    }
    listenai_board_panel_wire(b, soc, s->screen);
    if (!b->epaper) {
        listenai_board_connect_gpio(b, DEVICE(&s->soc), b->backlight_pad, qemu_allocate_irq(backlight_pad, s, 0));
        s->soc.gpt.changed = backlight; s->soc.gpt.opaque = s;
    }
}

/* LS26 1-bit TF route. CMD and CLK operate before the card uses DAT0. */
static bool sd_pads_selected(void *opaque, bool data)
{
    ArcsMachine *s = opaque;
    return arcs_pinmux_function(&s->soc.pinmux[0], 6, 15) &&
           arcs_pinmux_function(&s->soc.pinmux[0], 7, 15) &&
           (!data || arcs_pinmux_function(&s->soc.pinmux[0], 5, 15));
}

static bool extio_route(void *opaque)
{
    ArcsMachine *s = opaque;
    return arcs_pinmux_function(&s->soc.pinmux[0], s->board.extio_scl, 8) &&
           arcs_pinmux_function(&s->soc.pinmux[0], s->board.extio_sda, 8);
}

static bool ls8500_route(void *opaque)
{
    ArcsMachine *s = opaque;
    return arcs_pinmux_function(&s->soc.pinmux[0], s->board.ls8500_scl, 8) &&
           arcs_pinmux_function(&s->soc.pinmux[0], s->board.ls8500_sda, 8);
}

static bool fs1815_route(void *opaque)
{
    ArcsMachine *s = opaque;
    return arcs_pinmux_function(&s->soc.pinmux[0], s->board.fs1815_scl, 8) &&
           arcs_pinmux_function(&s->soc.pinmux[0], s->board.fs1815_sda, 8);
}

static bool typec_route(void *opaque)
{
    ArcsMachine *s = opaque;
    return arcs_pinmux_function(&s->soc.pinmux[0], s->board.typec_scl, 8) &&
           arcs_pinmux_function(&s->soc.pinmux[0], s->board.typec_sda, 8);
}

static bool camera_clock(ArcsMachine *s)
{
    return s->soc.dvp.clock && (s->soc.dvp.regs[0x10 / 4] & 1) &&
        arcs_pinmux_function(&s->soc.pinmux[0], s->board.camera_pads[LISTENAI_CAM_MCLK], 16);
}

static void camera_clock_changed(void *opaque)
{
    ArcsMachine *s = opaque;
    arcs_dvp_sync(&s->soc);
    bool clock = camera_clock(s);
    if (s->soc.dvp.capturing) {
        for (unsigned pin = 10; pin <= 20; pin++) {
            if (!arcs_pinmux_function(&s->soc.pinmux[0], pin, 16)) {
                arcs_soc_fail(&s->soc, 0x47500000 + pin * 4, 4, true,
                              s->soc.pinmux[0].config[pin]);
            }
        }
    }
    if (s->board.camera_bf3901) {
        uint64_t hz = clock ? arcs_hclk_hz(&s->soc) /
            (2 * ((s->soc.dvp.regs[0x18 / 4] & 63) + 1)) : 0;
        bf3901_set_clock(s->camera, hz);
        return;
    }
    if (s->board.camera_ov2659) {
        ov2659_set_clock(s->camera, clock);
    } else {
        gc0328_set_clock(s->camera, clock);
    }
    if (!clock) {
        timer_del(s->soc.dvp.event);
        s->soc.dvp.capturing = false;
    } else { arcs_dvp_source_changed(&s->soc); }
}

static void camera_sensor_changed(void *opaque, bool interrupted)
{
    ArcsMachine *s = opaque;
    if (interrupted) {
        arcs_dvp_sync(&s->soc);
        timer_del(s->soc.dvp.event); s->soc.dvp.capturing = false;
    }
    arcs_dvp_source_changed(&s->soc);
}

static void camera_pad(void *opaque, int pin, int level)
{
    camera_clock_changed(opaque);
}

static bool camera_sccb_route(void *opaque)
{
    ArcsMachine *s = opaque;
    if (s->board.configured) {
        return arcs_board_camera_route(&s->board, &s->soc);
    }
    if (s->evb) {
        return arcs_pinmux_function(&s->soc.pinmux[0], 22, 8) &&
               arcs_pinmux_function(&s->soc.pinmux[0], 23, 8);
    }
    /* Loss of the sensor clock during an owned SCCB transaction is not
     * approximated as successful data. An idle, unclocked sensor NACKs. */
    return (!i2c_bus_busy(s->soc.i2c[0].controller.bus) || camera_clock(s)) &&
           arcs_pinmux_function(&s->soc.pinmux[0], 38, 8) &&
           arcs_pinmux_function(&s->soc.pinmux[0], 39, 8);
}

static uint8_t camera_sample(void *opaque, unsigned byte, unsigned line)
{
    return gc0328_sample(opaque, byte, line);
}

static bool camera_begin(void *opaque, ArcsDVPFrame *frame, Error **errp)
{
    ArcsMachine *s = opaque;
    if (!camera_clock(s)) { return false; }
    if (listenai_camera_scene_receive(&s->camera_scene, errp) < 0) { return false; }
    for (unsigned pin = 10; pin <= 20; pin++) {
        if (!arcs_pinmux_function(&s->soc.pinmux[0], pin, 16)) {
            error_setg(errp, "Camera DVP pins are not routed to the receiver"); return false;
        }
    }
    uint64_t hz = arcs_hclk_hz(&s->soc) /
        (2 * ((s->soc.dvp.regs[0x18 / 4] & 63) + 1));
    if (!hz) { error_setg(errp, "Invalid camera MCLK"); return false; }
    if (s->board.camera_ov2659) {
        OV2659Output mode;
        if (!ov2659_begin_frame(s->camera, &mode, errp)) {
            return false;
        }
        unsigned polarity = s->soc.dvp.regs[0x14 / 4];
        if ((polarity & 6) != ((mode.invert_href << 2) | (mode.invert_vsync << 1))) {
            error_setg(errp, "Unsupported OV2659/DVP sync polarity mismatch");
            return false;
        }
        frame->width = mode.width; frame->height = mode.height; frame->bpp = 2;
        /* Use half PCLK periods and a rational clock to avoid rounding each
         * pixel. First HREF uses ideal horizontal blanking; porch distribution
         * is not calibrated for these scaled readout modes. */
        frame->hz = 2 * hz * mode.pll_multiplier;
        frame->byte_clocks = 2 * mode.pll_divisor;
        frame->sample_clocks = (polarity & 1) * mode.pll_divisor;
        frame->line_clocks = 2 * mode.hts * frame->byte_clocks;
        frame->lead_clocks = 2 * (mode.hts - mode.width) * frame->byte_clocks;
        frame->frame_clocks = mode.vts * frame->line_clocks;
        frame->sample = ov2659_sample;
        frame->opaque = s->camera;
        if (!mode.colorbar) {
            listenai_camera_scene_latch(&s->camera_scene);
        }
        return true;
    }
    unsigned sync = gc0328_sync_mode(s->camera);
    /* V_SYNC selects the frame edge, not the active level of the sync
     * pulse. With the normal low VSYNC pulse (0x46=2), its rising edge
     * starts the image interval. H_SYNC selects the active line level. */
    unsigned expected = ((sync & 1) << 2) | (!(sync & 2) << 1);
    unsigned polarity = s->soc.dvp.regs[0x14 / 4];
    if ((polarity & 6) != expected) {
        error_setg(errp, "Unsupported GC0328/DVP sync polarity mismatch"); return false;
    }
    uint64_t pixel, line, lead, total;
    if (!gc0328_frame_info(s->camera, &frame->width, &frame->height,
            &frame->bpp, &pixel, &line, &lead, &total, errp)) { return false; }
    /* Half-MCLK units preserve both sampling edges. The ideal digital
     * source is stable for the pixel period; falling-edge sampling arrives
     * half a PCLK later, and sensor PCLK inversion exchanges these phases. */
    frame->hz = hz * 2; frame->byte_clocks = pixel;
    frame->sample_clocks = ((polarity ^ (sync >> 2)) & 1) * (pixel / 2);
    frame->line_clocks = line * 2; frame->lead_clocks = lead * 2;
    frame->frame_clocks = total * 2;
    if (frame->line_clocks < frame->width * frame->bpp * frame->byte_clocks ||
        frame->frame_clocks < frame->lead_clocks + frame->height * frame->line_clocks) {
        error_setg(errp, "Unsupported GC0328 line/frame timing"); return false;
    }
    frame->sample = camera_sample; frame->opaque = s->camera;
    listenai_camera_scene_latch(&s->camera_scene);
    return true;
}

static void camera_source_changed(void *opaque)
{
    arcs_dvp_source_changed(&((ArcsMachine *)opaque)->soc);
}

static bool camera_receiver_enabled(void *opaque)
{
    return arcs_dvp_enabled(&((ArcsMachine *)opaque)->soc.dvp);
}

static bool serial_camera_prepare(void *opaque, Error **errp)
{
    ArcsMachine *s = opaque;
    if (listenai_camera_scene_receive(&s->camera_scene, errp) < 0) { return false; }
    listenai_camera_scene_latch(&s->camera_scene);
    return true;
}

static void serial_camera_changed(void *opaque)
{
    camera_clock_changed(opaque);
}

static bool serial_camera_enabled(void *opaque)
{
    ArcsMachine *s = opaque;
    for (unsigned i = 0; i < 3; i++) {
        ArcsSPI *spi = &s->soc.spi[i];
        if ((spi->device.regs[0x10 / 4] & 4) &&
            spi->device.callbacks.clock_rate(spi->device.callbacks.opaque) &&
            arcs_spi_pad_selected(spi, LISTENAI_SPI_CLOCK, s->board.camera_pads[LISTENAI_CAM_PCLK]) &&
            arcs_spi_pad_selected(spi, LISTENAI_SPI_MOSI, s->board.camera_pads[LISTENAI_CAM_D0]) &&
            ((spi->device.regs[0x30 / 4] & (1u << 21)) ||
             arcs_spi_pad_selected(spi, LISTENAI_SPI_CS, s->board.camera_pads[LISTENAI_CAM_VSYNC]))) {
            return true;
        }
    }
    return false;
}

static void serial_camera_sync(void *opaque)
{
    ArcsMachine *s = opaque;
    bf3901_sync(s->camera);
}

static unsigned serial_camera_batch(void *opaque, bool next_clock)
{
    ArcsMachine *s = opaque;
    unsigned clock = s->board.camera_pads[LISTENAI_CAM_PCLK];
    unsigned data = s->board.camera_pads[LISTENAI_CAM_D0];
    unsigned pads[] = { clock, data };
    for (unsigned n = 0; n < ARRAY_SIZE(pads); n++) {
        unsigned pad = pads[n];
        ArcsGPIO *gpio = &s->soc.gpio[pad / 32];
        /* Physical edge observers require the original event stream. GPIO
         * polling instead synchronizes the source at the actual read time. */
        unsigned bit = pad % 32;
        if (gpio->observe || (gpio->regs[0x50 / 4] & (1u << bit)) ||
            ((gpio->regs[0x54 / 4 + bit / 8] >> (4 * (bit % 8))) & 7) ||
            s->soc.pad_out[pad]) {
            return 1;
        }
    }
    for (unsigned i = 0; i < 3; i++) {
        ArcsSPI *spi = &s->soc.spi[i];
        if (arcs_spi_pad_selected(spi, LISTENAI_SPI_CLOCK, clock) &&
            arcs_spi_pad_selected(spi, LISTENAI_SPI_MOSI, data)) {
            s->serial_camera_spi = spi;
            return listenai_spi_defer_edges(&spi->device, next_clock);
        }
    }
    return 1;
}

/* The batch predicate excludes GPIO triggers and every other pad consumer.
 * Keep the sampled pad level, then deliver the same edges to the receiver
 * without repeating the unchanged mux fanout for each serial bit. */
static void serial_camera_pin(void *opaque, unsigned pin, bool level)
{
    ArcsMachine *s = opaque;
    unsigned pad = s->board.camera_pads[pin == 1 ? LISTENAI_CAM_PCLK : LISTENAI_CAM_D0];
    ArcsGPIO *gpio = &s->soc.gpio[pad / 32];
    uint32_t mask = 1u << (pad % 32);
    gpio->inputs = level ? gpio->inputs | mask : gpio->inputs & ~mask;
    listenai_spi_pin_input(&s->serial_camera_spi->device,
                          pin == 1 ? LISTENAI_SPI_CLOCK : LISTENAI_SPI_MOSI,
                          level);
}

static void connect_camera(ArcsMachine *s)
{
    if (!s->board.camera) { return; }
    unsigned i2c = s->board.camera_i2c;
    I2CSlave *sensor = i2c_slave_new(
        s->board.camera_bf3901 ? TYPE_BF3901 :
        s->board.camera_ov2659 ? TYPE_OV2659 : TYPE_GC0328,
        s->board.camera_bf3901 ? 0x6e : s->board.camera_ov2659 ? 0x30 : 0x21);
    s->camera = DEVICE(sensor);
    object_property_add_child(OBJECT(s), "camera", OBJECT(sensor));
    i2c_slave_realize_and_unref(sensor, s->soc.i2c[i2c].controller.bus, &error_fatal);
    listenai_board_camera_wire(&s->board, DEVICE(&s->soc), s->camera);
    s->soc.i2c[i2c].controller.route_valid = camera_sccb_route;
    s->soc.i2c[i2c].controller.route_opaque = s;
    if (s->board.camera_bf3901) {
        s->soc.dvp.clock_changed = camera_clock_changed;
        s->soc.dvp.opaque = s;
        arcs_board_connect_pad(&s->soc, s->board.camera_pads[LISTENAI_CAM_MCLK],
                              qemu_allocate_irq(camera_pad, s, 0));
        static const unsigned outputs[] = { LISTENAI_CAM_VSYNC, LISTENAI_CAM_PCLK, LISTENAI_CAM_D0 };
        for (unsigned i = 0; i < ARRAY_SIZE(outputs); i++) {
            qdev_connect_gpio_out_named(s->camera, "serial", i,
                qdev_get_gpio_in_named(DEVICE(&s->soc), "pad-in", s->board.camera_pads[outputs[i]]));
        }
        bf3901_set_prepare(s->camera, serial_camera_prepare, s);
        s->soc.pinmux[0].sync_inputs = serial_camera_sync;
        s->soc.pinmux[0].sync_opaque = s;
        for (unsigned i = 0; i < 3; i++) {
            s->soc.spi[i].device.sync_input = serial_camera_sync;
            s->soc.spi[i].device.sync_opaque = s;
        }
        bf3901_set_batch_edges(s->camera, serial_camera_batch, serial_camera_pin, s);
        listenai_camera_scene_init(&s->camera_scene, OBJECT(s), s->camera,
            bf3901_set_frame, bf3901_clear_frame, getenv("ARCS_QEMU_CAMERA_SHM"),
            serial_camera_changed, serial_camera_enabled, s);
        camera_clock_changed(s);
        return;
    }
    s->soc.dvp.begin_frame = camera_begin;
    s->soc.dvp.clock_changed = camera_clock_changed;
    s->soc.dvp.opaque = s;
    if (s->board.camera_ov2659) {
        ov2659_set_notify(s->camera, camera_sensor_changed, s);
    } else {
        gc0328_set_notify(s->camera, camera_sensor_changed, s);
    }
    arcs_board_connect_pad(&s->soc, s->board.camera_pads[LISTENAI_CAM_MCLK],
                          qemu_allocate_irq(camera_pad, s, 0));
    listenai_camera_scene_init(&s->camera_scene, OBJECT(s), s->camera,
        s->board.camera_ov2659 ? ov2659_set_frame : gc0328_set_frame,
        s->board.camera_ov2659 ? ov2659_clear_frame : gc0328_clear_frame,
        getenv("ARCS_QEMU_CAMERA_SHM"), camera_source_changed, camera_receiver_enabled, s);
    camera_clock_changed(s);
}

static bool touch_route(void *opaque)
{
    ArcsMachine *s = opaque;
    return arcs_pinmux_function(&s->soc.pinmux[0], s->board.touch_scl, 8) &&
           arcs_pinmux_function(&s->soc.pinmux[0], s->board.touch_sda, 8);
}

static void connect_touch(ArcsMachine *s)
{
    s->touch = listenai_board_touch_new(&s->board, OBJECT(s), DEVICE(&s->soc),
                                        s->soc.i2c[s->board.touch_i2c].controller.bus);
    if (s->board.configured && (!s->camera || s->board.touch_i2c != s->board.camera_i2c)) {
        s->soc.i2c[s->board.touch_i2c].controller.route_valid = touch_route;
        s->soc.i2c[s->board.touch_i2c].controller.route_opaque = s;
    }

}

static void finish(void *opaque)
{
    /* A timer may run on the shared TCG thread. vm_stop() then queues the
     * VM transition and stops only current_cpu; pause both harts before the
     * final report so its peer cannot produce more PCM while shutdown waits.
     * QTest drives its clock inside this callback and has no executing CPUs. */
    if (!qtest_enabled()) {
        CPUState *cpu;
        CPU_FOREACH(cpu) {
            cpu_pause(cpu);
        }
        vm_stop(RUN_STATE_PAUSED);
    }
    report(opaque, "budget-complete");
    qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
}

static void power_button_update(void *opaque)
{
    ArcsMachine *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool pressed = now >= s->press_ns && now < s->release_ns;
    /* Active-low PB4 is a board input, including across a warm reset. */
    if (s->board.configured) {
        if (!s->board.button_count) { return; }
        ListenaiBoardButton *b = &s->board.buttons[0];
        if (b->analog) { keypad_drive(s); }
        else { listenai_board_gpio_input(&s->board, DEVICE(&s->soc), b->pad,
                                        pressed ? b->pressed_level : b->released_level); }
    } else {
        qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->soc), "pad-in", 36), !pressed);
    }
    timer_del(s->power_button);
    if (now < s->press_ns) { timer_mod(s->power_button, s->press_ns); }
    else if (now < s->release_ns) { timer_mod(s->power_button, s->release_ns); }
}

static void boot_pin_release(void *opaque)
{
    ArcsMachine *s = opaque;
    s->boot_asserted = false;
    qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->soc), "pad-in", 3), 1);
}

static bool boot_pin_get(Object *obj, Error **errp)
{
    return ARCS_MACHINE(obj)->boot_asserted;
}

static void boot_pin_set(Object *obj, bool asserted, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    if (s->boot_pin) {
        error_setg(errp, "Timed BOOT input cannot be combined with host control");
        return;
    }
    s->boot_asserted = asserted;
    /* Mini UART0 DTR drives BOOT/PA3 active low. */
    qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->soc), "pad-in", 3), !asserted);
}

static void signals_apply(ArcsMachine *s)
{
    listenai_board_inputs_apply(&s->board, &s->inputs, DEVICE(&s->soc));
    s->soc.adc.voltage_mask = s->inputs.adc_mask;
    memcpy(s->soc.adc.voltage_uv, s->inputs.adc_uv, sizeof(s->inputs.adc_uv));
    keypad_drive(s);
}

static void signals_set(Object *obj, const char *value, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    if (listenai_board_inputs_parse(&s->board, &s->inputs, value, 28, 10, 4, 10, errp)) {
        signals_apply(s);
    }
}

static void machine_reset(MachineState *machine, ResetType type)
{
    ArcsMachine *s = ARCS_MACHINE(machine);
    event_cancel(s, "reset");
    button_cancel(s, "reset", true);
    desktop_capture(s);
    s->desktop_pcm_written = 0;
    qemu_devices_reset(type);
    /* Live host input keeps its consumed position across guest warm resets. */
    if (!s->desktop_directory) { s->pcm_position = 0; }
    s->input_frames = s->nonzero_samples = s->output_samples = 0; s->output_rate = 0;
    s->output_last_ns = s->output_nonzero_ns = s->output_pa_samples = s->output_peak = 0;
    s->speaker_feedback = (PCMFeedback){0};
    lisa_host_audio_output_reset(&s->host_audio);
    if (s->pcm_output) { g_byte_array_set_size(s->pcm_output, 0); }
    if (s->wifi_capture) { reset_radio(s); }
    if (s->access_points[0].response) {
        for (unsigned i = 0; i < ARCS_WIFI_AP_MAX; i++) { arcs_wifi_ap_reset(&s->access_points[i]); }
        s->wifi_rx_status = "idle";
    }
    if (s->network.library) { arcs_network_reset(&s->network); }
    if (s->ble_capture) {
        g_string_truncate(s->ble_capture, 0); s->ble_frames = 0; s->ble_dropped = 0;
        if (s->ble_central) {
            listenai_ble_central_reset(s->ble_central);
        }
    }
    if (s->ble_input) { timer_del(s->ble_input); s->ble_input_status = "idle"; }
    listenai_br_peer_reset(s->br_peer);
    if (s->br_input) { timer_del(s->br_input); s->br_input_status = "idle"; }
    if (s->br_capture) {
        g_string_truncate(s->br_capture, 0); s->br_frames = s->br_dropped = 0;
        g_clear_pointer(&s->br_window, g_free);
    }
    /* Board inputs are applied after every chip has finished resetting. */
    listenai_board_pulls_apply(&s->board, DEVICE(&s->soc));
    listenai_board_rotaries_drive(&s->board);
    signals_apply(s);
    timer_mod(s->deadline, s->budget);
    if (s->power_button) { power_button_update(s); }
    if (s->evb) {
        button_drive(s, s->desktop_pressed);
    } else if (s->board.configured) {
        for (unsigned i = 0; i < s->board.button_count; i++) {
            ListenaiBoardButton *b = &s->board.buttons[i];
            if (!b->analog) {
                listenai_board_gpio_input(&s->board, DEVICE(&s->soc), b->pad,
                                           b->pressed ? b->pressed_level : b->released_level);
            }
        }
    } else if (s->desktop_directory) {
        qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->soc), "pad-in", 36), !s->desktop_pressed);
    }
    if (s->boot_pin) {
        s->boot_asserted = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) < s->boot_release_ns;
        if (s->boot_asserted) { timer_mod(s->boot_pin, s->boot_release_ns); }
    }
    qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->soc), "pad-in", 3), !s->boot_asserted);
    if (!s->started) { s->started = g_get_monotonic_time(); }
    listenai_signal_trace_stop(&s->board.signal_trace, "reset");
}

static void machine_init(MachineState *machine)
{
    ArcsMachine *s = ARCS_MACHINE(machine);
    uint64_t entry = 0;
    bool probe = getenv("ARCS_QEMU_PROBE_ENTRY") != NULL;
    unsigned boot_hart = getenv("ARCS_QEMU_BOOT_HART") ?
                         atoi(getenv("ARCS_QEMU_BOOT_HART")) : 0;
    if (!icount_enabled() && !qtest_enabled()) {
        error_report("ARCS bring-up requires fixed icount"); exit(1);
    }
    if (boot_hart > 1) { error_report("Invalid ARCS boot hart"); exit(1); }
    if (machine->kernel_filename || (probe && machine->firmware)) {
        error_report("Use qemu_run.py to load physical probe segments or Flash");
        exit(1);
    }
    if (probe) {
        entry = g_ascii_strtoull(getenv("ARCS_QEMU_PROBE_ENTRY"), NULL, 0);
    }
    s->budget = getenv("ARCS_QEMU_BUDGET_NS") ?
                g_ascii_strtoull(getenv("ARCS_QEMU_BUDGET_NS"), NULL, 10) : 1000000;
    s->report = getenv("ARCS_QEMU_REPORT");
    s->evb = !strcmp(object_get_typename(OBJECT(machine)), TYPE_ARCS_EVB_MACHINE);
    arcs_board_load(&s->board, s->evb);
    if (!strcmp(object_get_typename(OBJECT(machine)), TYPE_ARCS_BOARD_MACHINE) && !s->board.configured) {
        error_report("arcs-board requires a checked board assembly file"); exit(1);
    }
    arcs_xccela_init(&s->psram, s->board.psram_bytes);
    memory_region_add_subregion(get_system_memory(), 0x28000000, &s->psram.ram);
    bool persist = getenv("ARCS_QEMU_FLASH_PERSIST") != NULL;
    listenai_nor_init_capacity(&s->flash, NULL, "arcs-nor-cs0", 0x30000000,
                               machine->firmware, persist, s->board.nor_bytes[0]);
    if (s->board.nor_cs1) {
        listenai_nor_init_capacity(&s->flash_cs1, NULL, "arcs-nor-cs1",
                                   0x31000000,
                                   getenv("ARCS_QEMU_FLASH_CS1_IMAGE"), persist,
                                   s->board.nor_bytes[1]);
    }
    s->flash.xm25qh128c = s->board.nor_xm25qh128c[0];
    s->flash_cs1.xm25qh128c = s->board.nor_xm25qh128c[1];
    object_initialize_child(OBJECT(machine), "soc", &s->soc, TYPE_ARCS_SOC);
    qdev_prop_set_uint64(DEVICE(&s->soc), "entry", entry);
    qdev_prop_set_uint32(DEVICE(&s->soc), "boot-hart", boot_hart);
    qdev_prop_set_bit(DEVICE(&s->soc), "probe", probe);
    /* Mini's six-wire SD expansion has no mechanical card-detect connection. */
    qdev_prop_set_bit(DEVICE(&s->soc), "sd-no-card-detect", !s->board.sd_detect);
    s->soc.report = report;
    s->soc.report_opaque = s;
    s->soc.psram.chip = &s->psram;
    s->soc.flash.chips[0] = &s->flash;
    s->soc.flash.cs1_pad = s->board.nor_cs1_pad;
    if (s->board.nor_cs1) {
        s->soc.flash.chips[1] = &s->flash_cs1;
    }
    sysbus_realize(SYS_BUS_DEVICE(&s->soc), &error_fatal);
    listenai_board_attach_modem(&s->board, OBJECT(s), DEVICE(&s->soc),
                                s->board.modem_usb ? listenai_musb_downstream_init(&s->soc.usb, DEVICE(&s->soc)) : NULL);
    if (s->board.modem_uart) {
        arcs_uart_attach_peer(&s->soc, s->board.modem_uart,
                              s->board.modem_tx, s->board.modem_rx);
    }
    listenai_board_reset_init(&s->board, OBJECT(s),
                             qdev_get_gpio_in_named(DEVICE(&s->soc), "reset-n", 0));
    object_property_add_str(OBJECT(s), "x-lisa-signals", NULL, signals_set);
    object_property_add_bool(OBJECT(s), "x-arcs-boot-asserted", boot_pin_get, boot_pin_set);
    const char *boot_release = getenv("ARCS_QEMU_BOOT_RELEASE_NS");
    if (boot_release) {
        s->boot_release_ns = g_ascii_strtoull(boot_release, NULL, 10);
        if (s->boot_release_ns <= 0 || s->boot_release_ns >= s->budget) {
            error_report("BOOT release must be within the virtual run budget"); exit(1);
        }
        s->boot_pin = timer_new_ns(QEMU_CLOCK_VIRTUAL, boot_pin_release, s);
    }
    if (s->board.expander) {
        unsigned bus = s->board.extio_i2c;
        listenai_board_attach_extio(&s->board, OBJECT(s), s->soc.i2c[bus].controller.bus);
        s->soc.i2c[bus].controller.route_valid = extio_route;
        s->soc.i2c[bus].controller.route_opaque = s;
    }
    listenai_signal_trace_init(&s->board.signal_trace, OBJECT(s), OBJECT(&s->soc),
                              s->soc.gpio,
                              28, 10, s->board.extio);
    if (s->board.typec) {
        unsigned bus = s->board.typec_i2c;
        listenai_board_attach_typec(&s->board, OBJECT(s), DEVICE(&s->soc), s->soc.i2c[bus].controller.bus);
        s->soc.i2c[bus].controller.route_valid = typec_route;
        s->soc.i2c[bus].controller.route_opaque = s;
    }
    if (s->board.sd_single_lane) {
        SDHCIState *host = SYSBUS_SDHCI(s->soc.sd.host);
        host->pads_selected = sd_pads_selected;
        host->pads_opaque = s;
    }
    listenai_board_sd_wire(&s->board, DEVICE(&s->soc), s->soc.sd.host);
    connect_panel(s);
    listenai_board_display_observer_init(&s->board, OBJECT(s));
    s->board.output_duty = arcs_board_output_duty;
    s->board.output_opaque = &s->soc;
    listenai_board_rotaries_init(&s->board, OBJECT(s), DEVICE(&s->soc));
    connect_camera(s);
    if (s->board.touch) { connect_touch(s); }
    if (s->board.ls8500) {
        unsigned bus = s->board.ls8500_i2c;
        listenai_board_attach_ls8500(&s->board, OBJECT(s), DEVICE(&s->soc), s->soc.i2c[bus].controller.bus);
        s->soc.i2c[bus].controller.route_valid = ls8500_route;
        s->soc.i2c[bus].controller.route_opaque = s;
    }
    if (s->board.fs1815) {
        unsigned bus = s->board.fs1815_i2c;
        listenai_board_attach_fs1815(&s->board, OBJECT(s), s->soc.i2c[bus].controller.bus);
        s->soc.i2c[bus].controller.route_valid = fs1815_route;
        s->soc.i2c[bus].controller.route_opaque = s;
    }
    connect_pcm(s);
    listenai_board_attach_aw8737(&s->board, OBJECT(s), DEVICE(&s->soc));
    if (getenv("ARCS_QEMU_WIFI_CAPTURE")) {
        s->wifi_capture = g_byte_array_new(); reset_radio(s);
    }
    s->access_points_present = true;
    for (unsigned i = 0; i < ARCS_WIFI_AP_MAX; i++) {
        arcs_wifi_ap_init(&s->access_points[i], &s->soc.wifi);
        s->access_points[i].bssid[5] = i + 1;
    }
    s->wifi_rx_status = "idle";
    object_property_add_str(OBJECT(s), "wifi-rx", wifi_rx_get, wifi_rx_set);
    object_property_add_str(OBJECT(s), "wifi-ap", wifi_ap_get, wifi_ap_set);
    object_property_add_bool(OBJECT(s), "wifi-ap-present", wifi_ap_present_get, wifi_ap_present_set);
    const char *ssid = getenv("ARCS_QEMU_WIFI_AP");
    if (ssid) { wifi_ap_set(OBJECT(s), ssid, &error_fatal); }
    object_property_add_str(OBJECT(s), "wifi-environment", wifi_environment_get, wifi_environment_set);
    object_property_add_str(OBJECT(s), "wifi-status", wifi_status_get, NULL);
    object_property_add_str(OBJECT(s), "x-lisem-wifi-status", wifi_observation_get, NULL);
    const char *environment = getenv("ARCS_QEMU_WIFI_ENVIRONMENT");
    if (environment) { wifi_environment_set(OBJECT(s), environment, &error_fatal); }
    const char *network_library = getenv("ARCS_QEMU_NETWORK_LIBRARY");
    arcs_network_init(&s->network, &s->access_points[0], network_library,
                      g_strcmp0(getenv("ARCS_QEMU_NETWORK_LOOPBACK"), "1") == 0,
                      getenv("ARCS_QEMU_NETWORK_CAPTURE") != NULL);
    if (g_strcmp0(getenv("ARCS_QEMU_WIFI_AP_PRESENT"), "0") == 0) {
        wifi_ap_present_set(OBJECT(s), false, &error_fatal);
    }
    object_property_add_bool(OBJECT(s), "host-network", network_get, network_set);
    object_property_add_str(OBJECT(s), "host-network-version", network_version_get, NULL);
    s->soc.wifi.medium_opaque = s; s->soc.wifi.transmit = radio_transmit;
    s->ble_capture = g_string_new(NULL);
    s->soc.bluetooth.medium_opaque = s; s->soc.bluetooth.transmit = ble_transmit;
    s->br_peer = listenai_br_peer_new(br_peer_receive, s, &s->soc.bluetooth.epoch);
    object_property_add_str(OBJECT(s), "x-lisem-br-peer", br_peer_get, br_peer_set);
    s->br_capture = g_string_new(NULL);
    s->soc.bluetooth.br_transmit = br_transmit;
    s->soc.bluetooth.br_window = br_window;
    object_property_add_str(OBJECT(s), "br-window", br_window_get, NULL);
    s->soc.bluetooth.br_medium_opaque = s;
    object_property_add_str(OBJECT(s), "br-tx", br_capture_get, NULL);
    object_property_add_bool(OBJECT(s), "br-peer-stop", br_stop_get, br_stop_set);
    s->br_input = timer_new_ns(QEMU_CLOCK_VIRTUAL, br_input, s);
    s->br_input_status = "idle";
    object_property_add_str(OBJECT(s), "br-rx", br_input_get, br_input_set);
    object_property_add_str(OBJECT(s), "br-rx-stats", br_stats_get, NULL);
    s->ble_input = timer_new_ns(QEMU_CLOCK_VIRTUAL, ble_input, s);
    s->ble_central = listenai_ble_central_new(ble_central_receive, s,
                                             &s->soc.bluetooth.epoch);
    object_property_add_str(OBJECT(s), "x-lisem-ble-central",
                            ble_central_get, ble_central_set);
    s->ble_input_status = "idle";
    object_property_add_str(OBJECT(s), "ble-rx", ble_input_get, ble_input_set);
    object_property_add_str(OBJECT(s), "ble-tx", ble_capture_get, NULL);
    object_property_add_str(OBJECT(s), "ble-clock", ble_clock_get, NULL);
    object_property_add_bool(OBJECT(s), "ble-tx-stop", ble_stop_get, ble_stop_set);
    object_property_add_bool(OBJECT(s), "ble-peer-stop", ble_peer_stop_get, ble_peer_stop_set);
    const char *button = getenv("ARCS_QEMU_POWER_BUTTON");
    if (button) {
        char *end;
        s->press_ns = g_ascii_strtoll(button, &end, 10);
        if (end == button || *end != ',') {
            error_report("Invalid ARCS power button schedule"); exit(1);
        }
        const char *release = end + 1;
        s->release_ns = g_ascii_strtoll(release, &end, 10);
        if (end == release || *end || s->press_ns < 0 ||
            s->release_ns <= s->press_ns || s->release_ns >= s->budget) {
            error_report("Power button press/release must be inside the run budget"); exit(1);
        }
        s->power_button = timer_new_ns(QEMU_CLOCK_VIRTUAL, power_button_update, s);
    }
    s->deadline = timer_new_ns(QEMU_CLOCK_VIRTUAL, finish, s);
    desktop_init(s);
}

/* Host control only: QMP handlers run under the BQL. Snapshotting does not
 * advance guest clocks, complete operations or change guest-visible state. */
static void desktop_capture(ArcsMachine *s)
{
    if (!s->desktop_directory || !s->pcm_output) { return; }
    if (s->pcm_output->len > s->desktop_pcm_written) {
        if (s->desktop_rate && s->desktop_rate != s->output_rate) {
            error_report("ARCS desktop capture rate changed"); exit(1);
        }
        s->desktop_rate = s->output_rate;
        g_autofree char *audio = g_build_filename(s->desktop_directory, "audio.pcm", NULL);
        FILE *f = fopen(audio, "ab");
        size_t length = s->pcm_output->len - s->desktop_pcm_written;
        if (!f || fwrite(s->pcm_output->data + s->desktop_pcm_written, 1, length, f) != length || fclose(f)) {
            perror("ARCS desktop audio"); exit(1);
        }
        s->desktop_pcm_written += length;
    }
}

static char *desktop_snapshot(Object *obj, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    uint32_t driven[2], levels[2];
    for (unsigned i = 0; i < 2; i++) {
        arcs_gpio_outputs_snapshot(&s->soc.gpio[i], &driven[i], &levels[i]);
    }
    desktop_capture(s);
    g_autofree char *events = event_get(obj, errp);
    g_autofree char *sequence = button_sequence_get(obj, errp);
    g_autofree char *camera = listenai_camera_scene_status(&s->camera_scene);
    g_autofree char *wifi = arcs_wifi_environment_status(s->access_points);
    g_autofree char *input = input_status(s, false);
    g_autofree char *audio_output = g_strdup_printf("{\"samples\":%" PRIu64 ",\"nonzero_samples\":%" PRIu64
        ",\"last_sample_ns\":%" PRIu64 ",\"last_nonzero_ns\":%" PRIu64 ",\"peak\":%u,"
        "\"pa_samples\":%" PRIu64 ",\"pa_enabled\":%s}",
        s->output_samples, s->nonzero_samples, s->output_last_ns, s->output_nonzero_ns,
        s->output_peak, s->output_pa_samples, pa_enabled(s) ? "true" : "false");
    g_autofree char *controls = s->evb
        ? g_strdup_printf("{\"k1\":%s,\"k2\":%s,\"k3\":%s}",
                          evb_button_get(s, 0) ? "true" : "false",
                          evb_button_get(s, 1) ? "true" : "false",
                          evb_button_get(s, 2) ? "true" : "false")
        : g_strdup_printf("{\"function\":%s}", s->desktop_pressed ? "true" : "false");
    if (s->board.configured) {
        QDict *buttons = qdict_new();
        for (unsigned i = 0; i < s->board.button_count; i++) {
            ListenaiBoardButton *b = &s->board.buttons[i];
            qdict_put_bool(buttons, b->id, b->pressed);
        }
        GString *text = qobject_to_json(QOBJECT(buttons));
        g_free(controls);
        controls = g_string_free(text, false);
        qobject_unref(buttons);
    }
    QDict *devices = listenai_board_devices_snapshot(&s->board);
    GString *device_text = qobject_to_json(QOBJECT(devices));
    g_autofree char *device_json = g_string_free(device_text, false);
    qobject_unref(devices);
    QDict *display = listenai_board_display_snapshot(&s->board);
    GString *display_text = qobject_to_json(QOBJECT(display));
    g_autofree char *display_json = g_string_free(display_text, false);
    qobject_unref(display);
    return g_strdup_printf("{\"bluetooth_capture\":{\"frames\":%" PRIu64 ",\"retained\":%" PRIu64 ",\"dropped\":%" PRIu64 "},"
        "\"display\":%s,\"devices\":%s,\"audio_output\":%s,\"events\":%s,\"backend\":\"qemu\",\"wifi\":%s,\"wifi_ap_present\":%s,\"camera_input\":%s,\"button_sequence\":%s,"
        "\"controls\":{\"buttons\":%s},\"seconds\":%.9f,"
        "\"ap_exceptions\":%" PRIu64 ",\"exceptions\":%" PRIu64 ","
        "\"audio_samples\":%" PRIu64 ",\"audio_rate\":%u,\"input_busy\":%s,"
        "\"audio_input\":%s,"
        "\"input_skipped_frames\":%" PRIu64 ",\"input_dropped_frames\":%" PRIu64 ","
        "\"input_resyncs\":%" PRIu64 ",\"audio_input_enabled\":%s,"
        "\"pads\":{\"A\":{\"driven\":%u,\"levels\":%u},\"B\":{\"driven\":%u,\"levels\":%u}}}",
        s->ble_frames, MIN(s->ble_frames, UINT64_C(4096)), s->ble_dropped,
        display_json, device_json, audio_output, events, wifi, s->access_points_present ? "true" : "false",
        camera, sequence, controls,
        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9,
        ((NucleiN300State *)s->soc.cpu[0].env.nuclei_state)->exceptions,
        ((NucleiN300State *)s->soc.cpu[1].env.nuclei_state)->exceptions,
        s->desktop_samples, s->desktop_rate,
        !s->input_cancelled && !s->input_error && s->pcm_position < s->pcm_length ? "true" : "false",
        input,
        s->host_audio.stream ? lisa_audio_load(&s->host_audio.stream->input_skipped) : 0,
        s->host_audio.stream ? lisa_audio_load(&s->host_audio.stream->input_dropped) : 0,
        s->host_audio.stream ? lisa_audio_load(&s->host_audio.stream->input_resyncs) : 0,
        s->soc.codec.adc.rate && (s->soc.codec.regs[11] & 10) == 2 &&
        s->soc.apc.clock && (s->soc.apc.regs[0] & 1) && (s->soc.apc.regs[5] & 1) ? "true" : "false",
        driven[0], levels[0], driven[1], levels[1]);
}

static bool desktop_button_get(Object *obj, Error **errp)
{
    return ARCS_MACHINE(obj)->desktop_pressed;
}

static void keypad_drive(ArcsMachine *s)
{
    ListenaiBoard *b = &s->board;
    if (!b->keypad) { return; }
    s->soc.adc.voltage_mask |= 1u << b->keypad_channel;
    s->soc.adc.voltage_uv[b->keypad_channel] = listenai_board_keypad_voltage(b);
}

static void button_drive(ArcsMachine *s, bool pressed)
{
    s->desktop_pressed = pressed;
    if (s->board.configured) {
        if (s->button_id >= s->board.button_count) { return; }
        ListenaiBoardButton *b = &s->board.buttons[s->button_id];
        b->pressed = pressed;
        if (b->analog) { keypad_drive(s); }
        else { listenai_board_gpio_input(&s->board, DEVICE(&s->soc), b->pad,
                                        pressed ? b->pressed_level : b->released_level); }
        s->desktop_pressed = false;
        for (unsigned i = 0; i < s->board.button_count; i++) {
            s->desktop_pressed |= s->board.buttons[i].pressed;
        }
    } else if (s->evb) {
        static const int adc_codes[] = { 14, 319, 473 };
        s->evb_button_pressed = pressed;
        qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->soc), "adc-input", 4),
                     pressed ? adc_codes[MIN(s->button_id, 2u)] : 1023);
    } else {
        qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->soc), "pad-in", 36), !pressed);
    }
}

static bool evb_button_get(ArcsMachine *s, unsigned id)
{
    return s->evb && s->evb_button_pressed && s->button_id == id;
}

static void evb_button_set(ArcsMachine *s, unsigned id, bool pressed)
{
    if (!pressed && s->evb_button_pressed && s->button_id != id) { return; }
    event_cancel(s, "manual-input");
    button_cancel(s, "manual-input", false);
    s->button_id = id;
    button_drive(s, pressed);
}

static bool evb_k1_get(Object *obj, Error **errp)
{
    return evb_button_get(ARCS_MACHINE(obj), 0);
}

static bool evb_k2_get(Object *obj, Error **errp)
{
    return evb_button_get(ARCS_MACHINE(obj), 1);
}

static bool evb_k3_get(Object *obj, Error **errp)
{
    return evb_button_get(ARCS_MACHINE(obj), 2);
}

static void evb_k1_set(Object *obj, bool pressed, Error **errp)
{
    evb_button_set(ARCS_MACHINE(obj), 0, pressed);
}

static void evb_k2_set(Object *obj, bool pressed, Error **errp)
{
    evb_button_set(ARCS_MACHINE(obj), 1, pressed);
}

static void evb_k3_set(Object *obj, bool pressed, Error **errp)
{
    evb_button_set(ARCS_MACHINE(obj), 2, pressed);
}

static void button_cancel(ArcsMachine *s, const char *reason, bool release)
{
    if (!s->button_status || strcmp(s->button_status, "running")) { return; }
    timer_del(s->button_timer);
    if (release) { button_drive(s, false); }
    s->button_status = "cancelled";
    s->button_reason = reason;
    s->button_finished_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static bool selected_button_pressed(ArcsMachine *s)
{
    return s->board.configured && s->button_id < s->board.button_count
        ? s->board.buttons[s->button_id].pressed : s->desktop_pressed;
}

static void button_sequence_step(void *opaque)
{
    ArcsMachine *s = opaque;
    bool released = selected_button_pressed(s);
    button_drive(s, !released);
    if (released && ++s->button_completed == s->button_count) {
        s->button_status = "completed";
        s->button_finished_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        return;
    }
    /* Absolute virtual deadlines avoid accumulating callback latency. */
    s->button_next_ns += released ? s->button_gap_ns : s->button_hold_ns;
    timer_mod(s->button_timer, s->button_next_ns);
}

static char *button_sequence_get(Object *obj, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    return g_strdup_printf("{\"sequence\":%" PRIu64 ",\"button_id\":%u,\"status\":\"%s\","
        "\"reason\":\"%s\",\"count\":%u,\"completed\":%u,\"pressed\":%s,"
        "\"started_ns\":%" PRId64 ",\"finished_ns\":%" PRId64 "}",
        s->button_sequence, (s->evb || s->board.configured) ? s->button_id : UINT_MAX, s->button_status ? s->button_status : "idle",
        s->button_reason ? s->button_reason : "", s->button_count,
        s->button_completed, selected_button_pressed(s) ? "true" : "false",
        s->button_started_ns, s->button_finished_ns);
}

static void button_sequence_set(Object *obj, const char *value, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    g_auto(GStrv) fields = NULL;
    uint64_t count, hold, gap, id = 0;
    if (!strcmp(value, "cancel")) {
        button_cancel(s, "requested", true);
        return;
    }
    if (strlen(value) > 64) { goto invalid; }
    fields = g_strsplit(value, ",", -1);
    unsigned offset = g_strv_length(fields) == 4 ? 1 : 0;
    if ((g_strv_length(fields) != 3 && g_strv_length(fields) != 4) ||
        (offset && (!(s->evb || s->board.configured) || qemu_strtou64(fields[0], NULL, 10, &id))) ||
        qemu_strtou64(fields[offset], NULL, 10, &count) ||
        qemu_strtou64(fields[offset + 1], NULL, 10, &hold) ||
        qemu_strtou64(fields[offset + 2], NULL, 10, &gap) ||
        id >= (s->board.configured ? s->board.button_count : s->evb ? 3 : 1) ||
        !count || count > 32 || !hold || hold > 60000 || gap > 60000 ||
        (count > 1 && !gap) || count * hold + (count - 1) * gap > 60000) {
        goto invalid;
    }
    if (s->button_status && !strcmp(s->button_status, "running")) {
        error_setg(errp, "A button sequence is already running"); return;
    }
    if (s->board.configured ? s->board.buttons[id].pressed : s->desktop_pressed) {
        error_setg(errp, "Release the selected manual button before starting a sequence"); return;
    }
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t duration = (count * hold + (count - 1) * gap) * 1000000;
    if (now >= s->budget || duration >= s->budget - now) {
        error_setg(errp, "Button sequence exceeds the remaining virtual run budget"); return;
    }
    event_cancel(s, "manual-input");
    s->button_sequence++;
    s->button_id = id;
    s->button_count = count;
    s->button_completed = 0;
    s->button_hold_ns = hold * 1000000;
    s->button_gap_ns = gap * 1000000;
    s->button_started_ns = now;
    s->button_finished_ns = 0;
    s->button_status = "running";
    s->button_reason = "";
    button_drive(s, true);
    s->button_next_ns = now + s->button_hold_ns;
    timer_mod(s->button_timer, s->button_next_ns);
    return;
invalid:
    error_setg(errp, "Expected count,hold_ms,gap_ms: 1..32 presses, positive hold/gaps, at most 60000 ms total");
}

static void desktop_button_set(Object *obj, bool pressed, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    /* Transfer ownership without a release/press pulse on an already held key. */
    event_cancel(s, "manual-input");
    button_cancel(s, "manual-input", false);
    button_drive(s, pressed);
}

static void board_button_get(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    ListenaiBoardButton *b = opaque;
    bool pressed = b->pressed;
    visit_type_bool(v, name, &pressed, errp);
}

static void board_button_set(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    ListenaiBoardButton *b = opaque;
    ArcsMachine *s = b->owner;
    bool pressed;
    if (!visit_type_bool(v, name, &pressed, errp)) { return; }
    event_cancel(s, "manual-input");
    bool same = s->button_id == (unsigned)(b - s->board.buttons);
    button_cancel(s, "manual-input", !same);
    s->button_id = b - s->board.buttons;
    button_drive(s, pressed);
}

/* File I/O runs in the main-loop prefetch timer, never in the Codec callback.
 * Two seconds of bounded lookahead cover the 250 ms guest pacing lead. */
static void input_prefetch(void *opaque)
{
    ArcsMachine *s = opaque;
    if (!s->input_file) { return; }
    if (s->input_cancelled || s->input_error || s->pcm_position == s->pcm_length) {
        fclose(s->input_file); s->input_file = NULL;
        return;
    }
    while (s->input_loaded < s->pcm_length && s->input_loaded - s->pcm_position < 65536) {
        size_t at = s->input_loaded % 65536;
        size_t length = MIN(MIN(65536 - at, 65536 - (s->input_loaded - s->pcm_position)),
                            s->pcm_length - s->input_loaded);
        size_t n = fread(s->pcm_input + at, 1, length, s->input_file);
        s->input_loaded += n;
        if (n != length) { s->input_error = "Audio input file was truncated or unreadable"; break; }
    }
    timer_mod(s->input_prefetch, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 10);
}

static void desktop_input_file(Object *obj, const char *value, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    if (s->host_audio.stream && lisa_audio_load(&s->host_audio.stream->capture)) {
        error_setg(errp, "Microphone owns the ADC input for this run"); return;
    }
    if (!s->input_cancelled && !s->input_error && s->pcm_position < s->pcm_length) {
        error_setg(errp, "Previous ADC input is still being consumed"); return;
    }
    QObject *root = qobject_from_json(value, errp);
    if (!root) { return; }
    QDict *d = qobject_to(QDict, root);
    const char *path = d ? qdict_get_try_str(d, "path") : NULL;
    if (!path || !qdict_haskey(d, "offset") || !qdict_haskey(d, "length") ||
        !qobject_to(QNum, qdict_get(d, "offset")) || !qobject_to(QNum, qdict_get(d, "length"))) {
        error_setg(errp, "Expected audio file path, offset and length"); goto out;
    }
    int64_t offset = qdict_get_int(d, "offset"), length = qdict_get_int(d, "length");
    if (offset < 12 || offset > UINT32_MAX || length <= 0 || length > INT64_C(32000) * 86400 || length % 2) {
        error_setg(errp, "Invalid audio file range"); goto out;
    }
    FILE *file = fopen(path, "rb");
    if (!file) { error_setg_errno(errp, errno, "Cannot open audio file"); goto out; }
    if (fseeko(file, 0, SEEK_END) || ftello(file) < offset + length || fseeko(file, offset, SEEK_SET)) {
        fclose(file); error_setg(errp, "Truncated audio input file"); goto out;
    }
    if (s->input_file) { fclose(s->input_file); }
    s->input_file = file;
    g_free(s->pcm_input); s->pcm_input = g_malloc(65536);
    s->input_file_mode = true; s->input_loaded = 0; s->input_error = NULL;
    s->pcm_rate = 16000; s->pcm_channels = 1;
    s->pcm_length = length; s->pcm_position = 0;
    s->input_sequence++; s->input_cancelled = false;
    input_prefetch(s);
    icount_clock_audio_epoch();
out:
    qobject_unref(root);
}

static void desktop_input(Object *obj, const char *path, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    if (s->host_audio.stream && lisa_audio_load(&s->host_audio.stream->capture)) {
        error_setg(errp, "Microphone owns the ADC input for this run"); return;
    }
    if (!s->input_cancelled && s->pcm_position < s->pcm_length) {
        error_setg(errp, "Previous ADC input is still being consumed"); return;
    }
    /* The host normalizes WAV to mono 16 kHz PCM16, bounded to 60 seconds. */
    g_autofree char *expected = g_build_filename(s->desktop_directory, "input.pcm", NULL);
    int size = get_image_size(path);
    if (strcmp(path, expected) || size <= 0 || size > 16000 * 2 * 60 || size % 2) {
        error_setg(errp, "Invalid desktop PCM path or size"); return;
    }
    uint8_t *pcm = g_malloc(size);
    if (load_image_size(path, pcm, size) != size) {
        g_free(pcm); error_setg(errp, "Cannot load desktop PCM"); return;
    }
    if (s->input_file) { fclose(s->input_file); s->input_file = NULL; }
    timer_del(s->input_prefetch);
    s->input_file_mode = false; s->input_error = NULL;
    g_free(s->pcm_input); s->pcm_input = pcm;
    s->pcm_rate = 16000; s->pcm_channels = 1;
    s->pcm_length = size; s->pcm_position = 0;
    s->input_sequence++; s->input_cancelled = false;
    /* A newly injected clip is not catch-up work from a slow boot. Only
     * future host waits change; ADC events and virtual time stay intact. */
    icount_clock_audio_epoch();
}

static void desktop_input_cancel(Object *obj, const char *value, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    uint64_t sequence;
    if (qemu_strtou64(value, NULL, 10, &sequence) || !sequence || sequence != s->input_sequence) {
        error_setg(errp, "Audio input belongs to an earlier injection"); return;
    }
    if (s->pcm_position < s->pcm_length) {
        s->input_cancelled = true;
        if (s->input_file) { fclose(s->input_file); s->input_file = NULL; }
        timer_del(s->input_prefetch);
        g_clear_pointer(&s->pcm_input, g_free);
    }
}

static void audio_tap_expire(void *opaque)
{
    ArcsMachine *s = opaque;
    if (s->tap_active) { s->tap_active = false; s->tap_error = "Audio recording client timed out";
        s->tap_ended_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL); }
}

static void audio_tap_control(Object *obj, const char *value, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    if (!strcmp(value, "start")) {
        if (s->tap_active || (s->audio_tap && s->audio_tap->len && !s->tap_error)) {
            error_setg(errp, "Previous audio recording is still active or undrained"); return;
        }
        if (!s->audio_tap) { s->audio_tap = g_byte_array_sized_new(1024 * 1024); }
        g_byte_array_set_size(s->audio_tap, 0);
        s->tap_started_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        s->tap_sequence++; s->tap_offset = 0; s->tap_error = NULL; s->tap_active = true;
        timer_mod(s->tap_lease, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 5000);
        return;
    }
    bool discard = g_str_has_prefix(value, "discard:");
    uint64_t sequence;
    if (qemu_strtou64(discard ? value + 8 : value, NULL, 10, &sequence) || !sequence || sequence != s->tap_sequence) {
        error_setg(errp, "Audio recording belongs to an earlier session"); return;
    }
    if (s->tap_active) { s->tap_ended_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL); }
    s->tap_active = false; timer_del(s->tap_lease);
    if (discard && s->audio_tap) { g_byte_array_set_size(s->audio_tap, 0); }
}

static char *audio_tap_status(Object *obj, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    return g_strdup_printf("{\"sequence\":%" PRIu64 ",\"active\":%s}",
        s->tap_sequence, s->tap_active ? "true" : "false");
}

static char *audio_tap_read(Object *obj, Error **errp)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    unsigned length = s->audio_tap ? MIN(s->audio_tap->len, 65536) : 0;
    g_autofree char *bytes = g_base64_encode(s->audio_tap ? s->audio_tap->data : NULL, length);
    char *result = g_strdup_printf("{\"sequence\":%" PRIu64 ",\"offset\":%" PRIu64
        ",\"started_ns\":%" PRIu64 ",\"virtual_ns\":%" PRIu64
        ",\"active\":%s,\"remaining\":%u,\"error\":\"%s\",\"data\":\"%s\"}",
        s->tap_sequence, s->tap_offset, s->tap_started_ns, s->tap_active ? (uint64_t)qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) : s->tap_ended_ns,
        s->tap_active ? "true" : "false",
        s->audio_tap ? s->audio_tap->len - length : 0, s->tap_error ? s->tap_error : "", bytes);
    if (length) { g_byte_array_remove_range(s->audio_tap, 0, length); s->tap_offset += length / 16; }
    if (s->tap_active) { timer_mod(s->tap_lease, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 5000); }
    return result;
}

static void desktop_init(ArcsMachine *s)
{
    s->desktop_directory = getenv("ARCS_QEMU_DESKTOP");
    if (!s->desktop_directory) { return; }
    if (s->power_button) {
        error_report("Desktop input cannot share a scheduled power button"); exit(1);
    }
    if (s->screen) {
        lisa_display_init(qemu_console_lookup_by_device(s->screen, 0), s->desktop_directory,
                          getenv("ARCS_QEMU_DISPLAY_SHM"));
    }
    object_property_add_str(OBJECT(s), "x-lisa-snapshot", desktop_snapshot, NULL);
    object_property_add_bool(OBJECT(s), "x-lisa-function-pressed", desktop_button_get, desktop_button_set);
    if (s->touch) {
        listenai_board_touch_input(&s->board, OBJECT(s), s->touch);
    }
    for (unsigned i = 0; i < s->board.button_count; i++) {
        g_autofree char *name = g_strdup_printf("x-lisa-button-%u", i);
        s->board.buttons[i].owner = s;
        object_property_add(OBJECT(s), name, "bool", board_button_get,
                            board_button_set, NULL, &s->board.buttons[i]);
    }
    if (s->evb) {
        object_property_add_bool(OBJECT(s), "x-lisa-evb-k1-pressed", evb_k1_get, evb_k1_set);
        object_property_add_bool(OBJECT(s), "x-lisa-evb-k2-pressed", evb_k2_get, evb_k2_set);
        object_property_add_bool(OBJECT(s), "x-lisa-evb-k3-pressed", evb_k3_get, evb_k3_set);

    }
    s->event_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, event_step, s);
    object_property_add_str(OBJECT(s), "x-lisa-events", event_get, event_set);
    for (unsigned i = 0; i < 3; i++) {
        s->soc.uart[i].observe = event_uart;
        s->soc.uart[i].observe_opaque = s;
    }
    s->button_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, button_sequence_step, s);
    object_property_add_str(OBJECT(s), "x-lisa-button-sequence", button_sequence_get, button_sequence_set);
    s->input_prefetch = timer_new_ms(QEMU_CLOCK_REALTIME, input_prefetch, s);
    object_property_add_str(OBJECT(s), "x-lisa-audio-file", NULL, desktop_input_file);
    object_property_add_str(OBJECT(s), "x-lisa-audio-input", NULL, desktop_input);
    object_property_add_str(OBJECT(s), "x-lisa-audio-input-cancel", NULL, desktop_input_cancel);
    s->tap_lease = timer_new_ms(QEMU_CLOCK_REALTIME, audio_tap_expire, s);
    object_property_add_str(OBJECT(s), "x-lisa-audio-record", audio_tap_read, audio_tap_control);
    object_property_add_str(OBJECT(s), "x-lisa-audio-record-status", audio_tap_status, NULL);
}

static void machine_class_init(ObjectClass *klass, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);
    mc->desc = "ARCS Mini functional bring-up (experimental)";
    mc->init = machine_init;
    mc->reset = machine_reset;
    mc->default_cpu_type = TYPE_RISCV_CPU_RV32I;
    mc->min_cpus = mc->max_cpus = mc->default_cpus = 2;
    /* Generic raw loaders use this as their per-segment size limit. */
    mc->default_ram_size = 0x1000000;
}

static void machine_finalize(Object *obj)
{
    ArcsMachine *s = ARCS_MACHINE(obj);
    listenai_br_peer_free(s->br_peer);
    g_free(s->br_peer_reply);
    listenai_ble_central_destroy(s->ble_central);
    g_free(s->ble_central_reply);
    if (s->event_timer) { timer_free(s->event_timer); }
    qobject_unref(s->event_actions); g_free(s->event_error);
    if (s->input_prefetch) { timer_free(s->input_prefetch); }
    if (s->input_file) { fclose(s->input_file); }
    g_free(s->pcm_input);
    if (s->tap_lease) { timer_free(s->tap_lease); }
    if (s->audio_tap) { g_byte_array_unref(s->audio_tap); }
    listenai_camera_scene_destroy(&s->camera_scene);
    listenai_board_cleanup(&s->board);
}

static const TypeInfo machine_type = {
    .name = TYPE_ARCS_MACHINE, .parent = TYPE_MACHINE,
    .instance_size = sizeof(ArcsMachine), .class_init = machine_class_init,
    .instance_finalize = machine_finalize,
};
static const TypeInfo evb_machine_type = {
    .name = TYPE_ARCS_EVB_MACHINE,
    .parent = TYPE_ARCS_MACHINE,
};
static const TypeInfo board_machine_type = {
    .name = TYPE_ARCS_BOARD_MACHINE,
    .parent = TYPE_ARCS_MACHINE,
};
static void register_types(void)
{
    type_register_static(&machine_type);
    type_register_static(&evb_machine_type);
    type_register_static(&board_machine_type);
}
type_init(register_types)
