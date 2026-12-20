package com.utun.chat.ui.screens

import android.app.ActivityManager
import android.content.pm.ActivityInfo
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
import androidx.activity.compose.BackHandler
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.tween
import androidx.compose.foundation.*
import androidx.compose.foundation.gestures.*
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.selection.selectableGroup
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.*
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.clipToBounds
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.nativeCanvas
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.layout.boundsInRoot
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalLayoutDirection
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.viewinterop.AndroidView
import com.utun.chat.ChatApplication
import com.utun.chat.R
import com.utun.chat.data.*
import com.utun.chat.ui.theme.ChatColors
import kotlinx.coroutines.*
import kotlin.math.*

private val railWidth = 64.dp
private val speedThumbRadius = 10.dp
private val trackBottom = 20.dp
private val trackHeight = 48.dp
private val trackLabelTop = 3.dp
private val speedTouchHeight = 56.dp
private enum class PlayerMenu { SETTINGS, SPEED }

@androidx.annotation.RequiresApi(33)
@Composable
internal fun FilePlayerScreen(path: String, onClose: () -> Unit, onOpened: (String) -> Unit, fallback: (Long, Boolean) -> Unit,
                              config: ConfigProvider = ChatApplication.instance.configProvider,
                              attach: (android.media.AudioTrack) -> AutoCloseable = { MediaAudioController.attachOutput(it) }) {
    val context = LocalContext.current
    val activity = context.findActivity()
    val completed by rememberUpdatedState(onClose)
    var player by remember(path) { mutableStateOf<FilePlayback?>(null) }
    var info by remember(path) { mutableStateOf<VideoInfo?>(null) }
    var menu by remember(path) { mutableStateOf<PlayerMenu?>(null) }
    var layout by remember(path) { mutableStateOf(ConfigProvider.FileLayout()) }
    var visible by remember(path) { mutableStateOf(true) }
    var interaction by remember { mutableIntStateOf(0) }
    val zoom = remember(path) { VideoZoomState() }
    val scope = rememberCoroutineScope()
    BackHandler { if (menu != null) menu = null else onClose() }
    ViewerFullscreenWindow("video")
    VideoRefreshRate()
    DisposableEffect(path, activity) {
        val orientation = activity?.requestedOrientation
        val window = activity?.window
        val cutout = window?.attributes?.layoutInDisplayCutoutMode
        if (window != null) window.attributes = window.attributes.apply { layoutInDisplayCutoutMode = LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS }
        onDispose {
            player?.close()
            if (cutout != null) window.attributes = window.attributes.apply { layoutInDisplayCutoutMode = cutout }
            if (orientation != null) activity.requestedOrientation = orientation
        }
    }
    LaunchedEffect(path) {
        try {
            val video = withContext(Dispatchers.IO) { VideoFileMetadata().use { it.read(path) } }
            val (limit, scale, savedLayout) = config.filePlayerSettings()
            layout = savedLayout
            info = video
            activity?.requestedOrientation = if (video.aspect > 1) ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
                else if (video.aspect < 1) ActivityInfo.SCREEN_ORIENTATION_SENSOR_PORTRAIT else ActivityInfo.SCREEN_ORIENTATION_FULL_SENSOR
            val engine = FilePlayback(path, video, context.getSystemService(ActivityManager::class.java), { completed() }, fallback, attach)
            player = engine
            engine.open(limit, scale)
        } catch (e: CancellationException) { throw e }
        catch (e: Exception) {
            LogManager.addLog("WARN", "video", "File initialization, using system player: $e")
            fallback(0, true)
        }
    }
    val engine = player
    val video = info
    if (engine == null || video == null) {
        Box(Modifier.fillMaxSize().background(Color.Black), Alignment.Center) { CircularProgressIndicator() }
        return
    }
    val s by engine.state.collectAsState()
    LaunchedEffect(s.ready) { if (s.ready) onOpened(path) }
    LaunchedEffect(s.playing, s.slow, s.dragging, menu, interaction, visible) {
        if (!s.playing) visible = true
        else if (visible && !s.slow && !s.dragging && menu == null) { delay(3000); visible = false }
    }
    BoxWithConstraints(Modifier.fillMaxSize().background(Color.Black)) {
        val wide = maxWidth > maxHeight
        val screenWidth = constraints.maxWidth
        var top by remember(constraints) { mutableIntStateOf(0) }
        var bottom by remember(constraints) { mutableIntStateOf(0) }
        val fitted = layout.fit && s.ready
        var frame by remember(constraints) { mutableStateOf(Rect.Zero) }
        val hiddenPanels = remember(engine) { mutableSetOf<Any>() }
        val hideOver = PanelOverlay(if (visible || fitted) Rect.Zero else frame, hiddenPanels)
        // Если видео уже ограничено вырезом, его отступ повторно не учитываем.
        val controls = WindowInsets.displayCutout.union(WindowInsets.navigationBars)
        val overVideo = if (layout.useCutout) controls else controls.exclude(WindowInsets.displayCutout)
        val direction = LocalLayoutDirection.current
        val insets = overVideo.asPaddingValues()
        val rail = railWidth + insets.calculateEndPadding(direction)
        val cutout = WindowInsets.displayCutout.asPaddingValues()
        val start = if (layout.useCutout) 0.dp else cutout.calculateStartPadding(direction)
        val end = if (layout.useCutout) 0.dp else cutout.calculateEndPadding(direction)
        val upper = if (layout.useCutout) 0.dp else cutout.calculateTopPadding()
        val lower = if (layout.useCutout) 0.dp else cutout.calculateBottomPadding()
        val aspect = video.aspect
        val reserveTop = if (wide) 0.dp else with(LocalDensity.current) { (top.toDp() - upper).coerceAtLeast(0.dp) }
        val reserveBottom = with(LocalDensity.current) {
            if (wide) bottom.toDp() + insets.calculateBottomPadding() else (bottom.toDp() - lower).coerceAtLeast(0.dp)
        }
        val side = if (wide) rail else 0.dp
        val bounds = if (fitted) Modifier.padding(start, upper + reserveTop, end + side, lower + reserveBottom)
            else Modifier.padding(start, upper, end, lower)
        BoxWithConstraints(Modifier.fillMaxSize().then(bounds).clipToBounds()) {
            val w = minOf(maxWidth, maxHeight * aspect)
            val h = w / aspect
            val display = Size(constraints.maxWidth.toFloat(), constraints.maxHeight.toFloat())
            val content = with(LocalDensity.current) { Size(w.toPx(), h.toPx()) }
            val gap = with(LocalDensity.current) { 8.dp.toPx() }
            val sidePx = with(LocalDensity.current) { side.toPx() }
            val topPx = with(LocalDensity.current) { reserveTop.toPx() }
            val bottomPx = with(LocalDensity.current) { reserveBottom.toPx() }
            val minimum = if (fitted || !s.ready) 1f else fileMinimumScale(content, display, sidePx, topPx, bottomPx)
            fun videoShift(): Offset {
                if (fitted || !s.ready) return Offset.Zero
                val dx = ((display.width - content.width * zoom.scale) / 2f).coerceAtLeast(0f)
                val dy = ((display.height - content.height * zoom.scale) / 2f).coerceAtLeast(0f)
                val shift = (sidePx - dx).coerceIn(0f, dx)
                // При уменьшении освобождаем место снизу, сохраняя видео внутри экрана.
                val lift = if (wide) {
                    (bottomPx - dy).coerceIn(0f, dy)
                } else {
                    val gapAbove = min(gap, (2f * dy - topPx - bottomPx).coerceAtLeast(0f))
                    min((bottomPx - topPx) / 2f, dy - topPx - gapAbove).coerceAtLeast(0f)
                }
                return Offset(if (direction == LayoutDirection.Ltr) -shift else shift, -lift)
            }
            LaunchedEffect(display, content, minimum) {
                zoom.constrain(content, display, minimum)
                LogManager.addLog("DEBUG", "video", "File zoom viewport=$display video=$content minimum=$minimum scale=${zoom.scale}")
            }
            key(engine) {
                AndroidView(factory = { ctx ->
                    SurfaceView(ctx).apply {
                        holder.addCallback(object : SurfaceHolder.Callback {
                            override fun surfaceCreated(holder: SurfaceHolder) {}
                            override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
                                engine.surface(surfaceControl, width, height)
                            }
                            override fun surfaceDestroyed(holder: SurfaceHolder) { engine.surface(null, 0, 0) }
                        })
                    }
                }, update = { it.keepScreenOn = s.playing || s.dragging },
                    modifier = Modifier.align(Alignment.Center).size(w, h).graphicsLayer {
                        scaleX = zoom.scale
                        scaleY = zoom.scale
                        val position = zoom.offset + videoShift()
                        translationX = position.x
                        translationY = position.y
                    }.onGloballyPositioned { frame = it.boundsInRoot() })
            }
            val currentShift by rememberUpdatedState(::videoShift)
            Box(Modifier.fillMaxSize().pointerInput(engine) {
                detectTapGestures {
                    val reveal = hiddenPanels.isNotEmpty()
                    visible = true
                    interaction++
                    LogManager.addLog("DEBUG", "video", "File tap hiddenPanels=${hiddenPanels.size} toggle=${!reveal}")
                    if (!reveal) engine.toggle()
                }
            }.pointerInput(engine, display, content) {
                detectTransformGestures { center, pan, scale, _ -> zoom.transform(center - currentShift(), pan, scale, content, display) }
            })
        }
        if (!s.ready) CircularProgressIndicator(Modifier.align(Alignment.Center))
        Box(Modifier.fillMaxSize()) {
            val rotate = {
                interaction++
                activity?.requestedOrientation = if (wide) ActivityInfo.SCREEN_ORIENTATION_SENSOR_PORTRAIT
                    else ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
            }
            // Кнопка может остаться вне видео после автоскрытия остальных панелей.
            val toggleSlow = {
                visible = true
                interaction++
                LogManager.addLog("DEBUG", "video", "File controls slow=${!s.slow} wide=$wide visible=true")
                engine.mode(!s.slow)
            }
            if (wide) {
                LandscapeControls(engine, s, hideOver, onClose, rotate, toggleSlow, { bottom = it }) { menu = it }
            } else {
                // Настройка выреза относится только к видео. Кнопки всегда в верхней полосе, по сторонам от камеры.
                val camera = LocalView.current.rootWindowInsets?.displayCutout?.boundingRectTop
                val ltr = direction == LayoutDirection.Ltr
                val left = with(LocalDensity.current) {
                    val buttons = if (ltr) 104.dp else 56.dp
                    if (camera != null && camera.left < buttons.roundToPx()) camera.right.toDp() else 0.dp
                }
                val right = with(LocalDensity.current) {
                    val buttons = if (ltr) 56.dp else 104.dp
                    if (camera != null && screenWidth - camera.right < buttons.roundToPx()) (screenWidth - camera.left).toDp() else 0.dp
                }
                Row(Modifier.fillMaxWidth().onSizeChanged { top = it.height }
                    .slidePanel(hideOver, PanelEdge.TOP)
                    .background(Brush.verticalGradient(listOf(Color.Black.copy(.75f), Color.Transparent)))
                    .windowInsetsPadding(WindowInsets.displayCutout.only(WindowInsetsSides.Horizontal))
                    .absolutePadding(left = left + 8.dp, right = right + 8.dp), verticalAlignment = Alignment.CenterVertically) {
                    IconButton(onClick = { menu = PlayerMenu.SETTINGS }) { Icon(Icons.Default.Settings, stringResource(R.string.settings)) }
                    IconButton(onClick = rotate) { Icon(Icons.Default.ScreenRotation, stringResource(R.string.file_player_rotate)) }
                    Spacer(Modifier.weight(1f))
                    IconButton(onClick = onClose) { Icon(Icons.Default.Close, stringResource(R.string.close)) }
                }
                if (s.ready) Column(Modifier.align(Alignment.BottomCenter).fillMaxWidth().onSizeChanged { bottom = it.height }
                    .windowInsetsPadding(WindowInsets.safeDrawing.only(WindowInsetsSides.Bottom))) {
                    PortraitBlock(hideOver) { Timeline(engine, s, showFrame = true) }
                    if (s.slow) {
                        PortraitBlock(hideOver) { Jog(engine, s) }
                        PortraitBlock(hideOver) { Speed(engine, s) }
                    }
                    PortraitBlock(hideOver) { PlaybackButtons(engine, s, toggleSlow) { menu = PlayerMenu.SPEED } }
                }
            }
        }
        menu?.let { kind ->
            PlayerOptions(kind, s, video, engine, { menu = null }, layout, { value ->
                val saved = config.saveFilePlayerLayout(value)
                scope.launch {
                    try { saved.await(); layout = value }
                    catch (e: CancellationException) { throw e }
                    catch (e: Exception) { LogManager.addLog("ERROR", "video", "Cannot save file player layout: $e") }
                }
            }) { limit, scale ->
                val saved = config.saveFilePlayerSettings(limit, scale)
                scope.launch {
                    try { saved.await(); engine.settings(limit, scale) }
                    catch (e: CancellationException) { throw e }
                    catch (e: Exception) { LogManager.addLog("ERROR", "video", "Cannot save file cache settings: $e") }
                }
            }
        }
    }
}

private fun fileTime(us: Long) = "%02d:%02d.%02d".format(us / 60000000, us / 1000000 % 60, us / 10000 % 100)

// За пределами видео панели остаются видимыми даже после таймера. Тап проверяет фактически скрытые блоки.
private class PanelOverlay(val video: Rect, val hidden: MutableSet<Any>)

private enum class PanelEdge { TOP, BOTTOM, END }

/** Сравниваем с местом панели в раскрытом виде. Перемещение слоя не должно менять решение о скрытии. */
@Composable
private fun Modifier.slidePanel(overlay: PanelOverlay, edge: PanelEdge): Modifier {
    var area by remember { mutableStateOf(Rect.Zero) }
    val hide = overlay.video.overlaps(area)
    if (hide) DisposableEffect(Unit) {
        val token = Any()
        overlay.hidden.add(token)
        onDispose { overlay.hidden.remove(token) }
    }
    val hidden by animateFloatAsState(if (hide) 1f else 0f, tween(220), label = "Player panel")
    val safe = WindowInsets.displayCutout.union(WindowInsets.navigationBars).asPaddingValues()
    val direction = LocalLayoutDirection.current
    val side = safe.calculateEndPadding(direction)
    val below = safe.calculateBottomPadding()
    return onGloballyPositioned { area = it.boundsInRoot() }.graphicsLayer {
        when (edge) {
            PanelEdge.TOP -> translationY = -size.height * hidden
            PanelEdge.BOTTOM -> translationY = (size.height + below.toPx()) * hidden
            PanelEdge.END -> translationX = (size.width + side.toPx()) * hidden * if (direction == LayoutDirection.Ltr) 1f else -1f
        }
    }
}

/** Верхний блок заезжает за соседний, не перекрывая доступные кнопки ниже. */
@Composable
private fun PortraitBlock(hideOver: PanelOverlay, content: @Composable ColumnScope.() -> Unit) {
    Box(Modifier.fillMaxWidth().clipToBounds()) {
        Column(Modifier.fillMaxWidth().slidePanel(hideOver, PanelEdge.BOTTOM)
            .background(Color(0xC4060F19)).padding(horizontal = 16.dp, vertical = 2.dp), content = content)
    }
}

@androidx.annotation.RequiresApi(33)
@Composable
private fun LandscapeControls(engine: FilePlayback, s: FilePlaybackState, hideOver: PanelOverlay, close: () -> Unit,
                              rotate: () -> Unit, toggleSlow: () -> Unit, measured: (Int) -> Unit, menu: (PlayerMenu) -> Unit) {
    val shade = Brush.verticalGradient(listOf(Color.Transparent, Color(0xCC060F19), Color(0xEB060F19)))
    Row(Modifier.fillMaxSize().displayCutoutPadding().navigationBarsPadding(), verticalAlignment = Alignment.CenterVertically) {
        Box(Modifier.weight(1f).fillMaxHeight(), contentAlignment = Alignment.BottomCenter) {
            if (s.ready) Row(Modifier.fillMaxWidth().onSizeChanged { measured(it.height) }, verticalAlignment = Alignment.Bottom) {
                if (s.slow) {
                    Column(Modifier.weight(.35f).slidePanel(hideOver, PanelEdge.BOTTOM).background(shade)
                        .padding(start = 16.dp, end = 10.dp, top = 10.dp, bottom = 4.dp), horizontalAlignment = Alignment.CenterHorizontally) {
                        Text(stringResource(R.string.file_player_frame, s.shown + 1), color = ChatColors.Accent, fontSize = 12.sp)
                        Jog(engine, s)
                    }
                    Column(Modifier.weight(.30f).slidePanel(hideOver, PanelEdge.BOTTOM).background(shade).padding(10.dp, 4.dp)) {
                        Speed(engine, s, compact = true)
                    }
                }
                Box(Modifier.weight(.35f).slidePanel(hideOver, PanelEdge.BOTTOM).background(shade)
                    .padding(start = 10.dp, end = 12.dp, top = 10.dp, bottom = 4.dp)) {
                    Timeline(engine, s, showFrame = !s.slow)
                }
            }
        }
        Column(Modifier.width(railWidth).heightIn(max = 432.dp).fillMaxHeight()
            .slidePanel(hideOver, PanelEdge.END)
            .background(Brush.horizontalGradient(listOf(Color.Transparent, Color(0xCC060F19)))),
            horizontalAlignment = Alignment.CenterHorizontally) {
            val button = Modifier.weight(1f).fillMaxWidth()
            IconButton(onClick = close, modifier = button) { Icon(Icons.Default.Close, stringResource(R.string.close)) }
            IconButton(onClick = rotate, modifier = button) { Icon(Icons.Default.ScreenRotation, stringResource(R.string.file_player_rotate)) }
            IconButton(onClick = { menu(PlayerMenu.SETTINGS) }, modifier = button) { Icon(Icons.Default.Settings, stringResource(R.string.settings)) }
            if (s.ready) {
                TextButton(onClick = { menu(PlayerMenu.SPEED) }, modifier = button, contentPadding = PaddingValues(0.dp)) {
                    Text("${s.rate}×")
                }
                TextButton(onClick = toggleSlow, modifier = button, contentPadding = PaddingValues(0.dp)) {
                    Text("SloMo", Modifier.background(if (s.slow) ChatColors.Accent else ChatColors.Raised, CircleShape)
                        .padding(horizontal = 6.dp, vertical = 4.dp), color = if (s.slow) ChatColors.Background else ChatColors.Text, fontSize = 13.sp)
                }
                IconButton(onClick = { engine.step(-1) }, modifier = button) {
                    Icon(Icons.Default.SkipPrevious, stringResource(R.string.file_player_prev))
                }
                IconButton(onClick = engine::toggle, modifier = button) {
                    Icon(if (s.playing) Icons.Default.Pause else Icons.Default.PlayArrow,
                        stringResource(if (s.playing) R.string.pause else R.string.play),
                        Modifier.background(Color.White, CircleShape).padding(7.dp), tint = Color.Black)
                }
                IconButton(onClick = { engine.step(1) }, modifier = button) {
                    Icon(Icons.Default.SkipNext, stringResource(R.string.file_player_next))
                }
            }
        }
    }
}

@androidx.annotation.RequiresApi(33)
@Composable
private fun Timeline(engine: FilePlayback, s: FilePlaybackState, showFrame: Boolean) {
    Box(Modifier.fillMaxWidth()) {
        Row(Modifier.fillMaxWidth().padding(top = trackLabelTop), horizontalArrangement = Arrangement.SpaceBetween) {
            Text(fileTime(s.position), fontSize = 13.sp, lineHeight = 16.sp)
            if (showFrame) Text(stringResource(R.string.file_player_frame, s.shown + 1), color = ChatColors.Accent, fontSize = 13.sp, lineHeight = 16.sp)
            Text(fileTime(s.duration), fontSize = 13.sp, lineHeight = 16.sp)
        }
        TimelineTrack(engine, s)
    }
}

@androidx.annotation.RequiresApi(33)
@Composable
private fun TimelineTrack(engine: FilePlayback, s: FilePlaybackState) {
    Canvas(Modifier.fillMaxWidth().height(trackHeight).pointerInput(engine, s.duration) {
        awaitEachGesture {
            val first = awaitFirstDown()
            first.consume()
            fun time(x: Float) = (x / size.width * s.duration).toLong().coerceIn(0, s.duration)
            var cursor = time(first.position.x)
            engine.seek(cursor, true)
            try { drag(first.id) {
                it.consume()
                cursor = time(it.position.x)
                engine.seek(cursor, true)
            } } finally { engine.seek(cursor, false) }
        }
    }) {
        fun x(us: Long) = Offset(size.width * us / s.duration, size.height - trackBottom.toPx())
        drawLine(Color.White.copy(.35f), x(0), x(s.duration), 4.dp.toPx())
        drawLine(ChatColors.Accent, x(0), x(s.position), 4.dp.toPx())
        drawLine(Color(0xAAACE0FF), x(s.firstUs), x(s.lastUs), 8.dp.toPx())
        drawCircle(Color.White, 7.dp.toPx(), x(s.position))
    }
}

@androidx.annotation.RequiresApi(33)
@Composable
private fun Jog(engine: FilePlayback, s: FilePlaybackState) {
    val text = remember { android.graphics.Paint(android.graphics.Paint.ANTI_ALIAS_FLAG).apply {
        color = android.graphics.Color.WHITE
        textAlign = android.graphics.Paint.Align.CENTER
    } }
    Canvas(Modifier.fillMaxWidth().height(48.dp).pointerInput(engine) {
        awaitEachGesture {
            val down = awaitFirstDown()
            down.consume()
            engine.beginJog()
            var ended = false
            try { ended = drag(down.id) {
                engine.jog((it.previousPosition.x - it.position.x) / 12.dp.toPx())
                it.consume()
            } } finally { engine.endJog(!ended) }
        }
    }) {
        val pitch = 12.dp.toPx()
        val n = (center.x / pitch).toInt()
        text.textSize = 11.sp.toPx()
        for (i in -n..n) {
            val frame = s.frame + i + 1
            if (frame !in 1..s.frameCount) continue
            val x = center.x + (i - s.phase) * pitch
            val major = frame % 5 == 0
            drawLine(Color.White.copy(.65f), Offset(x, size.height - (if (major) 23 else 14).dp.toPx()),
                Offset(x, size.height - 4.dp.toPx()), 1.dp.toPx())
            if (major) drawContext.canvas.nativeCanvas.drawText(frame.toString(), x, 15.dp.toPx(), text)
        }
        drawLine(ChatColors.Accent, Offset(center.x, 18.dp.toPx()), Offset(center.x, size.height), 3.dp.toPx())
    }
}

@androidx.annotation.RequiresApi(33)
@Composable
private fun PlaybackButtons(engine: FilePlayback, s: FilePlaybackState, toggleSlow: () -> Unit, speed: () -> Unit) {
    Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceEvenly, verticalAlignment = Alignment.CenterVertically) {
        FilledTonalButton(onClick = toggleSlow, contentPadding = PaddingValues(horizontal = 10.dp),
            colors = ButtonDefaults.filledTonalButtonColors(containerColor = if (s.slow) ChatColors.Accent else ChatColors.Raised,
                contentColor = if (s.slow) ChatColors.Background else ChatColors.Text)) { Text("SloMo") }
        IconButton(onClick = { engine.step(-1) }) { Icon(Icons.Default.SkipPrevious, stringResource(R.string.file_player_prev)) }
        IconButton(onClick = engine::toggle, modifier = Modifier.background(Color.White, CircleShape)) {
            Icon(if (s.playing) Icons.Default.Pause else Icons.Default.PlayArrow,
                stringResource(if (s.playing) R.string.pause else R.string.play), tint = Color.Black)
        }
        IconButton(onClick = { engine.step(1) }) { Icon(Icons.Default.SkipNext, stringResource(R.string.file_player_next)) }
        TextButton(onClick = speed, contentPadding = PaddingValues(horizontal = 4.dp)) { Text("${s.rate}×") }
    }
}

@Composable
private fun soundName(n: Int) = when (n) {
    0 -> stringResource(R.string.file_player_repeat)
    1 -> "DJ Scratch"
    else -> "PaulStretch"
}

@androidx.annotation.RequiresApi(33)
@Composable
private fun SpeedMarks(engine: FilePlayback, rate: Float, compact: Boolean) {
    BoxWithConstraints(Modifier.fillMaxWidth()) {
        val spread = maxWidth / 14 - speedThumbRadius
        Row(Modifier.fillMaxWidth()) {
            for (n in -3..3) {
                Box(Modifier.weight(1f).heightIn(min = if (compact) 16.dp else 22.dp).clickable { engine.rate(n.toFloat()) },
                    contentAlignment = Alignment.Center) {
                    Text(n.toString(), Modifier.offset(x = spread * n / 3), fontSize = if (compact) 13.sp else 11.sp,
                        lineHeight = if (compact) 16.sp else 14.sp, color = if (rate == n.toFloat()) ChatColors.Accent else Color.White)
                }
            }
        }
    }
}

@androidx.annotation.RequiresApi(33)
@Composable
private fun SpeedSlider(engine: FilePlayback, rate: Float, range: ClosedFloatingPointRange<Float>, compact: Boolean = false) {
    val rtl = LocalLayoutDirection.current == LayoutDirection.Rtl
    fun change(value: Float) = engine.rate((value * 20).roundToInt() / 20f)
    Box(Modifier.fillMaxWidth().height(speedTouchHeight), contentAlignment = Alignment.Center) {
        // Общие отступы с Timeline. Зона жестов остаётся выше видимой линии.
        val shift = if (compact) speedTouchHeight / 2 - trackBottom else 0.dp
        Slider(rate, onValueChange = ::change, valueRange = range, modifier = Modifier.offset(y = shift))
        if (compact) Box(Modifier.align(Alignment.TopCenter).padding(top = speedTouchHeight - trackHeight + trackLabelTop)) {
            SpeedMarks(engine, rate, compact = true)
        }
        // Внешние поля Material Slider пропускают тапы к видео. Перехватываем всю полосу,
        // оставляя стандартному Slider отрисовку, клавиатуру и доступность.
        Box(Modifier.matchParentSize().pointerInput(engine, range, rtl, compact) {
            val radius = speedThumbRadius.toPx()
            fun adjust(x: Float, snap: Boolean = false) {
                val position = if (rtl) size.width - x else x
                val fraction = ((position - radius) / (size.width - 2 * radius).coerceAtLeast(1f)).coerceIn(0f, 1f)
                val speed = range.start + (range.endInclusive - range.start) * fraction
                change(if (snap) speed.roundToInt().toFloat() else speed)
            }
            awaitEachGesture {
                val down = awaitFirstDown()
                down.consume()
                val mark = compact && down.position.y < size.height - (trackBottom + speedThumbRadius).toPx()
                if (!mark) adjust(down.position.x)
                var moved = false
                val ended = drag(down.id) {
                    it.consume()
                    if (!mark || moved || (it.position - down.position).getDistance() > viewConfiguration.touchSlop) {
                        moved = true
                        adjust(it.position.x)
                    }
                }
                if (ended && mark && !moved) adjust(down.position.x, snap = true)
            }
        })
    }
}

@androidx.annotation.RequiresApi(33)
@Composable
private fun Speed(engine: FilePlayback, s: FilePlaybackState, compact: Boolean = false) {
    Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
        // Порядок прежнего меню. Выделение следует подтверждённому режиму движка.
        Box(Modifier.weight(1f).padding(end = 4.dp)) {
            Row(Modifier.width(120.dp).clip(CircleShape).background(ChatColors.Raised.copy(alpha = 0.30f)).selectableGroup()) {
                for (mode in 2 downTo 0) {
                    val selected = s.sound == mode
                    val icon = when (mode) {
                        2 -> Icons.Default.GraphicEq
                        1 -> Icons.Default.Album
                        else -> Icons.Default.Repeat
                    }
                    Box(Modifier.weight(1f).height(if (compact) 32.dp else 36.dp)
                        .selectable(selected, role = Role.RadioButton) { engine.sound(mode) }, contentAlignment = Alignment.Center) {
                        Icon(icon, soundName(mode), Modifier.padding(3.dp).fillMaxSize()
                            .background(if (selected) ChatColors.Accent else Color.Transparent, CircleShape)
                            .padding(if (compact) 4.dp else 5.dp),
                            tint = if (selected) ChatColors.Background else ChatColors.Text)
                    }
                }
            }
        }
        Text("%.2f×".format(if (s.playing || s.dragging) s.actual else 0f), color = ChatColors.Accent,
            modifier = Modifier.widthIn(min = if (compact) 54.dp else 64.dp), textAlign = TextAlign.End,
            maxLines = 1, fontSize = if (compact) 13.sp else 15.sp)
    }
    if (!compact) SpeedMarks(engine, s.rate, compact = false)
    SpeedSlider(engine, s.rate, -3f..3f, compact)
}

@androidx.annotation.RequiresApi(33)
@Composable
private fun PlayerOptions(menu: PlayerMenu, s: FilePlaybackState, video: VideoInfo, engine: FilePlayback,
                          close: () -> Unit, layout: ConfigProvider.FileLayout,
                          setLayout: (ConfigProvider.FileLayout) -> Unit, save: (Int, Int) -> Unit) {
    androidx.compose.ui.window.Dialog(onDismissRequest = close) {
        Surface(shape = MaterialTheme.shapes.extraLarge) {
            Column(Modifier.verticalScroll(rememberScrollState()).padding(16.dp)) {
                Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
                    Text(stringResource(when (menu) {
                        PlayerMenu.SETTINGS -> R.string.file_player_settings
                        PlayerMenu.SPEED -> R.string.file_player_speed
                    }), Modifier.weight(1f), style = MaterialTheme.typography.titleLarge)
                    IconButton(onClick = close) { Icon(Icons.Default.Close, stringResource(R.string.close)) }
                }
                when (menu) {
                    PlayerMenu.SPEED -> {
                        val range = if (s.slow) -3f..3f else .25f..3f
                        Text("${s.rate}×")
                        SpeedSlider(engine, s.rate, range)
                    }
                    PlayerMenu.SETTINGS -> {
                        LayoutSwitch(R.string.file_player_fit, layout.fit) { setLayout(layout.copy(fit = it)) }
                        LayoutSwitch(R.string.file_player_cutout, layout.useCutout) { setLayout(layout.copy(useCutout = it)) }
                        HorizontalDivider(Modifier.padding(vertical = 8.dp))
                        Text(stringResource(R.string.file_player_cache), style = MaterialTheme.typography.titleMedium)
                        Text(stringResource(R.string.file_player_limit))
                        for (row in listOf(0,32,64,128,256,512).chunked(3)) Row(Modifier.fillMaxWidth()) {
                            for (v in row) TextButton(onClick = { save(v, s.percent) }, modifier = Modifier.weight(1f)
                                .background(if (s.limit == v) ChatColors.Raised else Color.Transparent, CircleShape)) {
                                Text(if (v == 0) stringResource(R.string.file_player_auto) else "$v")
                            }
                        }
                        Text(stringResource(R.string.file_player_resolution))
                        Row(Modifier.fillMaxWidth()) {
                            for (v in listOf(100,75,50,25)) TextButton(onClick = { save(s.limit, v) }, contentPadding = PaddingValues(2.dp),
                                modifier = Modifier.weight(if (v == 100) 1.8f else 1f)
                                    .background(if (s.percent == v) ChatColors.Raised else Color.Transparent, CircleShape)) {
                                Text(if (v == 100) stringResource(R.string.file_player_original) else "$v%", fontSize = 12.sp)
                            }
                        }
                        val w = video.displayWidth
                        val h = video.displayHeight
                        Text("${w}×$h → ${w*s.percent/100}×${h*s.percent/100}")
                        Text(stringResource(R.string.file_player_capacity, s.capacity, s.seconds, s.jpegCount))
                        Text(stringResource(R.string.file_player_held, s.held / 1048576f, s.effective))
                    }
                }
            }
        }
    }
}

@Composable
private fun LayoutSwitch(label: Int, checked: Boolean, change: (Boolean) -> Unit) {
    Row(Modifier.fillMaxWidth().heightIn(min = 48.dp).clickable { change(!checked) }, verticalAlignment = Alignment.CenterVertically) {
        Text(stringResource(label), Modifier.weight(1f).padding(end = 8.dp))
        Switch(checked = checked, onCheckedChange = null)
    }
}
