/*
 * Copyright (c) 2026  Gaurav Ujjwal.
 *
 * SPDX-License-Identifier:  GPL-3.0-or-later
 *
 * See COPYING.txt for more details.
 */

package com.gaurav.avnc.session

import android.util.Log
import com.gaurav.avnc.model.ServerProfile
import com.gaurav.avnc.util.broadcastWoLPackets
import com.gaurav.avnc.viewmodel.service.SshClient
import com.gaurav.avnc.vnc.VncClient
import java.util.concurrent.atomic.AtomicInteger
import kotlin.concurrent.thread

/**
 * Controls a remote session.
 *
 * Session is started with a call to [start]. It will kickoff a background thread
 * to handle the entire session. [observer] is notified about events by this thread.
 *
 * It can be stopped by calling [stop]. It will be automatically stopped when
 * remote server closes the connection  or an error occurs.
 */
class RemoteSession(
        private val observer: Observer,
        private val deviceScreenLongShort: Pair<Int, Int> = 1920 to 1080,
        private val defaultGestureStyle: String = "touchscreen"
) {

    interface Observer : VncClient.Observer, SshClient.Observer {
        fun onConnecting()
        fun onConnected(vncClient: VncClient, messenger: Messenger)
        fun onDisconnected()

        fun onConnectionError(error: Throwable)
        fun onWakeOnLanBroadcastError(e: Throwable)
    }


    private val id = sessionCounter.incrementAndGet()
    private val tag = "RemoteSession[$id]"

    private var vncClient: VncClient? = null
    private var sshClient: SshClient? = null
    private var messenger: Messenger? = null
    private var sessionThread: Thread? = null

    @Volatile
    private var stopRequested = false

    /**
     * Starts remote session for given [profile].
     * For now, [start] can be called only once for an instance.
     */
    @Synchronized
    fun start(profile: ServerProfile) {
        check(sessionThread == null) { "Session re-start is not yet supported" }

        log("Requesting session start")
        stopRequested = false
        sessionThread = startSession(profile)
    }

    @Synchronized
    fun stop() {
        if (sessionThread?.isAlive != true)
            return // Already stopped

        log("Requesting session stop")
        stopRequested = true
    }


    /******************************************************************************************/

    private fun startSession(profile: ServerProfile): Thread {
        return thread(name = tag) {
            log("Session started")

            runCatching {
                startConnection(profile)
            }.let {
                handleConnectionEnd(it)
            }

            stopSession()
        }
    }


    private fun startConnection(profile: ServerProfile) {
        log("Preparing clients")
        vncClient = VncClient(observer)
        sshClient = SshClient(observer)
        configureClient(vncClient!!, profile)

        handleWoL(profile)
        connect(profile, vncClient!!, sshClient!!)
    }


    private fun connect(profile: ServerProfile, vncClient: VncClient, sshClient: SshClient) {
        log("Connecting to server")
        observer.onConnecting()

        when (profile.channelType) {
            ServerProfile.CHANNEL_TCP ->
                vncClient.connect(profile.host, profile.port)

            ServerProfile.CHANNEL_SSH_TUNNEL ->
                sshClient.openTunnel(profile).use {
                    vncClient.connect(it.host, it.port)
                }

            else -> throw IllegalStateException("Unknown Channel: ${profile.channelType}")
        }

        messenger = Messenger(vncClient)

        log("Connected to server")
        observer.onConnected(vncClient, messenger!!)

        messageLoop(vncClient)
    }

    private fun messageLoop(vncClient: VncClient) {
        log("Running message loop")
        while (!stopRequested)
            vncClient.processServerMessage()
    }

    private fun stopSession() {
        messenger?.shutdown()
        vncClient?.cleanup()
        sshClient?.close()

        messenger = null
        vncClient = null
        sshClient = null
        log("Session stopped")
    }


    /*********************************************************************************/

    private fun resolvePrivacyGeometry(profile: ServerProfile): Triple<Int, Int, Int> {
        if (!profile.fPrivacyMode)
            return Triple(0, 0, 100)

        val (longSide, shortSide) = deviceScreenLongShort
        val (rawW, rawH) = when (profile.privacyResPreset) {
            ServerProfile.PRIVACY_RES_DEVICE_LANDSCAPE -> longSide to shortSide
            ServerProfile.PRIVACY_RES_DEVICE_PORTRAIT -> shortSide to longSide
            ServerProfile.PRIVACY_RES_1080P_LANDSCAPE -> 1920 to 1080
            ServerProfile.PRIVACY_RES_1080P_PORTRAIT -> 1080 to 1920
            ServerProfile.PRIVACY_RES_1440P_LANDSCAPE -> 2560 to 1440
            ServerProfile.PRIVACY_RES_1440P_PORTRAIT -> 1440 to 2560
            ServerProfile.PRIVACY_RES_HOST_CURRENT -> 0 to 0
            ServerProfile.PRIVACY_RES_CUSTOM -> {
                val cw = profile.privacyCustomWidth
                val ch = profile.privacyCustomHeight
                if (cw in 640..7680 && ch in 480..4320) cw to ch else 1920 to 1080
            }
            else -> longSide to shortSide
        }
        val w = if (rawW > 0) (rawW and 1.inv()) else 0
        val h = if (rawH > 0) (rawH and 1.inv()) else 0
        val scalePct = profile.getPrivacyScalePercent()
        return Triple(w, h, scalePct)
    }

    private fun configureClient(vncClient: VncClient, profile: ServerProfile) {
        val (privW, privH, privScale) = resolvePrivacyGeometry(profile)
        val effectiveGesture = if (profile.gestureStyle == "auto") defaultGestureStyle else profile.gestureStyle
        val enableTouch = (effectiveGesture == "native_touch")
        vncClient.configure(profile.securityType, true  /* Hardcoded to true */,
                            profile.imageQuality, profile.useRawEncoding,
                            profile.audioMode, profile.fPrivacyMode,
                            privW, privH, privScale, enableTouch, profile.fAutoIme)

        if (profile.useRepeater)
            vncClient.setupRepeater(profile.idOnRepeater)

        vncClient.setInputDisabled(profile.viewMode == ServerProfile.VIEW_MODE_NO_INPUT)
        vncClient.setFrameBufferUpdatesPaused(profile.viewMode == ServerProfile.VIEW_MODE_NO_VIDEO)
    }

    private fun handleWoL(profile: ServerProfile) {
        if (!profile.enableWol)
            return

        log("Sending WoL magic packet")
        runCatching { broadcastWoLPackets(profile.wolMAC, profile.wolBroadcastAddress, profile.wolPort) }
                .onFailure {
                    logE("WoL broadcast error: ${it.message}", it)
                    observer.onWakeOnLanBroadcastError(it)
                }
    }

    private fun handleConnectionEnd(result: Result<Unit>) {
        runCatching {
            result.onFailure {
                if (!stopRequested) {
                    logE("Connection error", it)
                    observer.onConnectionError(it)
                }
            }

            log("Disconnected from server")
            observer.onDisconnected()

        }.onFailure {
            log("Error handling connection end: $it")
        }
    }

    private fun log(msg: String) = Log.i(tag, msg)
    private fun logE(msg: String, e: Throwable?) = Log.e(tag, msg, e)

    companion object {
        private val sessionCounter = AtomicInteger(0)
    }
}