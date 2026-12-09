/*
 * Copyright (c) 2025  Gaurav Ujjwal.
 *
 * SPDX-License-Identifier:  GPL-3.0-or-later
 *
 * See COPYING.txt for more details.
 */

package com.gaurav.avnc.ui.vnc.input

import android.graphics.PointF
import android.view.MotionEvent
import com.gaurav.avnc.session.Messenger
import com.gaurav.avnc.ui.vnc.VncActivity
import com.gaurav.avnc.viewmodel.VncViewModel
import com.gaurav.avnc.vnc.PointerButton
import com.gaurav.avnc.vnc.XKeySym

/**
 * We allow users to customize the actions for different events.
 * This class reads those preferences and invokes proper handlers.
 *
 * Input handling overview:
 *
 *-     +----------------+     +--------------------+     +--------------+
 *-     |  Touch events  |     |     Key events     |     | Virtual keys |
 *-     +----------------+     +--------------------+     +--------------+
 *-             |                        |                        |
 *-             v                        v                        |
 *-     +----------------+     +--------------------+             |
 *-     | [TouchHandler] |     |    [KeyHandler]    |<------------+
 *-     +----------------+     +--------------------+
 *-             |                        |
 *-             |                        v
 *-             |              +--------------------+
 *-             +------------->+    [Dispatcher]    +
 *-                            +--------------------+
 *-                                      |
 *-                                      |
 *-                 +--------------------+---------------------+
 *-                 |                    |                     |
 *-                 v                    v                     v
 *-         +---------------+    +----------------+    +---------------+
 *-         |  [Messenger]  |    | [VncViewModel] |    | [VncActivity] |
 *-         +---------------+    +----------------+    +---------------+
 *-
 *-
 *
 * 1. First we identify which gesture/key was input by the user.
 * 2. Then we select an action based on user preferences. This is done here in [Dispatcher].
 * 3. Then that action is executed. Some actions change local app state (e.g. zoom in/out),
 *    while others send events to remote server (e.g. mouse click).
 */
class Dispatcher(private val activity: VncActivity) {

    private val viewModel = activity.viewModel
    private val gesturePref = viewModel.pref.input.gesture
    val accelerator = PointerAcceleration(viewModel)


    /**************************************************************************
     * Action configuration
     **************************************************************************/
    private val directMode = DirectPointerMode(viewModel)
    private val relativeMode = RelativePointerMode(viewModel, accelerator)
    private var config = Config()

    private inner class Config {
        val gestureStyle = viewModel.activeGestureStyle.value ?: gesturePref.style
        val defaultMode = if (gestureStyle == "touchscreen" || gestureStyle == "native_touch") directMode else relativeMode

        val tap1Action = selectPointAction(gesturePref.tap1)
        val tap2Action = selectPointAction(gesturePref.tap2)
        val tap3Action = selectPointAction(gesturePref.tap3)
        val doubleTapAction = selectPointAction(gesturePref.doubleTap)
        val longPressAction = selectPointAction(gesturePref.longPress)

        val swipe1Pref = if (gestureStyle == "touchpad") "move-pointer" else gesturePref.swipe1
        val swipe1Action = selectSwipeAction(swipe1Pref)
        val swipe2Action = selectSwipeAction(gesturePref.swipe2)
        val swipe3Action = selectSwipeAction(gesturePref.swipe3)
        val doubleTapSwipeAction = selectSwipeAction(gesturePref.doubleTapSwipe)
        val longPressSwipeAction = selectSwipeAction(gesturePref.longPressSwipe)
        val flingAction = selectFlingAction()

        val mouseBackAction = selectPointAction(viewModel.pref.input.mouseBack)

        private fun selectPointAction(actionName: String): (PointF) -> Unit {
            return when (actionName) {
                "left-press" -> { p -> defaultMode.doButtonDown(PointerButton.Left, p) }
                "left-click" -> { p -> defaultMode.doClick(PointerButton.Left, p) }
                "double-click" -> { p -> defaultMode.doDoubleClick(PointerButton.Left, p) }
                "middle-click" -> { p -> defaultMode.doClick(PointerButton.Middle, p) }
                "right-click" -> { p -> defaultMode.doClick(PointerButton.Right, p) }
                "remote-back-press" -> { _ -> doRemoteBackPress() }
                "open-keyboard" -> { _ -> doOpenKeyboard() }
                else -> { _ -> } //Nothing
            }
        }

        /**
         * Returns a lambda which accepts four arguments:
         *
         * sp: Start point of the gesture
         * cp: Current point of the gesture
         * dx: Change along x-axis since last event
         * dy: Change along y-axis since last event
         */
        private fun selectSwipeAction(actionName: String): (PointF, PointF, Float, Float) -> Unit {
            return when (actionName) {
                "pan" -> { _, _, dx, dy -> doPan(dx, dy) }
                "move-pointer" -> { _, cp, dx, dy -> defaultMode.doMovePointer(cp, dx, dy) }
                "remote-scroll" -> { sp, _, dx, dy -> defaultMode.doRemoteScroll(sp, dx, dy) }
                "remote-drag" -> { _, cp, dx, dy -> defaultMode.doRemoteDrag(PointerButton.Left, cp, dx, dy) }
                "remote-drag-middle" -> { _, cp, dx, dy -> defaultMode.doRemoteDrag(PointerButton.Middle, cp, dx, dy) }
                else -> { _, _, _, _ -> } //Nothing
            }
        }

        /**
         * Fling is only used for smooth-scrolling the frame.
         * So it only makes sense when 1-finger-swipe is set to "pan".
         */
        private fun selectFlingAction(): (Float, Float) -> Unit {
            return if (swipe1Pref == "pan") { vx, vy -> startFrameFling(vx, vy) }
            else { _, _ -> }
        }
    }

    init {
        viewModel.activeGestureStyle.observe(activity) { config = Config() }
    }

    /**************************************************************************
     * Event receivers
     **************************************************************************/

    fun onGestureStart() {
        config.defaultMode.onGestureStart()
        stopFrameFling()
    }

    fun onGestureStop(p: PointF) {
        config.defaultMode.onGestureStop(p)
        viewModel.frameState.onGestureStop()
    }

    fun onTap1(p: PointF) = config.tap1Action(p)
    fun onTap2(p: PointF) = config.tap2Action(p)
    fun onTap3(p: PointF) = config.tap3Action(p)
    fun onDoubleTap(p: PointF) = config.doubleTapAction(p)
    fun onLongPress(p: PointF) = config.longPressAction(p)

    fun onSwipe1(sp: PointF, cp: PointF, dx: Float, dy: Float) = config.swipe1Action(sp, cp, dx, dy)
    fun onSwipe2(sp: PointF, cp: PointF, dx: Float, dy: Float) = config.swipe2Action(sp, cp, dx, dy)
    fun onSwipe3(sp: PointF, cp: PointF, dx: Float, dy: Float) = config.swipe3Action(sp, cp, dx, dy)
    fun onDoubleTapSwipe(sp: PointF, cp: PointF, dx: Float, dy: Float) = config.doubleTapSwipeAction(sp, cp, dx, dy)
    fun onLongPressSwipe(sp: PointF, cp: PointF, dx: Float, dy: Float) = config.longPressSwipeAction(sp, cp, dx, dy)

    fun onScale(scaleFactor: Float, fx: Float, fy: Float) = doScale(scaleFactor, fx, fy)
    fun onFling(vx: Float, vy: Float) = config.flingAction(vx, vy)

    fun onMouseButtonDown(button: PointerButton, p: PointF) = directMode.doButtonDown(button, p)
    fun onMouseButtonUp(button: PointerButton, p: PointF) = directMode.doButtonUp(button, p)
    fun onMouseMove(p: PointF) = directMode.doMovePointer(p, 0f, 0f)
    fun onMouseScroll(p: PointF, hs: Float, vs: Float) = directMode.doRemoteScrollFromMouse(p, hs, vs)
    fun onMouseBack(p: PointF) = config.mouseBackAction(p)

    fun onCapturedMouseButtonDown(button: PointerButton) = relativeMode.doButtonDown(button, PointF())
    fun onCapturedMouseButtonUp(button: PointerButton) = relativeMode.doButtonUp(button, PointF())
    fun onCapturedMouseMove(dx: Float, dy: Float) = relativeMode.doMovePointer(dx, dy, false)
    fun onCapturedMouseScroll(hs: Float, vs: Float) = relativeMode.doRemoteScrollFromMouse(PointF(), hs, vs)

    fun onStylusTap(p: PointF) = directMode.doClick(PointerButton.Left, p)
    fun onStylusDoubleTap(p: PointF) = directMode.doDoubleClick(PointerButton.Left, p)
    fun onStylusLongPress(p: PointF) = directMode.doClick(PointerButton.Right, p)
    fun onStylusScroll(p: PointF) = directMode.doButtonDown(PointerButton.Left, p)

    fun onXKey(keySym: Int, xtCode: Int, isDown: Boolean): Boolean {
        return viewModel.messenger?.sendKey(keySym, xtCode, isDown) ?: false
    }

    /**************************************************************************
     * Native multi-touch passthrough (RFB msg 181 -> host uinput touchscreen)
     **************************************************************************/
    private val touchSlots = IntArray(10) { -1 }

    fun isNativeTouchActive(): Boolean {
        return config.gestureStyle == "native_touch" &&
               viewModel.client?.isNativeTouchSupported() == true
    }

    private fun allocateTouchSlot(pointerId: Int): Int {
        for (i in touchSlots.indices) {
            if (touchSlots[i] == pointerId) return i
        }
        for (i in touchSlots.indices) {
            if (touchSlots[i] == -1) {
                touchSlots[i] = pointerId
                return i
            }
        }
        return -1
    }

    private fun findTouchSlot(pointerId: Int): Int {
        for (i in touchSlots.indices) {
            if (touchSlots[i] == pointerId) return i
        }
        return -1
    }

    private fun releaseTouchSlot(slot: Int) {
        if (slot in touchSlots.indices) touchSlots[slot] = -1
    }

    private fun toNormalizedFb(x: Float, y: Float): Pair<Int, Int>? {
        val fs = viewModel.frameState
        if (fs.fbWidth < 1f || fs.fbHeight < 1f) return null
        val fb = fs.toFbUnchecked(PointF(x, y))
        val nx = ((fb.x / fs.fbWidth).coerceIn(0f, 1f) * 65535f).toInt().coerceIn(0, 65535)
        val ny = ((fb.y / fs.fbHeight).coerceIn(0f, 1f) * 65535f).toInt().coerceIn(0, 65535)
        return nx to ny
    }

    private fun appendTouchRec(buf: ByteArray, offset: Int, action: Int, slot: Int, x: Int, y: Int) {
        buf[offset] = 181.toByte()
        buf[offset + 1] = action.toByte()
        buf[offset + 2] = slot.toByte()
        buf[offset + 3] = 0
        buf[offset + 4] = ((x ushr 8) and 0xFF).toByte()
        buf[offset + 5] = (x and 0xFF).toByte()
        buf[offset + 6] = ((y ushr 8) and 0xFF).toByte()
        buf[offset + 7] = (y and 0xFF).toByte()
    }

    fun onNativeTouchEvent(event: MotionEvent): Boolean {
        val messenger = viewModel.messenger ?: return false
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN,
            MotionEvent.ACTION_POINTER_DOWN -> {
                val idx = event.actionIndex
                val pid = event.getPointerId(idx)
                val slot = allocateTouchSlot(pid)
                if (slot < 0) return true
                val (nx, ny) = toNormalizedFb(event.getX(idx), event.getY(idx)) ?: return true
                val pkt = ByteArray(16)
                appendTouchRec(pkt, 0, 0 /* DOWN */, slot, nx, ny)
                appendTouchRec(pkt, 8, 4 /* FRAME */, 0, 0, 0)
                messenger.sendTouchBatch(pkt)
            }

            MotionEvent.ACTION_MOVE -> {
                val count = event.pointerCount
                val pkt = ByteArray((count + 1) * 8)
                var off = 0
                for (i in 0 until count) {
                    val pid = event.getPointerId(i)
                    var slot = findTouchSlot(pid)
                    val action = if (slot < 0) {
                        slot = allocateTouchSlot(pid)
                        0 /* DOWN */
                    } else {
                        1 /* MOVE */
                    }
                    if (slot < 0) continue
                    val (nx, ny) = toNormalizedFb(event.getX(i), event.getY(i)) ?: continue
                    appendTouchRec(pkt, off, action, slot, nx, ny)
                    off += 8
                }
                if (off > 0) {
                    appendTouchRec(pkt, off, 4 /* FRAME */, 0, 0, 0)
                    off += 8
                    messenger.sendTouchBatch(if (off == pkt.size) pkt else pkt.copyOf(off))
                }
            }

            MotionEvent.ACTION_POINTER_UP,
            MotionEvent.ACTION_UP -> {
                val idx = event.actionIndex
                val pid = event.getPointerId(idx)
                val slot = findTouchSlot(pid)
                if (slot >= 0) {
                    releaseTouchSlot(slot)
                    val pkt = ByteArray(16)
                    appendTouchRec(pkt, 0, 2 /* UP */, slot, 0, 0)
                    appendTouchRec(pkt, 8, 4 /* FRAME */, 0, 0, 0)
                    messenger.sendTouchBatch(pkt)
                }
                if (event.actionMasked == MotionEvent.ACTION_UP) {
                    touchSlots.fill(-1)
                }
            }

            MotionEvent.ACTION_CANCEL -> {
                touchSlots.fill(-1)
                val pkt = ByteArray(8)
                appendTouchRec(pkt, 0, 3 /* CANCEL */, 0, 0, 0)
                messenger.sendTouchBatch(pkt)
            }
        }
        return true
    }

    /**************************************************************************
     * Available actions
     **************************************************************************/

    private fun doOpenKeyboard() = activity.showKeyboard()
    private fun doScale(scaleFactor: Float, fx: Float, fy: Float) = viewModel.updateZoom(scaleFactor, fx, fy)
    private fun doPan(dx: Float, dy: Float) = viewModel.panFrame(dx, dy)
    private fun startFrameFling(vx: Float, vy: Float) = viewModel.frameScroller.fling(vx, vy)
    private fun stopFrameFling() = viewModel.frameScroller.stop()

    private fun doRemoteBackPress() {
        // RFB doesn't support pressing Back mouse button
        // So we press the Back key on keyboard
        onXKey(XKeySym.XF86XK_Back, 0, true)
        onXKey(XKeySym.XF86XK_Back, 0, false)
    }
}