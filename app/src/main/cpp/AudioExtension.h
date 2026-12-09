/*
 * Copyright (c) 2026  delbertbeta.
 *
 * SPDX-License-Identifier:  GPL-3.0-or-later
 *
 * Ultra-low-latency native Opus + AAudio playback for Open Opus RFB extension (msg 180).
 * Zero C++ STL (ANDROID_STL=none), lock-free SPSC ringbuffer with strict 45ms latency cap.
 */

#ifndef AVNC_AUDIOEXTENSION_H
#define AVNC_AUDIOEXTENSION_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <opus/opus.h>
#include <aaudio/AAudio.h>

#include "ClientEx.h"
#include "Utility.h"

#define OPEN_AUDIO_SAMPLE_RATE          48000
#define OPEN_AUDIO_CHANNELS             2
#define OPEN_AUDIO_MAX_DECODE_FRAMES    2880    /* up to 60 ms Opus frame */
#define OPEN_AUDIO_RING_FRAMES          16384   /* power of 2 (~341 ms capacity) */
#define OPEN_AUDIO_RING_MASK            (OPEN_AUDIO_RING_FRAMES - 1)
#define OPEN_AUDIO_MAX_BACKLOG_FRAMES   2160    /* 45 ms hard latency ceiling */
#define OPEN_AUDIO_TARGET_BACKLOG_FRAMES 720    /* 15 ms snap-back target */

typedef aaudio_result_t (*fn_AAudio_createStreamBuilder)(AAudioStreamBuilder **);
typedef void (*fn_AAudioStreamBuilder_setDirection)(AAudioStreamBuilder *, aaudio_direction_t);
typedef void (*fn_AAudioStreamBuilder_setSharingMode)(AAudioStreamBuilder *, aaudio_sharing_mode_t);
typedef void (*fn_AAudioStreamBuilder_setSampleRate)(AAudioStreamBuilder *, int32_t);
typedef void (*fn_AAudioStreamBuilder_setChannelCount)(AAudioStreamBuilder *, int32_t);
typedef void (*fn_AAudioStreamBuilder_setFormat)(AAudioStreamBuilder *, aaudio_format_t);
typedef void (*fn_AAudioStreamBuilder_setPerformanceMode)(AAudioStreamBuilder *, aaudio_performance_mode_t);
typedef void (*fn_AAudioStreamBuilder_setUsage)(AAudioStreamBuilder *, aaudio_usage_t);
typedef void (*fn_AAudioStreamBuilder_setContentType)(AAudioStreamBuilder *, aaudio_content_type_t);
typedef void (*fn_AAudioStreamBuilder_setDataCallback)(AAudioStreamBuilder *, AAudioStream_dataCallback, void *);
typedef aaudio_result_t (*fn_AAudioStreamBuilder_openStream)(AAudioStreamBuilder *, AAudioStream **);
typedef aaudio_result_t (*fn_AAudioStreamBuilder_delete)(AAudioStreamBuilder *);
typedef int32_t (*fn_AAudioStream_getFramesPerBurst)(AAudioStream *);
typedef aaudio_result_t (*fn_AAudioStream_setBufferSizeInFrames)(AAudioStream *, int32_t);
typedef aaudio_result_t (*fn_AAudioStream_requestStart)(AAudioStream *);
typedef aaudio_result_t (*fn_AAudioStream_requestStop)(AAudioStream *);
typedef aaudio_result_t (*fn_AAudioStream_close)(AAudioStream *);

struct AAudioApi {
    void *lib;
    bool loaded;
    fn_AAudio_createStreamBuilder createStreamBuilder;
    fn_AAudioStreamBuilder_setDirection setDirection;
    fn_AAudioStreamBuilder_setSharingMode setSharingMode;
    fn_AAudioStreamBuilder_setSampleRate setSampleRate;
    fn_AAudioStreamBuilder_setChannelCount setChannelCount;
    fn_AAudioStreamBuilder_setFormat setFormat;
    fn_AAudioStreamBuilder_setPerformanceMode setPerformanceMode;
    fn_AAudioStreamBuilder_setUsage setUsage;
    fn_AAudioStreamBuilder_setContentType setContentType;
    fn_AAudioStreamBuilder_setDataCallback setDataCallback;
    fn_AAudioStreamBuilder_openStream openStream;
    fn_AAudioStreamBuilder_delete deleteBuilder;
    fn_AAudioStream_getFramesPerBurst getFramesPerBurst;
    fn_AAudioStream_setBufferSizeInFrames setBufferSizeInFrames;
    fn_AAudioStream_requestStart requestStart;
    fn_AAudioStream_requestStop requestStop;
    fn_AAudioStream_close closeStream;
};

static AAudioApi gAAudio = {};

static bool loadAAudioApi() {
    static bool tried = false;
    if (tried) return gAAudio.loaded;
    tried = true;

    void *lib = dlopen("libaaudio.so", RTLD_NOW);
    if (!lib) {
        log_error("OpenAudio: libaaudio.so not available (Android < 8.0)");
        return false;
    }

    gAAudio.lib = lib;
    gAAudio.createStreamBuilder = (fn_AAudio_createStreamBuilder) dlsym(lib, "AAudio_createStreamBuilder");
    gAAudio.setDirection = (fn_AAudioStreamBuilder_setDirection) dlsym(lib, "AAudioStreamBuilder_setDirection");
    gAAudio.setSharingMode = (fn_AAudioStreamBuilder_setSharingMode) dlsym(lib, "AAudioStreamBuilder_setSharingMode");
    gAAudio.setSampleRate = (fn_AAudioStreamBuilder_setSampleRate) dlsym(lib, "AAudioStreamBuilder_setSampleRate");
    gAAudio.setChannelCount = (fn_AAudioStreamBuilder_setChannelCount) dlsym(lib, "AAudioStreamBuilder_setChannelCount");
    gAAudio.setFormat = (fn_AAudioStreamBuilder_setFormat) dlsym(lib, "AAudioStreamBuilder_setFormat");
    gAAudio.setPerformanceMode = (fn_AAudioStreamBuilder_setPerformanceMode) dlsym(lib, "AAudioStreamBuilder_setPerformanceMode");
    gAAudio.setUsage = (fn_AAudioStreamBuilder_setUsage) dlsym(lib, "AAudioStreamBuilder_setUsage");
    gAAudio.setContentType = (fn_AAudioStreamBuilder_setContentType) dlsym(lib, "AAudioStreamBuilder_setContentType");
    gAAudio.setDataCallback = (fn_AAudioStreamBuilder_setDataCallback) dlsym(lib, "AAudioStreamBuilder_setDataCallback");
    gAAudio.openStream = (fn_AAudioStreamBuilder_openStream) dlsym(lib, "AAudioStreamBuilder_openStream");
    gAAudio.deleteBuilder = (fn_AAudioStreamBuilder_delete) dlsym(lib, "AAudioStreamBuilder_delete");
    gAAudio.getFramesPerBurst = (fn_AAudioStream_getFramesPerBurst) dlsym(lib, "AAudioStream_getFramesPerBurst");
    gAAudio.setBufferSizeInFrames = (fn_AAudioStream_setBufferSizeInFrames) dlsym(lib, "AAudioStream_setBufferSizeInFrames");
    gAAudio.requestStart = (fn_AAudioStream_requestStart) dlsym(lib, "AAudioStream_requestStart");
    gAAudio.requestStop = (fn_AAudioStream_requestStop) dlsym(lib, "AAudioStream_requestStop");
    gAAudio.closeStream = (fn_AAudioStream_close) dlsym(lib, "AAudioStream_close");

    gAAudio.loaded = (gAAudio.createStreamBuilder && gAAudio.setDirection &&
                      gAAudio.setSharingMode && gAAudio.setSampleRate &&
                      gAAudio.setChannelCount && gAAudio.setFormat &&
                      gAAudio.setPerformanceMode && gAAudio.setDataCallback &&
                      gAAudio.openStream && gAAudio.deleteBuilder &&
                      gAAudio.getFramesPerBurst && gAAudio.setBufferSizeInFrames &&
                      gAAudio.requestStart && gAAudio.requestStop && gAAudio.closeStream);
    return gAAudio.loaded;
}

struct AudioState {
    OpusDecoder *decoder;
    AAudioStream *stream;

    int16_t ring[OPEN_AUDIO_RING_FRAMES * OPEN_AUDIO_CHANNELS];
    uint64_t writeFrames;
    uint64_t readFrames;

    int16_t decodeScratch[OPEN_AUDIO_MAX_DECODE_FRAMES * OPEN_AUDIO_CHANNELS];
    bool loggedFirst;
};

static aaudio_data_callback_result_t aaudioDataCallback(
        AAudioStream * /*stream*/,
        void *userData,
        void *audioData,
        int32_t numFrames) {
    auto *s = (AudioState *) userData;
    auto *out = (int16_t *) audioData;
    if (!s || numFrames <= 0) {
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    uint64_t w = __atomic_load_n(&s->writeFrames, __ATOMIC_ACQUIRE);
    uint64_t r = __atomic_load_n(&s->readFrames, __ATOMIC_RELAXED);
    uint64_t avail = (w > r) ? (w - r) : 0;

    /* Enforce hard latency ceiling: snap back to 15ms if backlog exceeds 45ms */
    if (avail > OPEN_AUDIO_MAX_BACKLOG_FRAMES) {
        r = w - OPEN_AUDIO_TARGET_BACKLOG_FRAMES;
        avail = OPEN_AUDIO_TARGET_BACKLOG_FRAMES;
    }

    uint32_t toCopy = ((uint64_t) numFrames <= avail) ? (uint32_t) numFrames : (uint32_t) avail;
    for (uint32_t i = 0; i < toCopy; ++i) {
        size_t idx = (size_t) ((r + i) & OPEN_AUDIO_RING_MASK) * OPEN_AUDIO_CHANNELS;
        out[i * 2] = s->ring[idx];
        out[i * 2 + 1] = s->ring[idx + 1];
    }

    if (toCopy < (uint32_t) numFrames) {
        memset(out + toCopy * OPEN_AUDIO_CHANNELS, 0,
               (size_t) ((uint32_t) numFrames - toCopy) * OPEN_AUDIO_CHANNELS * sizeof(int16_t));
    }

    __atomic_store_n(&s->readFrames, r + toCopy, __ATOMIC_RELEASE);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static AudioState *audioGetOrCreateState(rfbClient *client) {
    auto ex = getClientExtension(client);
    if (!ex) return nullptr;
    if (ex->audio) return ex->audio;

    if (!loadAAudioApi()) return nullptr;

    int opusErr = 0;
    OpusDecoder *dec = opus_decoder_create(OPEN_AUDIO_SAMPLE_RATE, OPEN_AUDIO_CHANNELS, &opusErr);
    if (!dec || opusErr != OPUS_OK) {
        log_error("OpenAudio: opus_decoder_create failed (%d)", opusErr);
        return nullptr;
    }

    auto *s = (AudioState *) calloc(1, sizeof(AudioState));
    if (!s) {
        opus_decoder_destroy(dec);
        return nullptr;
    }
    s->decoder = dec;

    AAudioStreamBuilder *builder = nullptr;
    if (gAAudio.createStreamBuilder(&builder) != AAUDIO_OK || !builder) {
        log_error("OpenAudio: AAudio_createStreamBuilder failed");
        opus_decoder_destroy(dec);
        free(s);
        return nullptr;
    }

    gAAudio.setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    gAAudio.setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    gAAudio.setSampleRate(builder, OPEN_AUDIO_SAMPLE_RATE);
    gAAudio.setChannelCount(builder, OPEN_AUDIO_CHANNELS);
    gAAudio.setFormat(builder, AAUDIO_FORMAT_PCM_I16);
    gAAudio.setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    if (gAAudio.setUsage) {
        gAAudio.setUsage(builder, AAUDIO_USAGE_MEDIA);
    }
    if (gAAudio.setContentType) {
        gAAudio.setContentType(builder, AAUDIO_CONTENT_TYPE_MUSIC);
    }
    gAAudio.setDataCallback(builder, aaudioDataCallback, s);

    AAudioStream *stream = nullptr;
    aaudio_result_t res = gAAudio.openStream(builder, &stream);
    gAAudio.deleteBuilder(builder);

    if (res != AAUDIO_OK || !stream) {
        log_error("OpenAudio: AAudio openStream failed (%d)", res);
        opus_decoder_destroy(dec);
        free(s);
        return nullptr;
    }

    int32_t burst = gAAudio.getFramesPerBurst(stream);
    if (burst > 0) {
        gAAudio.setBufferSizeInFrames(stream, burst * 2);
    }

    res = gAAudio.requestStart(stream);
    if (res != AAUDIO_OK) {
        log_error("OpenAudio: AAudio requestStart failed (%d)", res);
        gAAudio.closeStream(stream);
        opus_decoder_destroy(dec);
        free(s);
        return nullptr;
    }

    s->stream = stream;
    ex->audio = s;
    log_info("OpenAudio: Started native libopus + AAudio low-latency output (48kHz stereo, burst=%d frames)", burst);
    return s;
}

static void audioHandleOpusPacket(rfbClient *client, const uint8_t *data, size_t len) {
    if (!client || !data || len == 0) return;

    AudioState *s = audioGetOrCreateState(client);
    if (!s || !s->decoder) return;

    int decodedFrames = opus_decode(s->decoder, data, (opus_int32) len,
                                    s->decodeScratch, OPEN_AUDIO_MAX_DECODE_FRAMES, 0);
    if (decodedFrames <= 0) return;

    uint64_t w = __atomic_load_n(&s->writeFrames, __ATOMIC_RELAXED);
    for (int i = 0; i < decodedFrames; ++i) {
        size_t idx = (size_t) ((w + (uint64_t) i) & OPEN_AUDIO_RING_MASK) * OPEN_AUDIO_CHANNELS;
        s->ring[idx] = s->decodeScratch[i * 2];
        s->ring[idx + 1] = s->decodeScratch[i * 2 + 1];
    }
    __atomic_store_n(&s->writeFrames, w + (uint64_t) decodedFrames, __ATOMIC_RELEASE);

    if (!s->loggedFirst) {
        s->loggedFirst = true;
        log_info("OpenAudio: First native Opus frame decoded (%d frames = %.1f ms)",
                 decodedFrames, (double) decodedFrames * 1000.0 / OPEN_AUDIO_SAMPLE_RATE);
    }
}

static void freeAudioState(rfbClient *client) {
    auto ex = getClientExtension(client);
    if (!ex || !ex->audio) return;

    AudioState *s = ex->audio;
    ex->audio = nullptr;

    if (s->stream && gAAudio.loaded) {
        gAAudio.requestStop(s->stream);
        gAAudio.closeStream(s->stream);
        s->stream = nullptr;
    }
    if (s->decoder) {
        opus_decoder_destroy(s->decoder);
        s->decoder = nullptr;
    }
    free(s);
    log_info("OpenAudio: Stopped native libopus + AAudio output");
}

#endif // AVNC_AUDIOEXTENSION_H
