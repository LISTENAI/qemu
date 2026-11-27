/* SPDX-License-Identifier: GPL-2.0-or-later */
/* RD EVB microphone scene input and speaker transport. */
#include "qemu/osdep.h"
#include "hw/riscv/venusa/venusa.h"
#include "hw/audio/lisa_stream.h"
#include "hw/audio/listenai_pcm_control.h"
#include "hw/loader.h"
#include "hw/gpio/listenai-expander.h"
#include "qemu/error-report.h"
#include "system/system.h"

typedef struct VenusAPCM {
    VenusASoC *soc;
    DeviceState *extio;
    LisaHostAudio host;
    ListenaiPCMControl *control;
    Notifier exit;
    uint8_t *input;
    size_t length, position;
    unsigned rate, channels, output_rate, amplifier_pad;
    bool amplifier_active, amplifier_fixed_enable;
    GByteArray *output;
    const char *output_path;
} VenusAPCM;

static G_NORETURN void pcm_fail(VenusAPCM *p, const char *message)
{
    error_report("VenusA PCM: %s", message);
    venusa_report(p->soc, "audio-error");
    exit(1);
}

static void input(void *opaque, unsigned rate, int16_t samples[2])
{
    VenusAPCM *p = opaque;
    samples[0] = samples[1] = 0;
    if (p->host.stream && lisa_audio_load(&p->host.stream->capture)) {
        LisaAudioStream *stream = p->host.stream;
        if (rate != LISA_AUDIO_RATE) { pcm_fail(p, "host microphone requires 16 kHz ADC"); }
        if (lisa_audio_load(&stream->host_error) || lisa_audio_load(&stream->guest_error)) {
            pcm_fail(p, "host microphone transport failed");
        }
        uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        lisa_host_audio_epoch(&p->host, now);
        samples[0] = lisa_audio_adc(stream, now);
        p->soc->audio.input_frames++;
        return;
    }
    if (listenai_pcm_control_input(p->control, rate, &samples[0])) {
        p->soc->audio.input_frames++;
        return;
    }
    if (p->position == p->length) {
        p->soc->audio.input_missing++;
        return;
    }
    if (rate != p->rate) { pcm_fail(p, "input rate differs from ADC"); }
    for (unsigned i = 0; i < p->channels; i++) {
        samples[i] = lduw_le_p(p->input + p->position);
        p->position += 2;
    }
    p->soc->audio.input_frames++;
}

static bool pa_enabled(VenusAPCM *p)
{
    uint32_t driven, levels;
    if (p->amplifier_fixed_enable) { return true; }
    if (p->amplifier_pad == UINT_MAX) { return false; }
    unsigned pad = p->amplifier_pad;
    if (pad >= 64) {
        return listenai_expander_active(p->extio, pad - 64, p->amplifier_active);
    } else { listenai_gpio_outputs_snapshot(&p->soc->gpio[pad / 32], &driven, &levels); pad %= 32; }
    return (driven & (1u << (pad % 32))) &&
           !!(levels & (1u << (pad % 32))) == p->amplifier_active;
}

static void output(void *opaque, unsigned rate, int16_t sample)
{
    VenusAPCM *p = opaque;
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    listenai_pcm_control_output(p->control, rate, sample, pa_enabled(p));
    if (p->output) {
        if (p->output_rate && p->output_rate != rate) {
            pcm_fail(p, "sample rate changed during WAV capture");
        }
        if (p->output->len >= 32000000) {
            pcm_fail(p, "WAV capture capacity reached");
        }
        uint8_t bytes[2];
        stw_le_p(bytes, sample);
        g_byte_array_append(p->output, bytes, sizeof(bytes));
        p->output_rate = rate;
    }
    if (p->host.stream) {
        LisaAudioStream *s = p->host.stream;
        lisa_host_audio_epoch(&p->host, now);
        if (lisa_audio_load(&s->host_error) || lisa_audio_load(&s->guest_error) ||
            !lisa_host_audio_output(&p->host, now, rate, sample, pa_enabled(p))) {
            pcm_fail(p, "host audio transport failed");
        }
    }
    p->soc->audio.output_samples++;
    if (sample) { p->soc->audio.output_nonzero++; }
}

static void finish(Notifier *notifier, void *data)
{
    VenusAPCM *p = container_of(notifier, VenusAPCM, exit);
    lisa_host_audio_finish(&p->host, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    if (p->output) {
        uint32_t size = p->output->len;
        unsigned rate = p->output_rate ? p->output_rate : 16000;
        uint8_t header[44] = { 0 };
        memcpy(header, "RIFF", 4); stl_le_p(header + 4, size + 36);
        memcpy(header + 8, "WAVEfmt ", 8); stl_le_p(header + 16, 16);
        stw_le_p(header + 20, 1); stw_le_p(header + 22, 1);
        stl_le_p(header + 24, rate); stl_le_p(header + 28, rate * 2);
        stw_le_p(header + 32, 2); stw_le_p(header + 34, 16);
        memcpy(header + 36, "data", 4); stl_le_p(header + 40, size);
        FILE *f = fopen(p->output_path, "wb");
        if (!f || fwrite(header, 1, sizeof(header), f) != sizeof(header) ||
            fwrite(p->output->data, 1, size, f) != size || fclose(f)) {
            pcm_fail(p, "could not save WAV capture");
        }
        g_byte_array_unref(p->output);
    }
    g_free(p->input);
    listenai_pcm_control_free(p->control);
    g_free(p);
}

void venusa_board_audio_snapshot(VenusASoC *s, QDict *state)
{
    VenusAPCM *p = s->audio.pcm_opaque;
    if (!p) { return; }
    listenai_pcm_control_snapshot(p->control, state);
    QDict *out = qdict_get_qdict(state, "audio_output");
    qdict_put_bool(out, "pa_enabled", pa_enabled(p));
    LisaAudioStream *host = p->host.stream;
    qdict_put_int(state, "input_skipped_frames", host ? lisa_audio_load(&host->input_skipped) : 0);
    qdict_put_int(state, "input_dropped_frames", host ? lisa_audio_load(&host->input_dropped) : 0);
    qdict_put_int(state, "input_resyncs", host ? lisa_audio_load(&host->input_resyncs) : 0);
    qdict_put_bool(state, "audio_input_enabled", s->audio.clock[1].enabled);
}

void venusa_board_audio_reset(VenusASoC *s)
{
    VenusAPCM *p = s->audio.pcm_opaque;
    if (p) { listenai_pcm_control_reset(p->control); }
}

void venusa_board_audio_connect(VenusASoC *s, Object *owner, unsigned pad,
    bool active, bool fixed_enable, DeviceState *extio)
{
    VenusAPCM *p = g_new0(VenusAPCM, 1);
    p->soc = s; p->extio = extio;
    p->amplifier_pad = pad;
    p->amplifier_active = active;
    p->amplifier_fixed_enable = fixed_enable;
    const char *path = getenv("LISEM_QEMU_AUDIO_INPUT");
    if (path) {
        const char *format = getenv("LISEM_QEMU_AUDIO_FORMAT");
        char extra;
        int size = get_image_size(path);
        if (!format || sscanf(format, "%u,%u%c", &p->rate, &p->channels,
                              &extra) != 2 ||
            !p->rate || p->rate > 192000 || p->channels < 1 || p->channels > 2 ||
            size < 0 || size > 64000000 || size % (2 * p->channels)) {
            pcm_fail(p, "invalid PCM16 input format or size");
        }
        p->length = size;
        p->input = g_malloc(MAX(1, size));
        if (load_image_size(path, p->input, size) != size) {
            pcm_fail(p, "could not load PCM16 input");
        }
    }
    p->output_path = getenv("LISEM_QEMU_AUDIO_OUTPUT");
    if (p->output_path) { p->output = g_byte_array_new(); }
    lisa_host_audio_init(&p->host, getenv("LISEM_QEMU_HOST_AUDIO"));
    p->control = listenai_pcm_control_new(owner, getenv("LISEM_QEMU_DESKTOP"), &p->host);
    s->audio.pcm_opaque = p;
    s->audio.input = input;
    s->audio.output = output;
    p->exit.notify = finish;
    qemu_add_exit_notifier(&p->exit);
}
