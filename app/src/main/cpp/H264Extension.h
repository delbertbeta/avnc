/*
 * Copyright (c) 2026  delbertbeta.
 *
 * SPDX-License-Identifier:  GPL-3.0-or-later
 *
 * Open H.264 (RFB encoding 50) protocol extension for AVNC using Android NDK AMediaCodec.
 */

#ifndef AVNC_H264EXTENSION_H
#define AVNC_H264EXTENSION_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <rfb/rfbclient.h>

#include "ClientEx.h"
#include "Utility.h"

#define RFB_ENCODING_OPEN_H264            50
#define RFB_ENCODING_OPEN_AV1             51
#define RFB_ENCODING_FENCE                (-312)
#define RFB_ENCODING_CONTINUOUS_UPDATES   (-313)
#define RFB_ENCODING_OPEN_OPUS            (-351)
#define RFB_ENCODING_WAYVNC_PRIVACY       (-352)
#define RFB_ENCODING_OPEN_OPUS_MUTE_HOST  (-353)
#define RFB_ENCODING_OPEN_TOUCH           (-354)
#define RFB_ENCODING_OPEN_AUTO_IME        (-355)
#define RFB_MSG_CONTINUOUS_UPDATES        150
#define RFB_SERVER_MSG_OPEN_OPUS          180
#define RFB_CLIENT_MSG_OPEN_TOUCH         181
#define RFB_MSG_FENCE                     248
#define RFB_FENCE_REQUEST                 0x80000000u
#define RFB_FENCE_MAX_PAYLOAD             64
#define OPEN_OPUS_MAX_PACKET_BYTES        4096
#define OPEN_H264_MAX_CONTEXTS            64
#define OPEN_H264_MAX_PAYLOAD_BYTES       (32 * 1024 * 1024)

static void avncOnImeFocusChanged(rfbClient *client, bool focused);

static rfbBool avncWriteToServer(rfbClient *client, const void *buf, unsigned int len) {
    if (!client || !buf || len == 0) return FALSE;
    auto ex = getClientExtension(client);
    if (ex) LOCK(ex->sendMutex);
    rfbBool ok = WriteToRFBServer(client, reinterpret_cast<const char *>(buf), len);
    if (ex) UNLOCK(ex->sendMutex);
    return ok;
}

static rfbBool sendEnableContinuousUpdates(rfbClient *client, bool enable) {
    if (!client) return FALSE;
    auto ex = getClientExtension(client);
    uint16_t w = (enable && client->width > 0) ? (uint16_t) client->width : 0;
    uint16_t h = (enable && client->height > 0) ? (uint16_t) client->height : 0;
    uint8_t msg[10];
    msg[0] = RFB_MSG_CONTINUOUS_UPDATES;
    msg[1] = enable ? 1 : 0;
    msg[2] = 0;
    msg[3] = 0;
    msg[4] = 0;
    msg[5] = 0;
    msg[6] = (uint8_t) ((w >> 8) & 0xFF);
    msg[7] = (uint8_t) (w & 0xFF);
    msg[8] = (uint8_t) ((h >> 8) & 0xFF);
    msg[9] = (uint8_t) (h & 0xFF);

    rfbBool ok = avncWriteToServer(client, msg, sizeof(msg));
    if (ok && ex) {
        ex->continuousUpdatesEnabled = enable;
        client->pauseFramebufferUpdates = (enable || ex->updatesPaused) ? TRUE : FALSE;
    }
    return ok;
}

#include "AudioExtension.h"

/* Android MediaCodec color format constants (API 21+) */
#define AVNC_COLOR_YUV420_PLANAR           19          /* I420 */
#define AVNC_COLOR_YUV420_SEMIPLANAR       21          /* NV12 */
#define AVNC_COLOR_YUV420_FLEXIBLE         2135033992  /* 0x7F420888 */
#define AVNC_COLOR_QCOM_YUV420_SEMIPLANAR  0x7FA30C00

struct H264Context {
    uint16_t x;
    uint16_t y;
    uint16_t width;
    uint16_t height;
    uint32_t encoding;

    AMediaCodec *codec;

    int32_t fmtWidth;
    int32_t fmtHeight;
    int32_t stride;
    int32_t sliceHeight;
    int32_t colorFormat;
    int32_t cropLeft;
    int32_t cropTop;
    int32_t cropRight;
    int32_t cropBottom;
    bool hasCrop;
    bool hasDecodedFrame;

    int64_t ptsUs;
};

struct H264State {
    H264Context *contexts[OPEN_H264_MAX_CONTEXTS];
    int numContexts;
    uint8_t *rxBuf;
    size_t rxCap;
};

static inline uint8_t h264ClampByte(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (uint8_t) v;
}

static void h264DestroyContext(H264Context *ctx) {
    if (!ctx) return;
    if (ctx->codec) {
        AMediaCodec_stop(ctx->codec);
        AMediaCodec_delete(ctx->codec);
        ctx->codec = nullptr;
    }
    free(ctx);
}

static void h264DestroyAllContexts(H264State *state) {
    if (!state) return;
    for (int i = 0; i < state->numContexts; ++i) {
        h264DestroyContext(state->contexts[i]);
        state->contexts[i] = nullptr;
    }
    state->numContexts = 0;
}

static H264State *h264GetOrCreateState(rfbClient *client) {
    auto ex = getClientExtension(client);
    if (!ex) return nullptr;
    if (!ex->h264) {
        auto state = (H264State *) calloc(1, sizeof(H264State));
        if (!state) return nullptr;
        ex->h264 = state;
    }
    return ex->h264;
}

static void resetH264State(rfbClient *client) {
    auto ex = getClientExtension(client);
    if (ex && ex->h264) {
        h264DestroyAllContexts(ex->h264);
    }
}

static void freeH264State(rfbClient *client) {
    auto ex = getClientExtension(client);
    if (ex && ex->h264) {
        h264DestroyAllContexts(ex->h264);
        free(ex->h264->rxBuf);
        free(ex->h264);
        ex->h264 = nullptr;
    }
}

/* Locate Annex-B start code (00 00 01 or 00 00 00 01) starting at pos. */
static size_t h264FindStartCode(const uint8_t *data, size_t len, size_t pos, size_t *scLenOut) {
    while (pos + 3 <= len) {
        if (data[pos] == 0x00 && data[pos + 1] == 0x00) {
            if (data[pos + 2] == 0x01) {
                if (scLenOut) *scLenOut = 3;
                return pos;
            }
            if (pos + 4 <= len && data[pos + 2] == 0x00 && data[pos + 3] == 0x01) {
                if (scLenOut) *scLenOut = 4;
                return pos;
            }
        }
        ++pos;
    }
    if (scLenOut) *scLenOut = 0;
    return len;
}

/* Extract first SPS (NAL 7) and PPS (NAL 8) including their start codes if present. */
static void h264ExtractSpsPps(const uint8_t *data, size_t len,
                              const uint8_t **spsOut, size_t *spsLenOut,
                              const uint8_t **ppsOut, size_t *ppsLenOut) {
    *spsOut = nullptr;
    *spsLenOut = 0;
    *ppsOut = nullptr;
    *ppsLenOut = 0;

    size_t scLen = 0;
    size_t pos = h264FindStartCode(data, len, 0, &scLen);
    while (pos < len) {
        size_t nalStart = pos + scLen;
        size_t nextScLen = 0;
        size_t nextPos = h264FindStartCode(data, len, nalStart, &nextScLen);

        if (nalStart < nextPos) {
            uint8_t nalType = data[nalStart] & 0x1F;
            if (nalType == 7 && *spsOut == nullptr) {
                *spsOut = data + pos;
                *spsLenOut = nextPos - pos;
            } else if (nalType == 8 && *ppsOut == nullptr) {
                *ppsOut = data + pos;
                *ppsLenOut = nextPos - pos;
            }
        }
        pos = nextPos;
        scLen = nextScLen;
    }
}

static void h264UpdateOutputFormat(H264Context *ctx, AMediaFormat *fmt) {
    if (!ctx || !fmt) return;

    int32_t val = 0;
    if (AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, &val) && val > 0)
        ctx->fmtWidth = val;
    if (AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, &val) && val > 0)
        ctx->fmtHeight = val;
    if (AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_STRIDE, &val) && val > 0)
        ctx->stride = val;
    if (AMediaFormat_getInt32(fmt, "slice-height", &val) && val > 0)
        ctx->sliceHeight = val;
    if (AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, &val))
        ctx->colorFormat = val;

    int32_t cl = 0, ct = 0, cr = 0, cb = 0;
    if (AMediaFormat_getInt32(fmt, "crop-left", &cl) &&
        AMediaFormat_getInt32(fmt, "crop-top", &ct) &&
        AMediaFormat_getInt32(fmt, "crop-right", &cr) &&
        AMediaFormat_getInt32(fmt, "crop-bottom", &cb)) {
        ctx->cropLeft = cl;
        ctx->cropTop = ct;
        ctx->cropRight = cr;
        ctx->cropBottom = cb;
        ctx->hasCrop = true;
    }

    if (ctx->stride <= 0) ctx->stride = ctx->fmtWidth > 0 ? ctx->fmtWidth : ctx->width;
    if (ctx->sliceHeight <= 0) ctx->sliceHeight = ctx->fmtHeight > 0 ? ctx->fmtHeight : ctx->height;

    log_info("OpenH264 output format: %dx%d stride=%d slice=%d colorFmt=0x%x crop=%d(%d,%d,%d,%d)",
             ctx->fmtWidth, ctx->fmtHeight, ctx->stride, ctx->sliceHeight,
             ctx->colorFormat, ctx->hasCrop ? 1 : 0,
             ctx->cropLeft, ctx->cropTop, ctx->cropRight, ctx->cropBottom);
}

static H264Context *h264CreateContext(uint16_t x, uint16_t y, uint16_t width, uint16_t height,
                                      uint32_t encoding,
                                      const uint8_t *initialData, size_t initialLen) {
    bool isAv1 = (encoding == RFB_ENCODING_OPEN_AV1);
    const char *mime = isAv1 ? "video/av01" : "video/avc";

    AMediaCodec *codec = AMediaCodec_createDecoderByType(mime);
    if (!codec) {
        log_error("OpenVideo: AMediaCodec_createDecoderByType(%s) failed", mime);
        return nullptr;
    }

    AMediaFormat *fmt = AMediaFormat_new();
    if (!fmt) {
        AMediaCodec_delete(codec);
        return nullptr;
    }

    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, mime);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, width);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, height);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, AVNC_COLOR_YUV420_FLEXIBLE);
    AMediaFormat_setInt32(fmt, "low-latency", 1);
    AMediaFormat_setInt32(fmt, "priority", 0);
    AMediaFormat_setInt32(fmt, "operating-rate", 120);

    const uint8_t *sps = nullptr, *pps = nullptr;
    size_t spsLen = 0, ppsLen = 0;
    if (!isAv1 && initialData && initialLen > 0) {
        h264ExtractSpsPps(initialData, initialLen, &sps, &spsLen, &pps, &ppsLen);
        if (sps && spsLen > 0) {
            AMediaFormat_setBuffer(fmt, "csd-0", (void *) sps, spsLen);
        }
        if (pps && ppsLen > 0) {
            AMediaFormat_setBuffer(fmt, "csd-1", (void *) pps, ppsLen);
        }
    }

    media_status_t st = AMediaCodec_configure(codec, fmt, nullptr, nullptr, 0);
    AMediaFormat_delete(fmt);
    if (st != AMEDIA_OK) {
        log_error("OpenVideo: AMediaCodec_configure(%s) failed (%d) for %ux%u", mime, (int) st, width, height);
        AMediaCodec_delete(codec);
        return nullptr;
    }

    st = AMediaCodec_start(codec);
    if (st != AMEDIA_OK) {
        log_error("OpenVideo: AMediaCodec_start(%s) failed (%d)", mime, (int) st);
        AMediaCodec_delete(codec);
        return nullptr;
    }

    auto ctx = (H264Context *) calloc(1, sizeof(H264Context));
    if (!ctx) {
        AMediaCodec_stop(codec);
        AMediaCodec_delete(codec);
        return nullptr;
    }

    ctx->x = x;
    ctx->y = y;
    ctx->width = width;
    ctx->height = height;
    ctx->encoding = encoding;
    ctx->codec = codec;
    ctx->fmtWidth = width;
    ctx->fmtHeight = height;
    ctx->stride = width;
    ctx->sliceHeight = height;
    ctx->colorFormat = AVNC_COLOR_YUV420_SEMIPLANAR;

    AMediaFormat *outFmt = AMediaCodec_getOutputFormat(codec);
    if (outFmt) {
        h264UpdateOutputFormat(ctx, outFmt);
        AMediaFormat_delete(outFmt);
    }

    log_info("OpenVideo: Created AMediaCodec (%s) decoder for rect (%u,%u %ux%u) sps=%zu pps=%zu",
             mime, x, y, width, height, spsLen, ppsLen);
    return ctx;
}

static H264Context *h264GetContext(H264State *state,
                                   uint16_t x, uint16_t y, uint16_t width, uint16_t height,
                                   uint32_t encoding,
                                   bool forceReset,
                                   const uint8_t *initialData, size_t initialLen) {
    for (int i = 0; i < state->numContexts; ++i) {
        H264Context *c = state->contexts[i];
        if (c && c->x == x && c->y == y && c->width == width && c->height == height &&
            c->encoding == encoding) {
            if (forceReset) {
                h264DestroyContext(c);
                state->contexts[i] = h264CreateContext(x, y, width, height, encoding, initialData, initialLen);
                if (!state->contexts[i]) {
                    state->contexts[i] = state->contexts[--state->numContexts];
                    state->contexts[state->numContexts] = nullptr;
                    return nullptr;
                }
                return state->contexts[i];
            }
            return c;
        }
    }

    if (state->numContexts >= OPEN_H264_MAX_CONTEXTS) {
        log_error("OpenVideo: Max contexts (%d) reached, resetting all", OPEN_H264_MAX_CONTEXTS);
        h264DestroyAllContexts(state);
    }

    H264Context *c = h264CreateContext(x, y, width, height, encoding, initialData, initialLen);
    if (!c) return nullptr;
    state->contexts[state->numContexts++] = c;
    return c;
}

/*
 * Convert decoded YUV420 (NV12 semi-planar or I420 planar, BT.709 limited range)
 * directly into AVNC's 32-bit BGRA framebuffer at (ctx->x, ctx->y).
 */
static void h264BlitYuvToBgra(rfbClient *client, H264Context *ctx,
                              const uint8_t *yuv, size_t yuvSize) {
    if (!client || !ctx || !yuv || client->format.bitsPerPixel != 32) return;

    auto ex = getClientExtension(client);
    if (!ex) return;

    int32_t stride = ctx->stride > 0 ? ctx->stride : (int32_t) ctx->width;
    int32_t sliceH = ctx->sliceHeight > 0 ? ctx->sliceHeight : (int32_t) ctx->height;
    int32_t srcX0 = ctx->hasCrop ? ctx->cropLeft : 0;
    int32_t srcY0 = ctx->hasCrop ? ctx->cropTop : 0;
    int32_t srcW = ctx->hasCrop ? (ctx->cropRight - ctx->cropLeft + 1) : (int32_t) ctx->width;
    int32_t srcH = ctx->hasCrop ? (ctx->cropBottom - ctx->cropTop + 1) : (int32_t) ctx->height;

    if (srcW > (int32_t) ctx->width) srcW = ctx->width;
    if (srcH > (int32_t) ctx->height) srcH = ctx->height;
    if (srcW <= 0 || srcH <= 0 || stride <= 0 || sliceH <= 0) return;

    bool isPlanar = (ctx->colorFormat == AVNC_COLOR_YUV420_PLANAR);
    size_t yPlaneSize = (size_t) stride * (size_t) sliceH;
    size_t minNeeded = yPlaneSize + (yPlaneSize / 2);

    if (yuvSize < minNeeded) {
        /* Some decoders omit vertical padding between Y and UV; retry with fmtHeight */
        int32_t fallbackSlice = ctx->fmtHeight > 0 ? ctx->fmtHeight : (int32_t) ctx->height;
        size_t fbYSize = (size_t) stride * (size_t) fallbackSlice;
        if (yuvSize >= fbYSize + (fbYSize / 2)) {
            sliceH = fallbackSlice;
            yPlaneSize = fbYSize;
        } else {
            log_error("OpenH264: Output buffer too small (%zu < %zu) stride=%d slice=%d",
                      yuvSize, minNeeded, stride, sliceH);
            return;
        }
    }

    const uint8_t *yPlane = yuv;
    const uint8_t *uvPlane = yuv + yPlaneSize;
    const uint8_t *uPlane = uvPlane;
    const uint8_t *vPlane = uvPlane + ((size_t) (stride / 2) * (size_t) (sliceH / 2));
    int32_t uvStride = isPlanar ? (stride / 2) : stride;

    LOCK(ex->mutex);
    if (client->frameBuffer && ex->fbRealWidth > 0 && ex->fbRealHeight > 0) {
        int32_t dstX0 = ctx->x;
        int32_t dstY0 = ctx->y;
        int32_t copyW = srcW;
        int32_t copyH = srcH;

        if (dstX0 + copyW > ex->fbRealWidth) copyW = ex->fbRealWidth - dstX0;
        if (dstY0 + copyH > ex->fbRealHeight) copyH = ex->fbRealHeight - dstY0;

        if (copyW > 0 && copyH > 0) {
#if defined(__aarch64__)
            const int16x8_t vYBias = vdupq_n_s16(16);
            const int16x8_t vUVBias = vdupq_n_s16(128);
            const int16x8_t vYCoef = vdupq_n_s16(75);
            const int16x8_t vRCoef = vdupq_n_s16(115);
            const int16x8_t vGUCoef = vdupq_n_s16(14);
            const int16x8_t vGVCoef = vdupq_n_s16(34);
            const int16x8_t vBCoef = vdupq_n_s16(135);
            const uint8x16_t vAlpha = vdupq_n_u8(255);
            const bool neonAlignedX = ((srcX0 & 1) == 0);
#endif
            for (int32_t row = 0; row < copyH; ++row) {
                int32_t sy = srcY0 + row;
                const uint8_t *yRow = yPlane + (size_t) sy * (size_t) stride + srcX0;
                uint8_t *dstRow = client->frameBuffer +
                                  (((size_t) (dstY0 + row) * (size_t) ex->fbRealWidth) + (size_t) dstX0) * 4;

                int32_t uvRowIdx = sy >> 1;
                int32_t col = 0;
                if (isPlanar) {
                    const uint8_t *uRow = uPlane + (size_t) uvRowIdx * (size_t) uvStride;
                    const uint8_t *vRow = vPlane + (size_t) uvRowIdx * (size_t) uvStride;
#if defined(__aarch64__)
                    if (neonAlignedX) {
                        for (; col + 16 <= copyW; col += 16) {
                            int32_t uvCol = (srcX0 + col) >> 1;
                            uint8x16_t y16 = vld1q_u8(yRow + col);
                            uint8x8_t u8 = vld1_u8(uRow + uvCol);
                            uint8x8_t v8 = vld1_u8(vRow + uvCol);
                            uint8x8x2_t uDup = vzip_u8(u8, u8);
                            uint8x8x2_t vDup = vzip_u8(v8, v8);

                            int16x8_t yLo = vmulq_s16(vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(y16))), vYBias), vYCoef);
                            int16x8_t yHi = vmulq_s16(vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(y16))), vYBias), vYCoef);
                            int16x8_t dLo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(uDup.val[0])), vUVBias);
                            int16x8_t dHi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(uDup.val[1])), vUVBias);
                            int16x8_t eLo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vDup.val[0])), vUVBias);
                            int16x8_t eHi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vDup.val[1])), vUVBias);

                            uint8x8_t bLo = vqrshrun_n_s16(vqaddq_s16(yLo, vmulq_s16(dLo, vBCoef)), 6);
                            uint8x8_t bHi = vqrshrun_n_s16(vqaddq_s16(yHi, vmulq_s16(dHi, vBCoef)), 6);
                            uint8x8_t gLo = vqrshrun_n_s16(vqsubq_s16(vqsubq_s16(yLo, vmulq_s16(dLo, vGUCoef)), vmulq_s16(eLo, vGVCoef)), 6);
                            uint8x8_t gHi = vqrshrun_n_s16(vqsubq_s16(vqsubq_s16(yHi, vmulq_s16(dHi, vGUCoef)), vmulq_s16(eHi, vGVCoef)), 6);
                            uint8x8_t rLo = vqrshrun_n_s16(vqaddq_s16(yLo, vmulq_s16(eLo, vRCoef)), 6);
                            uint8x8_t rHi = vqrshrun_n_s16(vqaddq_s16(yHi, vmulq_s16(eHi, vRCoef)), 6);

                            uint8x16x4_t bgra;
                            bgra.val[0] = vcombine_u8(bLo, bHi);
                            bgra.val[1] = vcombine_u8(gLo, gHi);
                            bgra.val[2] = vcombine_u8(rLo, rHi);
                            bgra.val[3] = vAlpha;
                            vst4q_u8(dstRow + col * 4, bgra);
                        }
                    }
#endif
                    for (; col < copyW; ++col) {
                        int32_t sx = srcX0 + col;
                        int yVal = 298 * ((int) yRow[col] - 16);
                        int d = (int) uRow[sx >> 1] - 128;
                        int e = (int) vRow[sx >> 1] - 128;

                        dstRow[col * 4 + 0] = h264ClampByte((yVal + 541 * d + 128) >> 8);
                        dstRow[col * 4 + 1] = h264ClampByte((yVal - 55 * d - 136 * e + 128) >> 8);
                        dstRow[col * 4 + 2] = h264ClampByte((yVal + 459 * e + 128) >> 8);
                        dstRow[col * 4 + 3] = 255;
                    }
                } else {
                    const uint8_t *uvRow = uvPlane + (size_t) uvRowIdx * (size_t) uvStride;
#if defined(__aarch64__)
                    if (neonAlignedX) {
                        for (; col + 16 <= copyW; col += 16) {
                            uint8x16_t y16 = vld1q_u8(yRow + col);
                            uint8x8x2_t uvPairs = vld2_u8(uvRow + srcX0 + col);
                            uint8x8x2_t uDup = vzip_u8(uvPairs.val[0], uvPairs.val[0]);
                            uint8x8x2_t vDup = vzip_u8(uvPairs.val[1], uvPairs.val[1]);

                            int16x8_t yLo = vmulq_s16(vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(y16))), vYBias), vYCoef);
                            int16x8_t yHi = vmulq_s16(vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(y16))), vYBias), vYCoef);
                            int16x8_t dLo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(uDup.val[0])), vUVBias);
                            int16x8_t dHi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(uDup.val[1])), vUVBias);
                            int16x8_t eLo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vDup.val[0])), vUVBias);
                            int16x8_t eHi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vDup.val[1])), vUVBias);

                            uint8x8_t bLo = vqrshrun_n_s16(vqaddq_s16(yLo, vmulq_s16(dLo, vBCoef)), 6);
                            uint8x8_t bHi = vqrshrun_n_s16(vqaddq_s16(yHi, vmulq_s16(dHi, vBCoef)), 6);
                            uint8x8_t gLo = vqrshrun_n_s16(vqsubq_s16(vqsubq_s16(yLo, vmulq_s16(dLo, vGUCoef)), vmulq_s16(eLo, vGVCoef)), 6);
                            uint8x8_t gHi = vqrshrun_n_s16(vqsubq_s16(vqsubq_s16(yHi, vmulq_s16(dHi, vGUCoef)), vmulq_s16(eHi, vGVCoef)), 6);
                            uint8x8_t rLo = vqrshrun_n_s16(vqaddq_s16(yLo, vmulq_s16(eLo, vRCoef)), 6);
                            uint8x8_t rHi = vqrshrun_n_s16(vqaddq_s16(yHi, vmulq_s16(eHi, vRCoef)), 6);

                            uint8x16x4_t bgra;
                            bgra.val[0] = vcombine_u8(bLo, bHi);
                            bgra.val[1] = vcombine_u8(gLo, gHi);
                            bgra.val[2] = vcombine_u8(rLo, rHi);
                            bgra.val[3] = vAlpha;
                            vst4q_u8(dstRow + col * 4, bgra);
                        }
                    }
#endif
                    for (; col < copyW; ++col) {
                        int32_t sx = srcX0 + col;
                        int32_t uvOff = (sx & ~1);
                        int yVal = 298 * ((int) yRow[col] - 16);
                        int d = (int) uvRow[uvOff] - 128;
                        int e = (int) uvRow[uvOff + 1] - 128;

                        dstRow[col * 4 + 0] = h264ClampByte((yVal + 541 * d + 128) >> 8);
                        dstRow[col * 4 + 1] = h264ClampByte((yVal - 55 * d - 136 * e + 128) >> 8);
                        dstRow[col * 4 + 2] = h264ClampByte((yVal + 459 * e + 128) >> 8);
                        dstRow[col * 4 + 3] = 255;
                    }
                }
            }
        }
    }
    UNLOCK(ex->mutex);
}

static bool h264DrainOutput(rfbClient *client, H264Context *ctx, int64_t waitUs) {
    bool gotFrame = false;
    bool waited = false;
    AMediaCodecBufferInfo info;

    for (int attempt = 0; attempt < 16; ++attempt) {
        int64_t timeout = (!gotFrame && !waited) ? waitUs : 0;
        ssize_t outIdx = AMediaCodec_dequeueOutputBuffer(ctx->codec, &info, timeout);

        if (outIdx >= 0) {
            size_t outSize = 0;
            uint8_t *outBuf = AMediaCodec_getOutputBuffer(ctx->codec, (size_t) outIdx, &outSize);
            if (outBuf && info.size > 0 && (size_t) info.offset + (size_t) info.size <= outSize) {
                h264BlitYuvToBgra(client, ctx, outBuf + info.offset, (size_t) info.size);
                if (!ctx->hasDecodedFrame) {
                    ctx->hasDecodedFrame = true;
                    log_info("OpenVideo: First %s frame blitted (%ux%u @ %u,%u)",
                             ctx->encoding == RFB_ENCODING_OPEN_AV1 ? "AV1" : "H.264",
                             ctx->width, ctx->height, ctx->x, ctx->y);
                }
                gotFrame = true;
            }
            AMediaCodec_releaseOutputBuffer(ctx->codec, (size_t) outIdx, false);
        } else if (outIdx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat *newFmt = AMediaCodec_getOutputFormat(ctx->codec);
            if (newFmt) {
                h264UpdateOutputFormat(ctx, newFmt);
                AMediaFormat_delete(newFmt);
            }
        } else if (outIdx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
            continue;
        } else {
            waited = true;
            break;
        }
    }

    return gotFrame;
}

static bool h264DecodePacket(rfbClient *client, H264Context *ctx, const uint8_t *data, size_t len) {
    if (!ctx || !ctx->codec || !data || len == 0) return false;

    size_t offset = 0;
    while (offset < len) {
        ssize_t inIdx = AMediaCodec_dequeueInputBuffer(ctx->codec, 20000);
        if (inIdx < 0) {
            /* Drain pending output to avoid pipeline stall and retry */
            h264DrainOutput(client, ctx, 10000);
            inIdx = AMediaCodec_dequeueInputBuffer(ctx->codec, 50000);
            if (inIdx < 0) {
                log_error("OpenH264: dequeueInputBuffer timed out (%zd)", inIdx);
                return false;
            }
        }

        size_t inBufSize = 0;
        uint8_t *inBuf = AMediaCodec_getInputBuffer(ctx->codec, (size_t) inIdx, &inBufSize);
        if (!inBuf || inBufSize == 0) {
            log_error("OpenH264: getInputBuffer returned null");
            return false;
        }

        size_t chunk = len - offset;
        if (chunk > inBufSize) chunk = inBufSize;
        memcpy(inBuf, data + offset, chunk);
        offset += chunk;

        ctx->ptsUs += 16667;
        media_status_t st = AMediaCodec_queueInputBuffer(ctx->codec, (size_t) inIdx, 0, chunk,
                                                         (uint64_t) ctx->ptsUs, 0);
        if (st != AMEDIA_OK) {
            log_error("OpenH264: queueInputBuffer failed (%d)", (int) st);
            return false;
        }
    }

    /* Wait briefly for decoded output (shorter after first frame for crisp low-latency) */
    h264DrainOutput(client, ctx, ctx->hasDecodedFrame ? 12000 : 40000);
    return true;
}

/**
 * LibVNCClient extension callback for RFB Open H.264 (encoding 50).
 */
static rfbBool handleOpenH264Encoding(rfbClient *client, rfbFramebufferUpdateRectHeader *rect) {
    if (rect->encoding != RFB_ENCODING_OPEN_H264 && rect->encoding != RFB_ENCODING_OPEN_AV1) {
        return FALSE;
    }

    uint32_t rawHdr[2];
    if (!ReadFromRFBServer(client, (char *) rawHdr, sizeof(rawHdr))) {
        log_error("OpenH264: Failed reading 8-byte header");
        return FALSE;
    }

    uint32_t length = rfbClientSwap32IfLE(rawHdr[0]);
    uint32_t flags = rfbClientSwap32IfLE(rawHdr[1]);

    if (length > OPEN_H264_MAX_PAYLOAD_BYTES) {
        log_error("OpenH264: Payload too large (%u bytes)", length);
        return FALSE;
    }

    H264State *state = h264GetOrCreateState(client);
    if (!state) {
        log_error("OpenH264: Failed allocating H264State");
        return FALSE;
    }

    if (length > 0) {
        if (length > state->rxCap) {
            auto newBuf = (uint8_t *) realloc(state->rxBuf, length);
            if (!newBuf) {
                log_error("OpenH264: Failed allocating %u bytes rx buffer", length);
                return FALSE;
            }
            state->rxBuf = newBuf;
            state->rxCap = length;
        }
        if (!ReadFromRFBServer(client, (char *) state->rxBuf, length)) {
            log_error("OpenH264: Failed reading %u-byte payload", length);
            return FALSE;
        }
    }

    /*
     * Reset handling:
     * - Standard RFB Open H.264 spec: bit 0 (0x01) = reset context, bit 1 (0x02) = reset all contexts
     * - neatvnc quirk: sends length=0, flags=1 for full reset of all contexts
     */
    if (length == 0) {
        if (flags != 0) {
            log_info("OpenH264: Resetting all contexts (length=0, flags=0x%x)", flags);
            h264DestroyAllContexts(state);
        }
        return TRUE;
    }

    if (flags & 0x02) {
        log_info("OpenH264: Resetting all contexts (flags=0x%x)", flags);
        h264DestroyAllContexts(state);
    }

    if (rect->r.w == 0 || rect->r.h == 0) {
        return TRUE;
    }

    bool resetCtx = (flags & 0x01) != 0;
    H264Context *ctx = h264GetContext(state, rect->r.x, rect->r.y, rect->r.w, rect->r.h,
                                      rect->encoding, resetCtx, state->rxBuf, length);
    if (!ctx) {
        log_error("OpenVideo: Unable to initialize decoder (enc=%u) for rect (%u,%u %ux%u)",
                  rect->encoding, rect->r.x, rect->r.y, rect->r.w, rect->r.h);
        /* Still return TRUE so we stay in sync on the RFB TCP stream */
        return TRUE;
    }

    if (!h264DecodePacket(client, ctx, state->rxBuf, length)) {
        /* Try recreating decoder once on transient codec error */
        log_error("OpenVideo: Decode failed, resetting context for next keyframe");
        h264GetContext(state, rect->r.x, rect->r.y, rect->r.w, rect->r.h,
                       rect->encoding, true, state->rxBuf, length);
    }

    return TRUE;
}

static bool h264DeviceSupportsAv1() {
    static int cached = 0;
    if (cached == 0) {
        AMediaCodec *probe = AMediaCodec_createDecoderByType("video/av01");
        if (probe) {
            AMediaCodec_delete(probe);
            cached = 1;
        } else {
            cached = -1;
        }
        log_info("OpenVideo: Device AV1 decoder probe: %s", cached == 1 ? "available" : "unavailable");
    }
    return cached == 1;
}

/**
 * Send SetEncodings placing Open AV1 (51) and Open H.264 (50) FIRST so neatvnc-av1/wayvnc
 * prioritize hardware AV1 -> H.264 over Tight/ZRLE, while keeping all standard fallbacks.
 */
static rfbBool sendOpenH264PreferredEncodings(rfbClient *client) {
    if (!client) return FALSE;

    union {
        char bytes[sz_rfbSetEncodingsMsg + 64 * 4];
        rfbSetEncodingsMsg msg;
    } buf;

    rfbSetEncodingsMsg *se = &buf.msg;
    auto encs = (uint32_t *) (&buf.bytes[sz_rfbSetEncodingsMsg]);

    se->type = rfbSetEncodings;
    se->pad = 0;
    uint16_t n = 0;

    auto addEnc = [&](int32_t enc) {
        if (n < 64) {
            encs[n++] = rfbClientSwap32IfLE((uint32_t) enc);
        }
    };

    auto ex = getClientExtension(client);
    bool useRaw = (ex && ex->useRawEncoding);
    int audioMode = ex ? ex->audioMode : 0;
    bool wantPrivacy = (ex && ex->privacyMode);

    /* 1. Prefer Open AV1 (51) -> Open H.264 (50), unless Raw was explicitly selected */
    bool wantAv1 = false;
    if (useRaw) {
        addEnc(rfbEncodingRaw);
    } else {
        wantAv1 = h264DeviceSupportsAv1();
        if (wantAv1) {
            addEnc(RFB_ENCODING_OPEN_AV1);
        }
        addEnc(RFB_ENCODING_OPEN_H264);

        /* 2. Standard fallback encodings (same order as libvncclient) */
        addEnc(rfbEncodingCopyRect);
        addEnc(rfbEncodingTight);
        addEnc(rfbEncodingHextile);
        addEnc(rfbEncodingZlib);
        addEnc(rfbEncodingZRLE);
        addEnc(rfbEncodingZYWRLE);
        addEnc(rfbEncodingUltra);
        addEnc(rfbEncodingUltraZip);
        addEnc(rfbEncodingCoRRE);
        addEnc(rfbEncodingRRE);
        addEnc(rfbEncodingRaw);
    }

    /* 3. Compression & quality levels */
    if (client->appData.compressLevel >= 0 && client->appData.compressLevel <= 9) {
        addEnc(rfbEncodingCompressLevel0 + client->appData.compressLevel);
    } else {
        addEnc(rfbEncodingCompressLevel1);
    }
    if (client->appData.enableJPEG) {
        int q = client->appData.qualityLevel;
        if (q < 0 || q > 9) q = 5;
        addEnc(rfbEncodingQualityLevel0 + q);
    }

    /* 4. Pseudo-encodings matching libvncclient's SetFormatAndEncodings */
    if (client->appData.useRemoteCursor) {
        addEnc(rfbEncodingXCursor);
        addEnc(rfbEncodingRichCursor);
        addEnc(rfbEncodingPointerPos);
    }
    addEnc(rfbEncodingKeyboardLedState);
    if (client->canHandleNewFBSize) {
        addEnc(rfbEncodingNewFBSize);
    }
    addEnc(rfbEncodingExtDesktopSize);
    addEnc(rfbEncodingLastRect);
    addEnc(rfbEncodingSupportedMessages);
    addEnc(rfbEncodingSupportedEncodings);
    addEnc(rfbEncodingServerIdentity);
    addEnc(rfbEncodingXvp);
    addEnc(rfbEncodingQemuExtendedKeyEvent);
    addEnc(RFB_ENCODING_CONTINUOUS_UPDATES);
    addEnc(RFB_ENCODING_FENCE);
    if (client->GotXCutTextUTF8) {
        addEnc(rfbEncodingExtendedClipboard);
    }
    if (audioMode == 1) {
        addEnc(RFB_ENCODING_OPEN_OPUS_MUTE_HOST);
    } else if (audioMode == 2) {
        addEnc(RFB_ENCODING_OPEN_OPUS);
    }
    if (wantPrivacy) {
        if (ex->privacyWidth > 0) {
            addEnc((int32_t) (0x81010000u | (uint32_t) ex->privacyWidth));
        }
        if (ex->privacyHeight > 0) {
            addEnc((int32_t) (0x81020000u | (uint32_t) ex->privacyHeight));
        }
        if (ex->privacyScalePct >= 50 && ex->privacyScalePct <= 300) {
            addEnc((int32_t) (0x81030000u | (uint32_t) ex->privacyScalePct));
        }
        addEnc(RFB_ENCODING_WAYVNC_PRIVACY);
    }
    bool wantTouch = (ex && ex->enableTouch);
    if (wantTouch) {
        addEnc(RFB_ENCODING_OPEN_TOUCH);
    }
    bool wantAutoIme = (ex && ex->enableAutoIme);
    if (wantAutoIme) {
        addEnc(RFB_ENCODING_OPEN_AUTO_IME);
    }

    size_t msgLen = sz_rfbSetEncodingsMsg + (size_t) n * 4;
    se->nEncodings = rfbClientSwap16IfLE(n);

    log_info("OpenVideo: Sending SetEncodings (%s, audioMode=%d, privacy=%d [%ux%u@%u%%], touch=%d, autoIme=%d, continuousUpdates=1, %u encodings)",
             useRaw ? "Raw" : (wantAv1 ? "Open AV1 (51) -> Open H.264 (50)" : "Open H.264 (50)"),
             audioMode, wantPrivacy ? 1 : 0,
             (unsigned) (ex ? ex->privacyWidth : 0),
             (unsigned) (ex ? ex->privacyHeight : 0),
             (unsigned) (ex ? ex->privacyScalePct : 100),
             wantTouch ? 1 : 0, wantAutoIme ? 1 : 0, n);
    return avncWriteToServer(client, buf.bytes, (unsigned int) msgLen);
}

static rfbBool handleOpenAudioMessage(rfbClient *client, rfbServerToClientMsg *message) {
    if (!client || !message) {
        return FALSE;
    }

    if (message->type == RFB_MSG_CONTINUOUS_UPDATES) {
        auto ex = getClientExtension(client);
        if (ex) {
            ex->continuousUpdatesSupported = true;
            ex->continuousUpdatesEnabled = false;
            if (!ex->updatesPaused && client->width > 0 && client->height > 0) {
                if (sendEnableContinuousUpdates(client, true)) {
                    log_info("ContinuousUpdates: Enabled pipelined streaming (%dx%d)",
                             client->width, client->height);
                }
            } else {
                client->pauseFramebufferUpdates = ex->updatesPaused ? TRUE : FALSE;
            }
        }
        return TRUE;
    }

    if (message->type == RFB_MSG_FENCE) {
        uint8_t hdr[8];
        if (!ReadFromRFBServer(client, (char *) hdr, sizeof(hdr))) {
            return FALSE;
        }
        uint32_t flags = ((uint32_t) hdr[3] << 24) |
                         ((uint32_t) hdr[4] << 16) |
                         ((uint32_t) hdr[5] << 8) |
                         (uint32_t) hdr[6];
        uint8_t len = hdr[7];
        if (len > RFB_FENCE_MAX_PAYLOAD) {
            log_error("Fence: Rejecting oversized payload (%u bytes)", (unsigned) len);
            return FALSE;
        }
        uint8_t payload[RFB_FENCE_MAX_PAYLOAD];
        if (len > 0 && !ReadFromRFBServer(client, (char *) payload, len)) {
            return FALSE;
        }
        if (flags & RFB_FENCE_REQUEST) {
            uint32_t respFlags = flags & 0x00000007u;
            uint8_t resp[9 + RFB_FENCE_MAX_PAYLOAD];
            resp[0] = RFB_MSG_FENCE;
            resp[1] = 0;
            resp[2] = 0;
            resp[3] = 0;
            resp[4] = (uint8_t) ((respFlags >> 24) & 0xFF);
            resp[5] = (uint8_t) ((respFlags >> 16) & 0xFF);
            resp[6] = (uint8_t) ((respFlags >> 8) & 0xFF);
            resp[7] = (uint8_t) (respFlags & 0xFF);
            resp[8] = len;
            if (len > 0) {
                memcpy(resp + 9, payload, len);
            }
            if (!avncWriteToServer(client, resp, 9u + (unsigned int) len)) {
                return FALSE;
            }
        }
        return TRUE;
    }

    if (message->type != RFB_SERVER_MSG_OPEN_OPUS) {
        return FALSE;
    }

    uint8_t hdr[3];
    if (!ReadFromRFBServer(client, (char *) hdr, 3)) {
        return FALSE;
    }

    uint8_t flags = hdr[0];
    uint16_t payloadLen = ((uint16_t) hdr[1] << 8) | (uint16_t) hdr[2];
    if (payloadLen > OPEN_OPUS_MAX_PACKET_BYTES) {
        log_error("OpenAudio: Rejecting oversized Opus packet (%u bytes)", payloadLen);
        return FALSE;
    }

    if (payloadLen == 0) {
        if (flags == 0x03) {
            auto ex = getClientExtension(client);
            if (ex) {
                ex->touchNegotiated = true;
                log_info("OpenTouch: Server confirmed native 10-point multi-touch support");
            }
        } else if (flags == 0x04) {
            avncOnImeFocusChanged(client, true);
        } else if (flags == 0x05) {
            avncOnImeFocusChanged(client, false);
        } else if (flags == 0x06) {
            auto ex = getClientExtension(client);
            if (ex) {
                ex->hostControlNegotiated = true;
                log_info("HostControl: Server confirmed remote lock support");
            }
        }
        return TRUE;
    }

    uint8_t opusBuf[OPEN_OPUS_MAX_PACKET_BYTES];
    if (!ReadFromRFBServer(client, (char *) opusBuf, payloadLen)) {
        return FALSE;
    }

    if (flags == 0x01) {
        audioHandleOpusPacket(client, opusBuf, payloadLen);
    }
    return TRUE;
}

static int openH264Encodings[] = { RFB_ENCODING_OPEN_AV1, RFB_ENCODING_OPEN_H264, 0 };

static rfbClientProtocolExtension openH264ProtocolExtension = {
    openH264Encodings,
    handleOpenH264Encoding,
    handleOpenAudioMessage,
    nullptr,
    nullptr,
    nullptr
};

static void registerOpenH264Extension() {
    static bool registered = false;
    if (!registered) {
        rfbClientRegisterExtension(&openH264ProtocolExtension);
        registered = true;
        log_info("OpenH264: Registered RFB encoding %d extension", RFB_ENCODING_OPEN_H264);
    }
}

#endif // AVNC_H264EXTENSION_H
