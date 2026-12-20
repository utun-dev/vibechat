package com.utun.chat.data

import android.os.Bundle
import android.view.WindowManager
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.runtime.*
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp
import com.utun.chat.ui.screens.AudioPathPanel
import com.utun.chat.ui.screens.VoiceControls

/** Изолированный debug APK. Не запускает ядро и не затрагивает настройки установленного клиента. */
class AudioPathProbe : ComponentActivity() {
    override fun onCreate(state: Bundle?) {
        super.onCreate(state)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        val test = intent.getIntExtra("probes", 0).coerceIn(0, 3600)
        val path = AudioPath(periods = intent.getIntExtra("periods", 0).coerceIn(0, 4),
            input = AudioPath.Mic.entries[intent.getIntExtra("input", 0).coerceIn(0, 3)],
            output = if (intent.getBooleanExtra("track", false)) AudioPath.Speaker.TRACK else AudioPath.Speaker.AUTO,
            inputCapacity = AudioPath.capacitySetting(intent.getIntExtra("capacity", 0)),
            exclusive = !intent.getBooleanExtra("shared", false),
            fixedRate = intent.getBooleanExtra("fixed", false))
        setContent {
            MaterialTheme {
                Surface {
                    Column(Modifier.fillMaxSize().systemBarsPadding().verticalScroll(rememberScrollState()).padding(16.dp)) {
                        var voice by remember { mutableStateOf(VoiceSettings()) }
                        var noise by remember { mutableStateOf(NoiseSuppressionSettings()) }
                        val controls = VoiceControls(voice, noise, false, {
                            voice = it
                            NativeLib.voiceSetCompressorConfig(it.maxGainDb, it.lookbackMs, it.lookaheadMs, it.riseRate.toFloat(),
                                it.targetLevelDb.toFloat(), it.gainOnlyOnSpeech, it.vadMaxGainDb)
                        }, { noise = it })
                        AudioPathPanel(path, test > 0, controls) { value, saved -> AudioPath.current = value; saved(true) }
                    }
                }
            }
            LaunchedEffect(Unit) {
                if (test > 0) try {
                    AcousticCheck.measure(this@AudioPathProbe, path, test) {
                        if (it.samples.size == test) LogManager.addLog("INFO", "Acoustic",
                            "DONE valid=${it.valid.size}/$test mean=${it.valid.average()} p95=${it.p95} breaks=${it.breaks}")
                    }
                } catch (e: Exception) { LogManager.addLog("ERROR", "Acoustic", "Test failed: $e") }
            }
        }
    }
}
