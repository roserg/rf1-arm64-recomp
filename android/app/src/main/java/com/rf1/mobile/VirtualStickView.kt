package com.rf1.mobile

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.view.MotionEvent
import android.view.View
import kotlin.math.hypot

class VirtualStickView(
    context: Context,
    private val onMove: (nx: Float, ny: Float) -> Unit
) : View(context) {

    private var activePointerId = MotionEvent.INVALID_POINTER_ID
    private var normX = 0f
    private var normY = 0f
    private var isActive = false

    private val ringFillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.FILL
    }
    private val ringStrokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 4f
    }
    private val dotPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.FILL
        color = Color.argb(72, 255, 255, 255)
    }
    private val knobFillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.FILL
    }
    private val knobStrokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 3f
        color = Color.argb(192, 255, 255, 255)
    }

    fun reset() {
        activePointerId = MotionEvent.INVALID_POINTER_ID
        isActive = false
        normX = 0f
        normY = 0f
        onMove(0f, 0f)
        invalidate()
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        val cx = width * 0.5f
        val cy = height * 0.5f
        val r = minOf(width, height) * 0.37f

        ringFillPaint.color = if (isActive) Color.argb(115, 16, 20, 28) else Color.argb(76, 16, 20, 28)
        ringStrokePaint.color = if (isActive) Color.argb(217, 255, 106, 61) else Color.argb(115, 255, 255, 255)
        canvas.drawCircle(cx, cy, r, ringFillPaint)
        canvas.drawCircle(cx, cy, r, ringStrokePaint)

        val dotOff = r - 18f
        val dotR = 4.5f
        canvas.drawCircle(cx, cy - dotOff, dotR, dotPaint)
        canvas.drawCircle(cx, cy + dotOff, dotR, dotPaint)
        canvas.drawCircle(cx - dotOff, cy, dotR, dotPaint)
        canvas.drawCircle(cx + dotOff, cy, dotR, dotPaint)

        val kx = cx + normX * r
        val ky = cy + normY * r
        knobFillPaint.color = if (isActive) Color.argb(184, 255, 106, 61) else Color.argb(82, 255, 255, 255)
        canvas.drawCircle(kx, ky, r * 0.40f, knobFillPaint)
        canvas.drawCircle(kx, ky, r * 0.40f, knobStrokePaint)
    }

    override fun onTouchEvent(ev: MotionEvent): Boolean {
        val cx = width * 0.5f
        val cy = height * 0.5f
        val r = (minOf(width, height) * 0.37f).coerceAtLeast(1f)

        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                if (activePointerId == MotionEvent.INVALID_POINTER_ID) {
                    val idx = ev.actionIndex
                    activePointerId = ev.getPointerId(idx)
                    isActive = true
                    updateFrom(ev.getX(idx) - cx, ev.getY(idx) - cy, r)
                    return true
                }
                return false
            }
            MotionEvent.ACTION_MOVE -> {
                if (activePointerId != MotionEvent.INVALID_POINTER_ID) {
                    val idx = ev.findPointerIndex(activePointerId)
                    if (idx >= 0) {
                        updateFrom(ev.getX(idx) - cx, ev.getY(idx) - cy, r)
                    }
                }
                return true
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                val idx = ev.actionIndex
                if (ev.getPointerId(idx) == activePointerId) {
                    reset()
                }
                return true
            }
            MotionEvent.ACTION_CANCEL -> {
                reset()
                return true
            }
        }
        return super.onTouchEvent(ev)
    }

    private fun updateFrom(dxIn: Float, dyIn: Float, r: Float) {
        var dx = dxIn
        var dy = dyIn
        val dist = hypot(dx, dy)
        if (dist > r) {
            dx = (dx / dist) * r
            dy = (dy / dist) * r
        }
        normX = dx / r
        normY = dy / r
        onMove(normX, normY)
        invalidate()
    }
}
