package com.utun.chat.ui.screens

import com.utun.chat.ui.components.MediaAudioDeviceButton

import com.utun.chat.data.StreamViewerWindow
import android.graphics.SurfaceTexture
import android.os.Build
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.TextureView
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.gestures.detectTransformGestures
import androidx.compose.foundation.layout.*
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Settings
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import com.utun.chat.data.StreamStats
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.Warning
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clipToBounds
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalLifecycleOwner
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import com.utun.chat.R
import com.utun.chat.data.LogManager
import com.utun.chat.data.StreamPlayerEngine
import com.utun.chat.data.StreamPreviewTarget
import com.utun.chat.data.StreamPlaybackTelemetry
import kotlinx.coroutines.delay

/** Недоступность заменяет только текущий статус ожидания/показа; завершение и ошибки reader сохраняются. */
internal fun streamViewerDisplayStatus(status: Int, sourceAvailable: Boolean?): Int {
    if (sourceAvailable != false) return status
    return when (status) {
        R.string.stream_connecting, R.string.stream_live, R.string.stream_waiting_key,
        R.string.stream_waiting_decoder -> R.string.stream_waiting_source
        else -> status
    }
}

/** Полноэкранный viewer: видео разворачивается вдоль окна, ориентацию экрана не меняем.
 * sourceAvailable=null — каталог ещё не подтверждён; false меняет подпись и затемняет видео, сохраняя reader и буфер. */
@Composable
internal fun StreamViewerScreen(group: String, source: String, epoch: Long, title: String, name: String,
                                sourceAvailable: Boolean?, onClose: () -> Unit) {
    ViewerFullscreenWindow("stream source=$source epoch=$epoch")
    val owner = LocalLifecycleOwner.current
    var visible by remember(owner) { mutableStateOf(owner.lifecycle.currentState.isAtLeast(Lifecycle.State.STARTED)) }
    var aspect by remember { mutableStateOf(0f) }
    var status by remember { mutableStateOf(R.string.stream_connecting) }
    val displayStatus = streamViewerDisplayStatus(status, sourceAvailable)
    var telemetry by remember { mutableStateOf(StreamPlaybackTelemetry()) }
    var controls by remember { mutableStateOf(true) }
    var fast by remember(group, source, epoch) { mutableStateOf(false) }
    var hideTick by remember { mutableStateOf(0) }
    val zoom = remember { VideoZoomState() }

    DisposableEffect(owner) {
        val observer = LifecycleEventObserver { _, event ->
            if (event == Lifecycle.Event.ON_START) { visible = true; controls = true }
            if (event == Lifecycle.Event.ON_STOP) visible = false
        }
        owner.lifecycle.addObserver(observer)
        onDispose { owner.lifecycle.removeObserver(observer) }
    }
    LaunchedEffect(sourceAvailable) {
        LogManager.addLog("INFO", "stream", "viewer availability group=$group source=$source epoch=$epoch " +
            "available=$sourceAvailable preserveViewer=true")
    }
    LaunchedEffect(displayStatus) {
        controls = true
        LogManager.addLog("INFO", "stream", "viewer display group=$group source=$source epoch=$epoch " +
            "status=$displayStatus dimmed=${displayStatus == R.string.stream_waiting_source}")
        if (status == R.string.stream_ended) {
            LogManager.addLog("INFO", "stream", "viewer ended; closing window group=$group source=$source epoch=$epoch")
            onClose()
        }
    }
    var statistics by remember(group, source, epoch) { mutableStateOf(false) }
    var settings by remember { mutableStateOf(false) }
    var audioMenu by remember { mutableStateOf(false) }
    LaunchedEffect(controls, displayStatus, visible, hideTick, audioMenu, settings) {
        if (controls && displayStatus == R.string.stream_live && visible && !audioMenu && !settings) { delay(3000); controls = false }
    }
    LaunchedEffect(controls) { LogManager.addLog("DEBUG", "stream", "viewer controls source=$source visible=$controls") }
    LaunchedEffect(zoom.scale, zoom.offset) {
        delay(300)
        LogManager.addLog("DEBUG", "stream", "viewer zoom source=$source scale=${zoom.scale} offset=${zoom.offset}")
    }

    BoxWithConstraints(Modifier.fillMaxSize().background(Color.Black).clipToBounds()) {
        val ratio = aspect.takeIf { it > 0f } ?: 16f / 9f
        val fit = fitVideoFrame(maxWidth.value, maxHeight.value, ratio, !fast && aspect > 0f)
        val turn = fit.rotation != 0f
        val width = fit.width.dp; val height = fit.height.dp
        val density = LocalDensity.current
        // Жесты работают в координатах окна, поэтому учитывают размеры после поворота видео.
        val videoSize = with(density) { if (turn) Size(height.toPx(), width.toPx()) else Size(width.toPx(), height.toPx()) }
        val viewport = with(density) { Size(maxWidth.toPx(), maxHeight.toPx()) }
        LaunchedEffect(aspect, turn, videoSize, viewport) {
            LogManager.addLog("INFO", "stream", "viewer fit source=$source aspect=$aspect viewport=$viewport " +
                "video=$videoSize videoRotation=${if (turn) 90 else 0}")
        }
        LaunchedEffect(videoSize, viewport) { zoom.constrain(videoSize, viewport) }
        val slow = status == R.string.stream_decoder_slow
        var stats by remember(group, source, epoch, fast, visible, slow) { mutableStateOf<StreamStats?>(null) }
        if (visible && !slow) VideoRefreshRate()
        if (visible && !slow) {
            val direct = Build.VERSION.SDK_INT >= 33
            val video = Modifier.requiredSize(if (direct && turn) height else width, if (direct && turn) width else height)
                .align(Alignment.Center).graphicsLayer {
                    rotationZ = if (!direct && turn) 90f else 0f
                    scaleX = if (fast) 1f else zoom.scale
                    scaleY = scaleX
                    translationX = if (fast) 0f else zoom.offset.x
                    translationY = if (fast) 0f else zoom.offset.y
                }
            if (direct) StreamSurfacePlayback(group, source, epoch, fast, turn, { aspect = it }, { status = it }, video, { stats = it }) { telemetry = it }
            else StreamViewerPlayback(group, source, epoch, { aspect = it }, { status = it }, video,
                onStats = { stats = it }, onTelemetry = { telemetry = it }, fast = fast)
        }
        Box(Modifier.matchParentSize()
            .background(if (displayStatus == R.string.stream_waiting_source) Color.Black.copy(alpha = 0.6f) else Color.Transparent)
            .pointerInput(displayStatus) {
                detectTapGestures { if (displayStatus == R.string.stream_live) controls = !controls else controls = true }
            }
            .pointerInput(videoSize, viewport, fast) {
                if (fast) return@pointerInput
                detectTransformGestures { centroid, pan, factor, _ ->
                    controls = true; hideTick++
                    zoom.transform(centroid, pan, factor, videoSize, viewport)
                }
            })
        if (statistics && !slow && visible) stats?.let {
            StreamStatsPanel(it, Modifier.align(Alignment.TopStart).windowInsetsPadding(WindowInsets.safeDrawing)
                .padding(top = if (controls) 92.dp else 0.dp, bottom = 36.dp))
        }
        if (slow) Column(Modifier.align(Alignment.Center).padding(16.dp), horizontalAlignment = Alignment.CenterHorizontally) {
            StreamDecoderRetry {
                LogManager.addLog("INFO", "stream", "viewer manual retry source=$source epoch=$epoch fast=$fast")
                status = R.string.stream_connecting
            }
            Text(stringResource(R.string.stream_decoder_help), color = Color.White, style = MaterialTheme.typography.bodyMedium)
        } else StreamPlaybackIndicator(telemetry, Modifier.align(Alignment.BottomStart).fillMaxWidth()
            .windowInsetsPadding(WindowInsets.safeDrawing), showModeSwitch = !fast)
        if (controls) {
            Row(Modifier.fillMaxWidth().align(Alignment.TopCenter).background(Color.Black.copy(alpha = 0.325f))
                .windowInsetsPadding(WindowInsets.safeDrawing).padding(start = 16.dp, end = 4.dp, top = 4.dp, bottom = 4.dp),
                verticalAlignment = Alignment.CenterVertically) {
                Column(Modifier.weight(1f)) {
                    Text(title, color = Color.White, style = MaterialTheme.typography.titleMedium, maxLines = 1, overflow = TextOverflow.Ellipsis)
                    Text(name, color = Color.White, style = MaterialTheme.typography.bodyMedium, maxLines = 1, overflow = TextOverflow.Ellipsis)
                    Text(stringResource(displayStatus), color = Color.White, style = MaterialTheme.typography.bodySmall)
                    if (fast && displayStatus in setOf(R.string.stream_decoder_unsupported, R.string.stream_failed))
                        Text(stringResource(R.string.stream_fast_use_standard), color = Color.White, style = MaterialTheme.typography.bodySmall)
                }
                Box {
                    IconButton(onClick = { settings = true }) {
                        Icon(Icons.Filled.Settings, stringResource(R.string.stream_more_settings), tint = Color.White)
                    }
                    DropdownMenu(expanded = settings, onDismissRequest = { settings = false }) {
                        StreamStatsOption(statistics) { statistics = it; settings = false }
                        if (Build.VERSION.SDK_INT >= 29) DropdownMenuItem(
                            text = { Text(stringResource(if (fast) R.string.stream_standard_mode else R.string.stream_fast_video)) },
                            onClick = {
                                settings = false; status = R.string.stream_connecting; aspect = 0f; audioMenu = false; fast = !fast
                            })
                    }
                }
                if (!fast) MediaAudioDeviceButton(tint = Color.White, onExpandedChange = { audioMenu = it })
                IconButton(onClick = onClose) { Icon(Icons.Filled.Close, stringResource(R.string.stream_close_view), tint = Color.White) }
            }
        }
    }
}

/** Нажатие на саму отметку ошибки запускает только выбранный источник. */
@Composable
internal fun StreamDecoderRetry(onRetry: () -> Unit) {
    Button(onClick = onRetry, colors = ButtonDefaults.buttonColors(containerColor = MaterialTheme.colorScheme.error),
        contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp)) {
        Icon(Icons.Filled.Warning, contentDescription = stringResource(R.string.stream_decoder_slow))
        Spacer(Modifier.width(4.dp))
        Text(stringResource(R.string.retry), maxLines = 1, overflow = TextOverflow.Ellipsis)
    }
}

/** Полноэкранный вывод с общей очередью GPU для обоих режимов. Surface и её lifecycle принадлежат holder. */
@Composable
private fun StreamSurfacePlayback(group: String, source: String, epoch: Long, fast: Boolean, turn: Boolean,
                                  onAspect: (Float) -> Unit, onStatus: (Int) -> Unit,
                                  modifier: Modifier, onStats: (StreamStats?) -> Unit, onTelemetry: (StreamPlaybackTelemetry) -> Unit) {
    val resources = remember(group, source, epoch, fast) { StreamViewerSurface() }
    var engine by remember(resources) { mutableStateOf<StreamPlayerEngine?>(null) }
    val aspect = engine?.aspect?.collectAsState()?.value ?: 0f
    val status = engine?.status?.collectAsState()?.value ?: R.string.stream_connecting
    val telemetry = engine?.telemetry?.collectAsState()?.value ?: StreamPlaybackTelemetry()
    val rotate = androidx.compose.runtime.rememberUpdatedState(turn)
    fun stop() { resources.engine?.stop(); resources.engine = null }
    DisposableEffect(resources) { onDispose { resources.disposed = true; stop() } }
    LaunchedEffect(aspect, status) { onAspect(aspect); onStatus(status) }
    LaunchedEffect(telemetry) { onTelemetry(telemetry) }
    LaunchedEffect(engine) { onStats(engine?.stats) }
    key(resources) { AndroidView(factory = { context ->
        SurfaceView(context).apply {
            keepScreenOn = true
            holder.addCallback(object : SurfaceHolder.Callback {
                override fun surfaceCreated(holder: SurfaceHolder) {
                    if (resources.disposed) return
                    stop()
                    val player = StreamPlayerEngine(group, source, epoch, fastVideo = fast, surfaceOutput = true)
                    if (Build.VERSION.SDK_INT >= 33) {
                        val frame = holder.surfaceFrame
                        player.surfaceGate?.viewer = StreamViewerWindow(surfaceControl, frame.width(), frame.height()).also {
                            it.turn = rotate.value; it.stats = player.stats
                        }
                    }
                    resources.engine = player; engine = player
                    LogManager.addLog("INFO", "video", "viewer Surface created fast=$fast source=$source epoch=$epoch")
                    player.start(holder.surface)
                }
                override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
                    resources.engine?.surfaceGate?.viewer?.resize(width, height)
                }
                override fun surfaceDestroyed(holder: SurfaceHolder) { stop() }
            })
        }
    }, modifier = modifier, update = { resources.engine?.surfaceGate?.viewer?.turn = turn },
        onRelease = { resources.disposed = true; stop() }) }
}

/** Смена размеров окна и скрытие controls сохраняют TextureView, decoder и сетевой reader.
 * Удаление из composition останавливает reader; target передаётся cleanup worker до освобождения decoder/DSP. */
@Composable
internal fun StreamViewerPlayback(group: String, source: String, epoch: Long, onAspect: (Float) -> Unit, onStatus: (Int) -> Unit,
                                 modifier: Modifier, onEngine: ((StreamPlayerEngine) -> Unit)? = null,
                                 onStats: (StreamStats?) -> Unit = {}, onTelemetry: (StreamPlaybackTelemetry) -> Unit = {}, fast: Boolean = false) {
    var engine by remember(group, source, epoch, fast) { mutableStateOf<StreamPlayerEngine?>(null) }
    var startupError by remember(group, source, epoch, fast) { mutableStateOf(false) }
    val aspect = engine?.aspect?.collectAsState()?.value ?: 0f
    val textureRotation = engine?.textureRotation?.collectAsState()?.value ?: 0
    val engineStatus = engine?.status?.collectAsState()?.value ?: R.string.stream_connecting
    val status = if (startupError) R.string.stream_failed else engineStatus
    val telemetry = engine?.telemetry?.collectAsState()?.value ?: StreamPlaybackTelemetry()
    val resources = remember(group, source, epoch, fast) { StreamViewerSurface() }
    fun releaseSurface(texture: SurfaceTexture? = null) {
        val target = resources.target ?: return
        if (texture != null && texture !== target.texture) return
        resources.target = null
        val currentEngine = resources.engine
        resources.engine = null
        LogManager.addLog("INFO", "stream", "viewer surface release source=$source epoch=$epoch texture=${System.identityHashCode(target.texture)}")
        if (currentEngine != null) currentEngine.stop { target.release() } else target.release()
    }
    LaunchedEffect(aspect, status) { onAspect(aspect); onStatus(status) }
    LaunchedEffect(telemetry) { onTelemetry(telemetry) }
    LaunchedEffect(engine) { onStats(engine?.stats) }
    DisposableEffect(resources) { onDispose { resources.disposed = true; releaseSurface() } }
    key(resources) { AndroidView(factory = { context ->
        TextureView(context).apply {
            keepScreenOn = true
            surfaceTextureListener = object : TextureView.SurfaceTextureListener {
                override fun onSurfaceTextureAvailable(texture: SurfaceTexture, width: Int, height: Int) {
                    if (resources.disposed) { StreamPreviewTarget(texture).release(); return }
                    releaseSurface()
                    val player = StreamPlayerEngine(group, source, epoch, fastVideo = fast, embedded = onEngine != null)
                    val target = StreamPreviewTarget(texture)
                    resources.target = target; resources.engine = player
                    LogManager.addLog("INFO", "stream", "viewer surface available source=$source epoch=$epoch " +
                        "texture=${System.identityHashCode(texture)} size=${width}x$height")
                    engine = player
                    try { onEngine?.invoke(player); player.start(target.surface) } catch (e: Exception) {
                        LogManager.addLog("ERROR", "stream", "viewer UI start failed source=$source epoch=$epoch: $e")
                        startupError = true; releaseSurface()
                    }
                }
                override fun onSurfaceTextureSizeChanged(texture: SurfaceTexture, width: Int, height: Int) {
                    LogManager.addLog("DEBUG", "stream", "viewer surface resized source=$source " +
                        "texture=${System.identityHashCode(texture)} size=${width}x$height")
                }
                override fun onSurfaceTextureDestroyed(texture: SurfaceTexture): Boolean {
                    releaseSurface(texture); return false
                }
                override fun onSurfaceTextureUpdated(texture: SurfaceTexture) {
                    resources.engine?.stats?.frame(StreamStats.Output.TEXTURE)
                }
            }
        }
    }, modifier = modifier.graphicsLayer {
        // MediaCodec заполняет TextureView. Компенсируем обмен сторон после поворота вокруг центра.
        rotationZ = textureRotation.toFloat()
        val swap = textureRotation % 180 != 0 && size.width > 0 && size.height > 0
        scaleX = if (swap) size.height / size.width else 1f
        scaleY = if (swap) size.width / size.height else 1f
    }, onRelease = { resources.disposed = true; releaseSurface() }) }
}

/** TextureView передаёт освобождение texture приложению; repeated dispose не закрывает новый decoder. */
private class StreamViewerSurface {
    var disposed = false
    var engine: StreamPlayerEngine? = null
    var target: StreamPreviewTarget? = null
}
