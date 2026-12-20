package com.utun.chat.ui.screens

import androidx.compose.runtime.*
import androidx.compose.foundation.layout.Box
import androidx.compose.material3.*
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.res.stringResource
import com.utun.chat.R
import com.utun.chat.ChatApplication
import com.utun.chat.data.LogManager
import com.utun.chat.data.StreamPlaybackPolicy
import com.utun.chat.data.StreamPlayerEngine

/** Общая настройка всех плееров, сохраняется независимо от lifecycle экрана. */
@Composable
internal fun StreamPlaybackSwitch(modifier: Modifier = Modifier) {
    val provider = ChatApplication.instance.configProvider
    val policy by provider.streamPlaybackPolicy.collectAsState(initial = StreamPlayerEngine.policy)
    var saving by remember { mutableStateOf(false) }
    var expanded by remember { mutableStateOf(false) }
    fun label(value: StreamPlaybackPolicy) = when (value) {
        StreamPlaybackPolicy.AUTO -> R.string.stream_playback_auto
        StreamPlaybackPolicy.LOW_LATENCY -> R.string.stream_low_latency
        StreamPlaybackPolicy.STABLE -> R.string.stream_playback_stable
    }
    Box(modifier) {
        TextButton(enabled = !saving, onClick = { expanded = true }) {
            Text(stringResource(label(policy)) + " ▾", color = Color.White, style = MaterialTheme.typography.labelSmall)
        }
        DropdownMenu(expanded = expanded, onDismissRequest = { expanded = false }) {
            StreamPlaybackPolicy.entries.forEach { value ->
                DropdownMenuItem(text = { Text(stringResource(label(value))) }, enabled = value != policy, onClick = {
                    expanded = false
                    provider.changes.submit("stream playback mode") {
                        saving = true
                        try { provider.saveStreamPlaybackPolicy(value) }
                        catch (e: kotlinx.coroutines.CancellationException) { throw e }
                        catch (e: Exception) { LogManager.addLog("ERROR", "stream", "Playback preference failed: $e") }
                        finally { saving = false }
                    }
                })
            }
        }
    }
}
