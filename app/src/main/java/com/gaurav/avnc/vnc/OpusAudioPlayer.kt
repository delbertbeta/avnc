/*
 * Copyright (c) 2026  delbertbeta.
 *
 * SPDX-License-Identifier:  GPL-3.0-or-later
 *
 * Low-latency Opus (48 kHz stereo) audio player for Open Opus RFB extension (msg 180).
 * Uses Android's built-in MediaCodec ("audio/opus") + AudioTrack (zero external deps).
 */

package com.gaurav.avnc.vnc

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTrack
import android.media.MediaCodec
import android.media.MediaFormat
import android.os.Build
import android.util.Log
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

class OpusAudioPlayer {

    companion object {
        private const val TAG = "OpenAudio"
        private const val SAMPLE_RATE = 48000
        private const val CHANNELS = 2
        private const val MAX_QUEUED_PACKETS = 8 /* ~160 ms cap */
        private const val FRAME_DURATION_US = 20_000L
    }

    private val running = AtomicBoolean(false)
    private val queue = ArrayBlockingQueue<ByteArray>(MAX_QUEUED_PACKETS)
    private var workerThread: Thread? = null

    fun start() {
        if (!running.compareAndSet(false, true))
            return

        queue.clear()
        workerThread = Thread(::runLoop, "avnc-opus-audio").apply {
            isDaemon = true
            priority = Thread.MAX_PRIORITY
            start()
        }
    }

    fun submitPacket(packet: ByteArray) {
        if (!running.get() || packet.isEmpty())
            return

        while (!queue.offer(packet)) {
            // Drop oldest packet so playback latency never piles up
            queue.poll()
        }
    }

    fun stop() {
        if (!running.compareAndSet(true, false))
            return

        workerThread?.interrupt()
        runCatching { workerThread?.join(500) }
        workerThread = null
        queue.clear()
    }

    private fun buildOpusHeadCsd0(): ByteBuffer {
        // RFC 7845 OpusHead: 19 bytes (48kHz, stereo, pre-skip=312, gain=0, family=0)
        val buf = ByteBuffer.allocate(19).order(ByteOrder.LITTLE_ENDIAN)
        buf.put('O'.code.toByte())
        buf.put('p'.code.toByte())
        buf.put('u'.code.toByte())
        buf.put('s'.code.toByte())
        buf.put('H'.code.toByte())
        buf.put('e'.code.toByte())
        buf.put('a'.code.toByte())
        buf.put('d'.code.toByte())
        buf.put(1.toByte())             // Version
        buf.put(CHANNELS.toByte())      // Channel count
        buf.putShort(312.toShort())     // Pre-skip (samples at 48kHz)
        buf.putInt(SAMPLE_RATE)         // Input sample rate
        buf.putShort(0.toShort())       // Output gain
        buf.put(0.toByte())             // Channel mapping family 0
        buf.flip()
        return buf
    }

    private fun buildLongCsd(valueNs: Long): ByteBuffer {
        val buf = ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN)
        buf.putLong(valueNs)
        buf.flip()
        return buf
    }

    private fun runLoop() {
        var codec: MediaCodec? = null
        var audioTrack: AudioTrack? = null

        try {
            val format = MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_OPUS, SAMPLE_RATE, CHANNELS).apply {
                setByteBuffer("csd-0", buildOpusHeadCsd0())
                setByteBuffer("csd-1", buildLongCsd(6_500_000L))   // 312 samples pre-skip = 6.5 ms
                setByteBuffer("csd-2", buildLongCsd(80_000_000L))  // 80 ms seek pre-roll
                setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 4096)
            }

            codec = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_AUDIO_OPUS)
            codec.configure(format, null, null, 0)
            codec.start()

            val minBufBytes = AudioTrack.getMinBufferSize(
                    SAMPLE_RATE,
                    AudioFormat.CHANNEL_OUT_STEREO,
                    AudioFormat.ENCODING_PCM_16BIT
            ).coerceAtLeast(3840 * 2)

            val attrs = AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_MEDIA)
                    .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                    .build()

            val audioFmt = AudioFormat.Builder()
                    .setSampleRate(SAMPLE_RATE)
                    .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO)
                    .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                    .build()

            audioTrack = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
                val trackBuilder = AudioTrack.Builder()
                        .setAudioAttributes(attrs)
                        .setAudioFormat(audioFmt)
                        .setBufferSizeInBytes(minBufBytes * 2)
                        .setTransferMode(AudioTrack.MODE_STREAM)

                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                    trackBuilder.setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY)
                }
                trackBuilder.build()
            } else {
                AudioTrack(
                        attrs,
                        audioFmt,
                        minBufBytes * 2,
                        AudioTrack.MODE_STREAM,
                        android.media.AudioManager.AUDIO_SESSION_ID_GENERATE
                )
            }
            audioTrack.play()

            Log.i(TAG, "Started Opus MediaCodec + AudioTrack (48kHz stereo, buf=${minBufBytes * 2}B)")

            val bufInfo = MediaCodec.BufferInfo()
            var ptsUs = 0L
            var pcmScratch = ByteArray(8192)
            var loggedFirst = false

            while (running.get()) {
                val packet = try {
                    queue.poll(50, TimeUnit.MILLISECONDS)
                } catch (_: InterruptedException) {
                    break
                } ?: continue

                val inIdx = codec.dequeueInputBuffer(10_000)
                if (inIdx >= 0) {
                    val inBuf = codec.getInputBuffer(inIdx)
                    if (inBuf != null) {
                        inBuf.clear()
                        val copyLen = packet.size.coerceAtMost(inBuf.capacity())
                        inBuf.put(packet, 0, copyLen)
                        codec.queueInputBuffer(inIdx, 0, copyLen, ptsUs, 0)
                        ptsUs += FRAME_DURATION_US
                    }
                }

                while (running.get()) {
                    val outIdx = codec.dequeueOutputBuffer(bufInfo, 0)
                    if (outIdx >= 0) {
                        val outBuf = codec.getOutputBuffer(outIdx)
                        if (outBuf != null && bufInfo.size > 0) {
                            if (pcmScratch.size < bufInfo.size) {
                                pcmScratch = ByteArray(bufInfo.size)
                            }
                            outBuf.position(bufInfo.offset)
                            outBuf.get(pcmScratch, 0, bufInfo.size)
                            audioTrack.write(pcmScratch, 0, bufInfo.size)
                            if (!loggedFirst) {
                                loggedFirst = true
                                Log.i(TAG, "First Opus audio frame decoded & playing (${bufInfo.size} PCM bytes)")
                            }
                        }
                        codec.releaseOutputBuffer(outIdx, false)
                    } else if (outIdx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                        Log.i(TAG, "Opus decoder output format: ${codec.outputFormat}")
                    } else {
                        break
                    }
                }
            }
        } catch (e: Throwable) {
            Log.e(TAG, "Opus audio playback error: ${e.message}", e)
        } finally {
            runCatching {
                audioTrack?.pause()
                audioTrack?.flush()
                audioTrack?.release()
            }
            runCatching {
                codec?.stop()
                codec?.release()
            }
            Log.i(TAG, "Stopped Opus audio player")
        }
    }
}
