package com.anbridge.producer

import android.app.ActivityOptions
import android.content.Context
import android.content.Intent
import android.graphics.PixelFormat
import android.hardware.HardwareBuffer
import android.hardware.display.DisplayManager
import android.hardware.display.VirtualDisplay
import android.media.ImageReader
import android.os.SystemClock
import android.util.Log
import android.view.InputEvent
import android.view.KeyEvent
import android.view.MotionEvent
import java.lang.reflect.Method

/*
 * anbridge producer — Android (One UI) side, framework half.
 *
 * Creates an off-screen VirtualDisplay backed by an ImageReader that yields
 * LINEAR RGBA_8888 HardwareBuffers, launches target apps onto that display, and
 * hands each frame's HardwareBuffer to Native.sendFrame(). Input events from the
 * HarmonyOS renderer arrive via Native.start(callback) -> inject().
 *
 * Must run privileged (system app or `shell`): createVirtualDisplay without
 * OWN_DISPLAY needs it, setLaunchDisplayId / injectInputEvent are hidden APIs.
 * The anbridge_up.sh script starts this once One UI's framework is up headless.
 */
object Native {
    init { System.loadLibrary("anbridge_producer") }
    external fun start(cb: Any): Int
    external fun stop()
    external fun sendFrame(buffer: HardwareBuffer, bufferId: Long, presentNs: Long): Int
}

class VirtualDisplayService(private val ctx: Context) {
    companion object { const val TAG = "anbridge-p"; const val W = 1080; const val H = 2340; const val DPI = 420 }

    private lateinit var reader: ImageReader
    private var vdisplay: VirtualDisplay? = null
    private var bufId = 0L

    // InputManager.injectInputEvent(event, mode) — hidden; resolve reflectively.
    private val im = ctx.getSystemService("input")
    private val injectMethod: Method = im.javaClass
        .getMethod("injectInputEvent", InputEvent::class.java, Int::class.javaPrimitiveType)

    fun startBridge() {
        // GPU_SAMPLED_IMAGE only (no COMPOSER_OVERLAY) + CPU_READ_NEVER keeps the
        // allocation LINEAR RGBA on QTI gralloc, so the HOS import stays trivial.
        val usage = HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE or HardwareBuffer.USAGE_GPU_COLOR_OUTPUT
        reader = ImageReader.newInstance(W, H, PixelFormat.RGBA_8888, 4, usage)
        reader.setOnImageAvailableListener({ r ->
            val img = r.acquireLatestImage() ?: return@setOnImageAvailableListener
            val hb = img.hardwareBuffer
            if (hb != null) {
                val rc = Native.sendFrame(hb, bufId++, SystemClock.elapsedRealtimeNanos())
                if (rc != 0) Log.w(TAG, "sendFrame rc=$rc")
                hb.close()
            }
            img.close()
        }, null)

        val dm = ctx.getSystemService(DisplayManager::class.java)
        vdisplay = dm.createVirtualDisplay(
            "anbridge", W, H, DPI, reader.surface,
            DisplayManager.VIRTUAL_DISPLAY_FLAG_PUBLIC or
            DisplayManager.VIRTUAL_DISPLAY_FLAG_PRESENTATION or
            DisplayManager.VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY
        )
        Native.start(object {
            // Called from JNI accept-loop thread; marshal to the input injector.
            fun inject(kind: Int, x: Int, y: Int, pid: Int, keyCode: Int, value: Int) =
                this@VirtualDisplayService.inject(kind, x, y, pid, keyCode, value)
        })
        Log.i(TAG, "virtual display id=${vdisplay?.display?.displayId}")
    }

    /** Launch an Android app package onto the virtual display. */
    fun launch(pkg: String) {
        val intent = ctx.packageManager.getLaunchIntentForPackage(pkg) ?: run {
            Log.w(TAG, "no launch intent for $pkg"); return
        }
        intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_MULTIPLE_TASK)
        val opts = ActivityOptions.makeBasic()
        opts.launchDisplayId = vdisplay?.display?.displayId ?: 0   // hidden setter on older APIs
        ctx.startActivity(intent, opts.toBundle())
    }

    private fun inject(kind: Int, x: Int, y: Int, pid: Int, keyCode: Int, value: Int) {
        val now = SystemClock.uptimeMillis()
        val displayId = vdisplay?.display?.displayId ?: return
        val ev: InputEvent = when (kind) {
            4 -> KeyEvent(now, now, if (value != 0) KeyEvent.ACTION_DOWN else KeyEvent.ACTION_UP, keyCode, 0)
            else -> {
                val action = when (kind) { 1 -> MotionEvent.ACTION_DOWN; 3 -> MotionEvent.ACTION_UP; else -> MotionEvent.ACTION_MOVE }
                MotionEvent.obtain(now, now, action, x.toFloat(), y.toFloat(), 0).also {
                    // associate the event with the virtual display (hidden API)
                    try { MotionEvent::class.java.getMethod("setDisplayId", Int::class.javaPrimitiveType).invoke(it, displayId) } catch (_: Throwable) {}
                }
            }
        }
        try { injectMethod.invoke(im, ev, 0 /* INJECT_INPUT_EVENT_MODE_ASYNC */) }
        catch (t: Throwable) { Log.w(TAG, "inject failed: ${t.message}") }
    }

    fun stop() { Native.stop(); vdisplay?.release(); reader.close() }
}
