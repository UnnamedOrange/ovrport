/* SPDX-License-Identifier: MIT
 *
 * Haptics.
 *  - XrHapticVibration: amplitude and frequency scaled by vibromultiplier /
 *    vibrofreqmultiplier, then forwarded.
 *  - XR_FB_haptic_pcm and XR_FB_haptic_amplitude_envelope, which runtimes
 *    outside Meta's lack: the samples become 100 Hz amplitudes (absolute,
 *    linearly resampled), played by a worker thread as 10 ms vibrations at
 *    500 Hz (runtime-selected frequency on Pico). The envelope length
 *    is computed from its duration in seconds (OVRPort used nanoseconds and
 *    asked for gigabytes), and the thread only runs while a pattern plays
 *    (OVRPort's wakes every 10 ms for the life of the process).
 */
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "dispatch.h"

#define TICK_NS 10000000ll /* 10 ms per emulated sample */
#define RATE 100           /* samples per second */
#define MAX_SAMPLES (RATE * 60)

typedef struct {
    XrSession session;
    XrAction action;
    XrPath subaction;
    float *amp;
    size_t pos, count, cap;
} pattern;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wake = PTHREAD_COND_INITIALIZER;
static pattern *g_pat;
static size_t g_pat_count;
static bool g_thread;

size_t xd_resample_abs(const float *in, size_t n, float *out, size_t m)
{
    if (!n || !m)
        return 0;
    for (size_t k = 0; k < m; k++) {
        float x = m > 1 ? (float)(n - 1) / (float)(m - 1) * (float)k : 0.0f;
        size_t i = (size_t)x;
        if (i >= n)
            i = n - 1;
        size_t j = i + 1 < n ? i + 1 : n - 1;
        float f = x - (float)i;
        out[k] = fabsf(in[j] * f + in[i] * (1.0f - f));
    }
    return m;
}

size_t xd_envelope_samples(XrDuration duration_ns)
{
    if (duration_ns <= 0)
        return 1;
    long long n = 1 + (duration_ns - 1) / TICK_NS;
    return n > MAX_SAMPLES ? MAX_SAMPLES : (size_t)n;
}

static pattern *find(XrAction action, XrPath subaction, bool create)
{
    for (size_t i = 0; i < g_pat_count; i++)
        if (g_pat[i].action == action && g_pat[i].subaction == subaction)
            return &g_pat[i];
    if (!create)
        return NULL;
    pattern *n = realloc(g_pat, (g_pat_count + 1) * sizeof *n);
    if (!n)
        return NULL;
    g_pat = n;
    memset(&g_pat[g_pat_count], 0, sizeof *g_pat);
    g_pat[g_pat_count].action = action;
    g_pat[g_pat_count].subaction = subaction;
    return &g_pat[g_pat_count++];
}

static bool reserve(pattern *p, size_t n)
{
    if (n <= p->cap)
        return true;
    float *a = realloc(p->amp, n * sizeof *a);
    if (!a)
        return false;
    p->amp = a;
    p->cap = n;
    return true;
}

/* Preserve short impacts, including pulses between two output sample points. */
static size_t resample_impacts(const float *in, size_t n, float *out, size_t m)
{
    if (m >= n)
        return xd_resample_abs(in, n, out, m);
    for (size_t k = 0; k < m; k++) {
        float peak = 0.0f;
        for (size_t i = k * n / m; i < (k + 1) * n / m; i++)
            peak = fmaxf(peak, fabsf(in[i]));
        out[k] = peak;
    }
    return m;
}

static XrResult vibrate(PFN_xrApplyHapticFeedback fn, XrSession session, const XrHapticActionInfo *info,
                        const XrHapticVibration *src)
{
    XrHapticVibration v = *src;
    v.amplitude = fminf(1.0f, fmaxf(0.0f, v.amplitude * xd_cfg.vibration_amplitude));
    v.frequency *= xd_cfg.vibration_frequency;
    if (xd_is_pico_loader()) {
        /* Use the controller's native frequency and one full tick for short taps. */
        v.frequency = XR_FREQUENCY_UNSPECIFIED;
        if (v.amplitude > 0 && (v.duration == XR_MIN_HAPTIC_DURATION || (v.duration > 0 && v.duration < TICK_NS)))
            v.duration = TICK_NS;
    }
    XrResult r = fn(session, info, (const XrHapticBaseHeader *)&v);
    if (r != XR_SUCCESS || (xd_cfg.verbose && v.amplitude > 0)) {
        char key[96];
        snprintf(key, sizeof key, "vibe:%llx:%llx:%d", (unsigned long long)(uintptr_t)info->action,
                 (unsigned long long)info->subactionPath, r);
        if (xd_first(key))
            xd_log(r == XR_SUCCESS ? XD_INFO : XD_WARN,
                   "haptics: action=%llx path=%llx amp=%g hz=%g duration=%lld -> %s",
                   (unsigned long long)(uintptr_t)info->action, (unsigned long long)info->subactionPath,
                   v.amplitude, v.frequency, (long long)v.duration, xd_result_name(r));
    }
    return r;
}

static void *player(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_lock);
    for (;;) {
        bool active = false;
        for (size_t i = 0; i < g_pat_count; i++) {
            pattern *p = &g_pat[i];
            if (p->pos >= p->count)
                continue;
            active = true;
            PFN_xrApplyHapticFeedback fn = NEXT(xrApplyHapticFeedback);
            XrHapticActionInfo info = {XR_TYPE_HAPTIC_ACTION_INFO, NULL, p->action, p->subaction};
            XrHapticVibration v = {XR_TYPE_HAPTIC_VIBRATION, NULL, TICK_NS, 500.0f, p->amp[p->pos++]};
            if (fn)
                vibrate(fn, p->session, &info, &v);
        }
        if (active) {
            pthread_mutex_unlock(&g_lock);
            struct timespec ts = {0, TICK_NS};
            nanosleep(&ts, NULL);
            pthread_mutex_lock(&g_lock);
        } else
            pthread_cond_wait(&g_wake, &g_lock);
    }
    return NULL;
}

/* Queue an emulated pattern; called with g_lock held. */
static bool start_player(void)
{
    if (!g_thread) {
        pthread_t t;
        if (pthread_create(&t, NULL, player, NULL) == 0) {
            pthread_detach(t);
            g_thread = true;
            xd_log(XD_INFO, "haptics: playing PCM/envelope haptics as 100 Hz vibrations");
        }
    }
    pthread_cond_signal(&g_wake);
    return g_thread;
}

static XrResult emulate(XrSession session, const XrHapticActionInfo *info, const XrHapticBaseHeader *h)
{
    const XrHapticPcmVibrationFB *pcm = NULL;
    const float *samples;
    size_t n, m;
    if (h->type == XR_TYPE_HAPTIC_PCM_VIBRATION_FB) {
        pcm = (const XrHapticPcmVibrationFB *)h;
        if (pcm->samplesConsumed)
            *pcm->samplesConsumed = 0;
        if (!isfinite(pcm->sampleRate) || pcm->sampleRate <= 0 || pcm->bufferSize > XR_MAX_HAPTIC_PCM_BUFFER_SIZE_FB)
            return XR_ERROR_VALIDATION_FAILURE;
        samples = pcm->buffer;
        n = pcm->bufferSize;
        m = (size_t)fmin(MAX_SAMPLES, ceil((double)n * RATE / pcm->sampleRate));
    } else {
        const XrHapticAmplitudeEnvelopeVibrationFB *env = (const XrHapticAmplitudeEnvelopeVibrationFB *)h;
        samples = env->amplitudes;
        n = env->amplitudeCount;
        if (n > XR_MAX_HAPTIC_AMPLITUDE_ENVELOPE_SAMPLES_FB)
            return XR_ERROR_VALIDATION_FAILURE;
        m = xd_envelope_samples(env->duration);
    }
    if (!n || !samples)
        return XR_ERROR_VALIDATION_FAILURE;
    if (!NEXT(xrApplyHapticFeedback))
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    pthread_mutex_lock(&g_lock);
    pattern *p = find(info->action, info->subactionPath, true);
    XrResult result = XR_ERROR_OUT_OF_MEMORY;
    if (p) {
        size_t pending = pcm && pcm->append && p->session == session ? p->count - p->pos : 0;
        if (pending + m > MAX_SAMPLES) {
            result = XR_ERROR_LIMIT_REACHED;
        } else if (reserve(p, pending + m) && start_player()) {
            if (pending && p->pos)
                memmove(p->amp, p->amp + p->pos, pending * sizeof *p->amp);
            p->session = session;
            p->pos = 0;
            p->count = pending + resample_impacts(samples, n, p->amp + pending, m);
            if (pcm && pcm->samplesConsumed)
                *pcm->samplesConsumed = pcm->bufferSize;
            result = XR_SUCCESS;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return result;
}

XD_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrApplyHapticFeedback(XrSession session, const XrHapticActionInfo *info,
                                                              const XrHapticBaseHeader *haptic)
{
    if (!info || !haptic)
        return XR_ERROR_VALIDATION_FAILURE;
    if (haptic->type == XR_TYPE_HAPTIC_PCM_VIBRATION_FB || haptic->type == XR_TYPE_HAPTIC_AMPLITUDE_ENVELOPE_VIBRATION_FB) {
        XrResult result = emulate(session, info, haptic);
        xd_trace(haptic->type == XR_TYPE_HAPTIC_PCM_VIBRATION_FB ? "xrApplyHapticFeedback(PCM)"
                                                                 : "xrApplyHapticFeedback(envelope)", result);
        return result;
    }
    PFN_xrApplyHapticFeedback fn = NEXT(xrApplyHapticFeedback);
    if (!fn)
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    XrResult r;
    if (haptic->type == XR_TYPE_HAPTIC_VIBRATION)
        r = vibrate(fn, session, info, (const XrHapticVibration *)haptic);
    else
        r = fn(session, info, haptic);
    if (XR_FAILED(r))
        xd_unsupported("xrApplyHapticFeedback(type %d) -> %s", (int)haptic->type, xd_result_name(r));
    return r;
}

XD_EXPORT XRAPI_ATTR XrResult XRAPI_CALL xrStopHapticFeedback(XrSession session, const XrHapticActionInfo *info)
{
    if (info) {
        pthread_mutex_lock(&g_lock);
        pattern *p = find(info->action, info->subactionPath, false);
        if (p)
            p->pos = p->count = 0;
        pthread_mutex_unlock(&g_lock);
    }
    PFN_xrStopHapticFeedback fn = NEXT(xrStopHapticFeedback);
    return fn ? fn(session, info) : XR_ERROR_FUNCTION_UNSUPPORTED;
}

void xd_haptics_session_destroyed(XrSession session)
{
    pthread_mutex_lock(&g_lock);
    for (size_t i = 0; i < g_pat_count; i++)
        if (g_pat[i].session == session)
            g_pat[i].pos = g_pat[i].count = 0;
    pthread_mutex_unlock(&g_lock);
}
