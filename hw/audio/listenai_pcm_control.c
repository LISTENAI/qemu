/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Bounded PCM source and lossless diagnostic tap; no Codec or DMA emulation. */
#include "qemu/osdep.h"
#include "hw/audio/listenai_pcm_control.h"
#include "exec/icount.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qemu/cutils.h"
#include "qobject/qjson.h"
#include "qobject/qnum.h"

#define INPUT_CAPACITY 65536
#define TAP_CAPACITY (1024 * 1024)

struct ListenaiPCMControl {
    LisaHostAudio *host;
    const char *directory;
    FILE *file;
    uint8_t input[INPUT_CAPACITY];
    uint64_t sequence, length, consumed, loaded;
    bool cancelled;
    const char *input_error;
    QEMUTimer *prefetch, *lease;
    GByteArray *tap;
    uint64_t tap_sequence, offset, started_ns, ended_ns;
    bool active;
    const char *tap_error;
    uint64_t samples, nonzero, last_ns, last_nonzero_ns, pa_samples;
    unsigned rate, peak;
    bool pa;
};

static bool busy(ListenaiPCMControl *s)
{
    return !s->cancelled && !s->input_error && s->consumed < s->length;
}

static void close_input(ListenaiPCMControl *s)
{
    timer_del(s->prefetch);
    if (s->file) { fclose(s->file); s->file = NULL; }
}

static void prefetch(void *opaque)
{
    ListenaiPCMControl *s = opaque;
    if (!busy(s)) { close_input(s); return; }
    while (s->loaded < s->length && s->loaded - s->consumed < INPUT_CAPACITY) {
        size_t at = s->loaded % INPUT_CAPACITY;
        size_t count = MIN(MIN(INPUT_CAPACITY - at,
                              INPUT_CAPACITY - (s->loaded - s->consumed)),
                           s->length - s->loaded);
        size_t got = fread(s->input + at, 1, count, s->file);
        s->loaded += got;
        if (got != count) {
            s->input_error = "Audio input file was truncated or unreadable";
            close_input(s);
            return;
        }
    }
    timer_mod(s->prefetch, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 10);
}

static void start_file(ListenaiPCMControl *s, const char *path,
                       uint64_t offset, uint64_t length, Error **errp)
{
    if (s->host->stream && lisa_audio_load(&s->host->stream->capture)) {
        error_setg(errp, "Microphone owns the ADC input for this run"); return;
    }
    if (busy(s)) {
        error_setg(errp, "Previous ADC input is still being consumed"); return;
    }
    if (offset > UINT32_MAX || !length || length > UINT64_C(32000) * 86400 || length % 2) {
        error_setg(errp, "Invalid audio file range"); return;
    }
    struct stat st;
    if (stat(path, &st) || !S_ISREG(st.st_mode)) {
        error_setg(errp, "Audio input must be a regular file"); return;
    }
    FILE *file = fopen(path, "rb");
    if (!file) { error_setg_errno(errp, errno, "Cannot open audio file"); return; }
    if (fstat(fileno(file), &st) || !S_ISREG(st.st_mode) ||
        st.st_size < 0 || (uint64_t)st.st_size < offset + length ||
        fseeko(file, offset, SEEK_SET)) {
        fclose(file); error_setg(errp, "Truncated audio input file"); return;
    }
    close_input(s);
    s->file = file;
    s->length = length;
    s->consumed = s->loaded = 0;
    s->sequence++;
    s->cancelled = false;
    s->input_error = NULL;
    prefetch(s);
    icount_clock_audio_epoch();
}

static void start_json(ListenaiPCMControl *s, const char *value, Error **errp)
{
    if (strlen(value) > 8192) { error_setg(errp, "Audio file request is too large"); return; }
    QObject *root = qobject_from_json(value, errp);
    if (!root) { return; }
    QDict *d = qobject_to(QDict, root);
    const char *path = d ? qdict_get_try_str(d, "path") : NULL;
    if (!path || qdict_size(d) != 3 || !qdict_haskey(d, "offset") ||
        !qdict_haskey(d, "length") || !qobject_to(QNum, qdict_get(d, "offset")) ||
        !qobject_to(QNum, qdict_get(d, "length"))) {
        error_setg(errp, "Expected audio file path, offset and length"); goto out;
    }
    int64_t offset, length;
    if (!qnum_get_try_int(qobject_to(QNum, qdict_get(d, "offset")), &offset) ||
        !qnum_get_try_int(qobject_to(QNum, qdict_get(d, "length")), &length) ||
        offset < 12 || length <= 0) {
        error_setg(errp, "Invalid audio file range"); goto out;
    }
    start_file(s, path, offset, length, errp);
out:
    qobject_unref(root);
}

static void tap_end(ListenaiPCMControl *s, const char *error)
{
    s->active = false;
    s->tap_error = error;
    s->ended_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    timer_del(s->lease);
}

static void expire(void *opaque)
{
    ListenaiPCMControl *s = opaque;
    if (s->active) { tap_end(s, "Audio recording client timed out"); }
}

static void tap_control(ListenaiPCMControl *s, const char *value, Error **errp)
{
    if (!strcmp(value, "start")) {
        if (s->active || (s->tap && s->tap->len && !s->tap_error)) {
            error_setg(errp, "Previous audio recording is still active or undrained"); return;
        }
        if (!s->tap) { s->tap = g_byte_array_sized_new(TAP_CAPACITY); }
        g_byte_array_set_size(s->tap, 0);
        s->tap_sequence++;
        s->offset = 0;
        s->started_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        s->active = true;
        s->tap_error = NULL;
        timer_mod(s->lease, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 5000);
        return;
    }
    bool discard = g_str_has_prefix(value, "discard:");
    uint64_t sequence;
    if (qemu_strtou64(discard ? value + 8 : value, NULL, 10, &sequence) ||
        !sequence || sequence != s->tap_sequence) {
        error_setg(errp, "Audio recording belongs to an earlier session"); return;
    }
    if (s->active) { tap_end(s, NULL); }
    if (discard && s->tap) { g_byte_array_set_size(s->tap, 0); }
}

static char *tap_read(ListenaiPCMControl *s)
{
    unsigned length = s->tap ? MIN(s->tap->len, 65536) : 0;
    g_autofree char *bytes = g_base64_encode(s->tap ? s->tap->data : NULL, length);
    char *result = g_strdup_printf("{\"sequence\":%" PRIu64 ",\"offset\":%" PRIu64
        ",\"started_ns\":%" PRIu64 ",\"virtual_ns\":%" PRIu64
        ",\"active\":%s,\"remaining\":%u,\"error\":\"%s\",\"data\":\"%s\"}",
        s->tap_sequence, s->offset, s->started_ns,
        s->active ? (uint64_t)qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) : s->ended_ns,
        s->active ? "true" : "false", s->tap ? s->tap->len - length : 0,
        s->tap_error ? s->tap_error : "", bytes);
    if (length) { g_byte_array_remove_range(s->tap, 0, length); s->offset += length / 16; }
    if (s->active) { timer_mod(s->lease, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 5000); }
    return result;
}

static void get(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    ListenaiPCMControl *s = opaque;
    g_autofree char *value = !strcmp(name, "x-lisa-audio-record") ? tap_read(s) :
        g_strdup_printf("{\"sequence\":%" PRIu64 ",\"active\":%s}",
                        s->tap_sequence, s->active ? "true" : "false");
    visit_type_str(v, name, &value, errp);
}

static void set(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    ListenaiPCMControl *s = opaque;
    g_autofree char *value = NULL;
    if (!visit_type_str(v, name, &value, errp)) { return; }
    if (!strcmp(name, "x-lisa-audio-file")) {
        start_json(s, value, errp);
    } else if (!strcmp(name, "x-lisa-audio-input")) {
        if (!s->directory) {
            error_setg(errp, "Desktop audio input is unavailable"); return;
        }
        g_autofree char *expected = g_build_filename(s->directory, "input.pcm", NULL);
        struct stat st;
        if (strcmp(value, expected) || stat(value, &st) || st.st_size <= 0 ||
            st.st_size > 32000 * 60 || st.st_size % 2) {
            error_setg(errp, "Invalid desktop PCM path or size"); return;
        }
        start_file(s, value, 0, st.st_size, errp);
    } else if (!strcmp(name, "x-lisa-audio-input-cancel")) {
        uint64_t sequence;
        if (qemu_strtou64(value, NULL, 10, &sequence) || !sequence || sequence != s->sequence) {
            error_setg(errp, "Audio input belongs to an earlier injection"); return;
        }
        if (busy(s)) { s->cancelled = true; close_input(s); }
    } else {
        tap_control(s, value, errp);
    }
}

ListenaiPCMControl *listenai_pcm_control_new(Object *owner,
    const char *directory, LisaHostAudio *host)
{
    ListenaiPCMControl *s = g_new0(ListenaiPCMControl, 1);
    s->host = host;
    s->directory = directory;
    s->prefetch = timer_new_ms(QEMU_CLOCK_REALTIME, prefetch, s);
    s->lease = timer_new_ms(QEMU_CLOCK_REALTIME, expire, s);
    const char *writes[] = { "x-lisa-audio-file", "x-lisa-audio-input", "x-lisa-audio-input-cancel" };
    for (unsigned i = 0; i < G_N_ELEMENTS(writes); i++) {
        object_property_add(owner, writes[i], "str", NULL, set, NULL, s);
    }
    object_property_add(owner, "x-lisa-audio-record", "str", get, set, NULL, s);
    object_property_add(owner, "x-lisa-audio-record-status", "str", get, NULL, NULL, s);
    return s;
}

bool listenai_pcm_control_input(ListenaiPCMControl *s, unsigned rate, int16_t *sample)
{
    if (!s || !s->sequence) { return false; }
    *sample = 0;
    if (!busy(s)) { return true; }
    if (rate != 16000) { s->input_error = "Audio input rate differs from ADC"; }
    else if (s->loaded < s->consumed + 2) { s->input_error = "Audio input buffer underrun"; }
    else {
        *sample = lduw_le_p(s->input + s->consumed % INPUT_CAPACITY);
        s->consumed += 2;
    }
    return true;
}

void listenai_pcm_control_output(ListenaiPCMControl *s, unsigned rate,
                                int16_t sample, bool pa)
{
    if (!s) { return; }
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->samples++; s->rate = rate; s->last_ns = now; s->pa = pa;
    if (sample) { s->nonzero++; s->last_nonzero_ns = now; }
    if (pa) { s->pa_samples++; }
    s->peak = MAX(s->peak, abs((int)sample));
    if (!s->active) { return; }
    if (s->tap->len >= TAP_CAPACITY) { tap_end(s, "Audio recording buffer overflow"); return; }
    uint8_t frame[16] = {0};
    stq_le_p(frame, now); stl_le_p(frame + 8, rate); stw_le_p(frame + 12, sample);
    frame[14] = pa;
    g_byte_array_append(s->tap, frame, sizeof(frame));
}

void listenai_pcm_control_snapshot(ListenaiPCMControl *s, QDict *state)
{
    if (!s) { return; }
    QDict *input = qdict_new(), *output = qdict_new();
    const char *status = !s->sequence ? "idle" : s->input_error ? "failed" :
        s->cancelled ? "cancelled" : s->consumed == s->length ? "completed" : "running";
    qdict_put_int(input, "sequence", s->sequence);
    qdict_put_int(input, "samples", s->length / 2);
    qdict_put_int(input, "consumed", s->consumed / 2);
    qdict_put_str(input, "status", status);
    qdict_put_str(input, "error", s->input_error ? s->input_error : "");
    qdict_put_obj(state, "audio_input", QOBJECT(input));
    qdict_put_bool(state, "input_busy", busy(s));
    qdict_put_int(state, "audio_samples", s->samples);
    qdict_put_int(state, "audio_rate", s->rate);
    qdict_put_int(output, "samples", s->samples);
    qdict_put_int(output, "nonzero_samples", s->nonzero);
    qdict_put_int(output, "last_sample_ns", s->last_ns);
    qdict_put_int(output, "last_nonzero_ns", s->last_nonzero_ns);
    qdict_put_int(output, "peak", s->peak);
    qdict_put_int(output, "pa_samples", s->pa_samples);
    qdict_put_bool(output, "pa_enabled", s->pa);
    qdict_put_obj(state, "audio_output", QOBJECT(output));
}

void listenai_pcm_control_reset(ListenaiPCMControl *s)
{
    if (!s) { return; }
    if (busy(s)) { s->input_error = "Audio input interrupted by reset"; }
    close_input(s);
    if (s->active) { tap_end(s, "Audio recording interrupted by reset"); }
    lisa_host_audio_output_reset(s->host);
}

void listenai_pcm_control_free(ListenaiPCMControl *s)
{
    if (!s) { return; }
    close_input(s);
    timer_free(s->prefetch); timer_free(s->lease);
    if (s->tap) { g_byte_array_unref(s->tap); }
    g_free(s);
}
