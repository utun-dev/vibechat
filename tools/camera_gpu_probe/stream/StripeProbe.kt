package com.utun.chat

import android.app.Activity
import android.app.Instrumentation
import android.content.Intent
import android.os.Bundle
import android.os.SystemClock
import android.util.Log
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.ViewGroup
import android.widget.FrameLayout
import com.utun.chat.data.NativeLib
import com.utun.chat.data.StreamCameraModes
import com.utun.chat.data.StreamCaptureConfig
import com.utun.chat.data.StreamCaptureLatency
import com.utun.chat.data.StreamController
import com.utun.chat.data.StreamPlayerEngine
import com.utun.chat.data.StreamVideoCodec
import com.utun.chat.headless.HeadlessService
import com.utun.chat.ui.screens.CameraPreviewView
import java.io.File

/** Отдельный тестовый профиль. Команды через run-as запускают обычные камеру, EGL, сеть и viewer. */
class StripeProbe : Instrumentation() {
    private var player: StreamPlayerEngine? = null
    private var preview: CameraPreviewView? = null
    private lateinit var root: FrameLayout

    override fun onCreate(arguments: Bundle?) { super.onCreate(arguments); start() }

    private fun showPreview() {
        check(preview == null)
        val state = checkNotNull(StreamController.state.value)
        preview = CameraPreviewView(root.context, state.preview).also { root.addView(it, FrameLayout.LayoutParams(-1, -1)) }
    }

    private fun stopMedia() {
        if (StreamController.state.value?.ongoing == true) StreamController.stop()
        player?.stop(); player = null
        preview?.close(); preview = null
        root.removeAllViews()
    }

    private fun execute(args: List<String>): String {
        when (args.first()) {
            "channels" -> return NativeLib.getChannels()
            "join" -> return NativeLib.joinChannel(args[1], NativeLib.nextJoinRequest()).toString()
            "quiet" -> listOf("video", "stream", "etcp", "traffic", "routing", "sys").forEach { NativeLib.setDebugLevel(it, "info") }
            "source" -> {
                val camera = StreamCameraModes.enumerate(root.context).first { it.id == args[2] }
                val latency = StreamCaptureLatency.entries.single { it.stripes == args[3].toInt() }
                val fps = args.getOrNull(6)?.toInt() ?: 30
                val mode = camera.modes.first {
                    it.videoCodec == StreamVideoCodec.H264 && !it.software && it.width == 1280 && it.height == 720 && it.fps == fps && latency.supports(it)
                }
                val config = StreamCaptureConfig(mode, videoBitrate = args.getOrNull(5)?.toInt(), latency = latency,
                    exposure4ms = args[4] == "1", preferRaw = args.getOrNull(7) != "gpu")
                Log.i("StripeProbe", "source camera=${args[2]} fps=$fps latency=$latency stripeInput=${config.stripeInput}")
                runOnMainSync { StreamController.start(args[1], config, true); showPreview() }
            }
            "hide" -> runOnMainSync { preview?.let { root.removeView(it); it.close() }; preview = null }
            "show" -> runOnMainSync { showPreview() }
            "view" -> runOnMainSync {
                check(player == null)
                val receiver = StreamPlayerEngine(args[1], args[2], args[3].toULong(16).toLong())
                val view = SurfaceView(root.context)
                view.holder.addCallback(object : SurfaceHolder.Callback {
                    override fun surfaceCreated(holder: SurfaceHolder) { receiver.start(holder.surface) }
                    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) = Unit
                    override fun surfaceDestroyed(holder: SurfaceHolder) { receiver.stop() }
                })
                player = receiver; root.addView(view, FrameLayout.LayoutParams(-1, -1))
            }
            "stop" -> runOnMainSync { stopMedia() }
            else -> error("Unknown probe command")
        }
        return "ok"
    }

    override fun onStart() {
        val dir = targetContext.filesDir
        val command = File(dir, "test-command")
        val ready = File(dir, "test-ready")
        var result = Activity.RESULT_CANCELED
        val details = Bundle()
        try {
            val activity = startActivitySync(Intent(targetContext, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
            targetContext.startForegroundService(Intent(targetContext, HeadlessService::class.java))
            val deadline = SystemClock.elapsedRealtime() + 20000
            while (!NativeLib.isReady()) { check(SystemClock.elapsedRealtime() < deadline) { "Core startup timed out" }; Thread.sleep(100) }
            NativeLib.setDebugLevel("video", "trace"); NativeLib.setDebugLevel("stream", "debug")
            runOnMainSync {
                root = FrameLayout(activity)
                activity.addContentView(root, ViewGroup.LayoutParams(-1, -1)); root.keepScreenOn = true
            }
            ready.writeText(NativeLib.getMySigningAddress())
            val expires = SystemClock.elapsedRealtime() + 15 * 60_000
            while (SystemClock.elapsedRealtime() < expires) {
                if (!command.exists()) { Thread.sleep(50); continue }
                val args = command.readText().trim().split(" ")
                check(command.delete()) { "Cannot consume probe command" }
                val reply = try { if (args.first() == "quit") "ok" else execute(args) } catch (e: Exception) {
                    Log.e("StripeProbe", "Command ${args.first()} failed", e); "error: $e"
                }
                val out = File(dir, "test-response.tmp")
                out.writeText(reply); check(out.renameTo(File(dir, "test-response"))) { "Cannot publish probe reply" }
                if (args.first() == "quit") break
            }
            result = Activity.RESULT_OK
        } catch (e: Exception) {
            Log.e("StripeProbe", "Probe failed", e); details.putString("failure", e.toString())
        } finally {
            if (::root.isInitialized) runOnMainSync { stopMedia() }
            if (ready.exists() && !ready.delete()) Log.w("StripeProbe", "Cannot remove readiness file")
            finish(result, details)
        }
    }
}
