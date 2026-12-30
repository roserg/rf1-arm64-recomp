package com.rf1.mobile

import android.view.Surface

object RfNative {
    init {
        System.loadLibrary("rf1")
    }

    // Gamepad bitmask constants (matching native/shims/gamepad_ohos.h)
    const val PAD_A = 1 shl 0
    const val PAD_B = 1 shl 1
    const val PAD_X = 1 shl 2
    const val PAD_Y = 1 shl 3
    const val PAD_LS = 1 shl 4
    const val PAD_RS = 1 shl 5
    const val PAD_L = 1 shl 6
    const val PAD_R = 1 shl 7
    const val PAD_ZL = 1 shl 8
    const val PAD_ZR = 1 shl 9
    const val PAD_MENU = 1 shl 10
    const val PAD_BACK = 1 shl 11
    const val PAD_LEFT = 1 shl 12
    const val PAD_UP = 1 shl 13
    const val PAD_RIGHT = 1 shl 14
    const val PAD_DOWN = 1 shl 15

    @JvmStatic external fun start(filesDir: String, gameDir: String, defaultW: Int, defaultH: Int): Int
    @JvmStatic external fun stop()
    @JvmStatic external fun surfaceCreated(surface: Surface, width: Int, height: Int)
    @JvmStatic external fun surfaceChanged(width: Int, height: Int)
    @JvmStatic external fun surfaceDestroyed()
    @JvmStatic external fun setFocus(focused: Boolean)

    @JvmStatic external fun statusText(): String
    @JvmStatic external fun gpuInfo(): String
    @JvmStatic external fun isExited(): Boolean
    @JvmStatic external fun fps(): Double

    @JvmStatic external fun setResolution(width: Int, height: Int)
    @JvmStatic external fun getResolution(): String

    // Returns 0 = unhandled, 1 = handled, 2 = toggle pointer capture
    @JvmStatic external fun keyEvent(androidKeyCode: Int, down: Boolean): Int
    // action: 0=DOWN, 1=UP, 2=MOVE, 3=CANCEL
    @JvmStatic external fun touchPoint(id: Int, x: Float, y: Float, action: Int)
    // act: 1=Press, 2=Release, 3=Move; btn: 1=Left, 2=Right, 3=Middle, 4=Back, 5=Forward
    @JvmStatic external fun mouseEvent(
        act: Int, btn: Int, x: Float, y: Float,
        rdx: Float, rdy: Float, hasRaw: Boolean,
        areaW: Float, areaH: Float
    ): Boolean
    @JvmStatic external fun wheelEvent(v: Float, h: Float)
    @JvmStatic external fun setCursorLocked(lock: Boolean)
    // Bit 0: cursor_locked, Bit 1: in_gameplay, Bit 2: mouse_active
    @JvmStatic external fun pollMouseState(): Int
    @JvmStatic external fun exitMouseMode()
    @JvmStatic external fun setSens(mouseSens: Float, lookSens: Float)
    @JvmStatic external fun mouseDelta(dx: Int, dy: Int, buttonsMask: Int)
    @JvmStatic external fun gyroDelta(dx: Float, dy: Float)
    @JvmStatic external fun virtualPadState(buttons: Int, lx: Float, ly: Float, rx: Float, ry: Float)
    @JvmStatic external fun physicalPadState(buttons: Int, lx: Float, ly: Float, rx: Float, ry: Float)

    @JvmStatic external fun listMods(): String
    @JvmStatic external fun getMod(): String
    @JvmStatic external fun setMod(modName: String)
    @JvmStatic external fun listCustomLevels(): String
    @JvmStatic external fun setLaunchLevel(levelName: String)
    @JvmStatic external fun getLanIp(): String
}
