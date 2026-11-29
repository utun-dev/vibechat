package com.utun.chat.ui.components

import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import com.utun.chat.AppEventHandler
import com.utun.chat.R
import com.utun.chat.data.LogManager
import com.utun.chat.data.NativeLib
import kotlinx.coroutines.*
import kotlinx.coroutines.flow.first
import org.json.JSONArray
import org.json.JSONObject
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.atomic.AtomicLong

private val policySequence = AtomicLong(0)
// Совпадают с ADMIN_POLICY_CONTENT ядра.
private const val VERIFIED_WRITE = 1 shl 1
private const val EDIT_OWN = 1 shl 2
private const val DELETE_OWN = 1 shl 3

/** Подписка создаётся до enqueue; ID исключает ответ предыдущего окна/запроса. */
private suspend fun policyRequest(group: String, all: Boolean, token: String?, keep: Set<String>, chatFlags: Int = -1): JSONObject = coroutineScope {
    val id = policySequence.incrementAndGet()
    val response = async(start = CoroutineStart.UNDISPATCHED) {
        withTimeout(15000) {
            AppEventHandler.events.first { (type, bytes) ->
                type == 74 && bytes != null && bytes.size >= 42 &&
                    ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN).long == id
            }.second!!
        }
    }
    if (!NativeLib.nativeGroupPolicy(id, group, all, chatFlags, token, JSONArray(keep.toList()).toString())) {
        response.cancel(); throw IllegalStateException("policy enqueue rejected")
    }
    val bytes = response.await()
    JSONObject(bytes.copyOfRange(40, bytes.size).toString(Charsets.UTF_8))
}

/** Ядро строит список тем же алгоритмом, которым применяет допуск. Изменения требуют отдельного Apply. */
@Composable
fun GroupPolicyDialog(channel: String, onDismiss: () -> Unit) {
    val scope = rememberCoroutineScope()
    var snapshot by remember(channel) { mutableStateOf<JSONObject?>(null) }
    var desired by remember(channel) { mutableStateOf(false) }
    var desiredFlags by remember(channel) { mutableIntStateOf(0) }
    var busy by remember(channel) { mutableStateOf(true) }
    var selected by remember(channel) { mutableStateOf(setOf<String>()) }
    var status by remember(channel) { mutableStateOf<Int?>(null) }
    val current = snapshot?.optBoolean("all_members") ?: false
    val currentFlags = snapshot?.optInt("chat_flags") ?: 0
    val canEdit = snapshot?.optBoolean("can_edit") ?: false
    val journal = snapshot?.optBoolean("journal") ?: false
    fun request(all: Boolean, apply: Boolean) {
        busy = true; status = null
        scope.launch {
            try {
                val result = policyRequest(channel, all, if (apply) snapshot?.getString("token") else null,
                    if (apply) selected else emptySet(), if (apply && journal) desiredFlags else -1)
                if (!result.optBoolean("ok")) {
                    status = when (result.optString("error")) {
                        "conflict" -> R.string.group_policy_conflict
                        "sync_pending" -> R.string.group_policy_sync
                        else -> R.string.group_policy_failed
                    }
                    if (result.optString("error") == "conflict") {
                        val refreshed = policyRequest(channel, all, null, emptySet())
                        snapshot = refreshed.takeIf { it.optBoolean("ok") }; selected = emptySet()
                        if (refreshed.optBoolean("ok") && refreshed.optBoolean("journal")) {
                            desired = refreshed.getBoolean("all_members")
                            desiredFlags = refreshed.getInt("chat_flags")
                        }
                    } else snapshot = null
                } else {
                    if (snapshot?.optString("token").isNullOrEmpty() || apply) {
                        desired = result.getBoolean("all_members")
                        desiredFlags = result.optInt("chat_flags")
                    }
                    snapshot = result; selected = emptySet()
                    if (apply) status = R.string.group_policy_saved
                }
            } catch (e: CancellationException) {
                if (e !is TimeoutCancellationException) throw e
                status = R.string.group_policy_timeout; snapshot = null
            } catch (e: Exception) {
                LogManager.addLog("ERROR", "GroupPolicy", "Request failed channel=$channel: $e")
                status = R.string.group_policy_failed; snapshot = null
            } finally { busy = false }
        }
    }
    LaunchedEffect(channel) { request(false, false) }
    val affected = if (journal || desired || desired == current) emptyList() else {
        val array = snapshot?.optJSONArray("affected") ?: JSONArray()
        (0 until array.length()).map { array.getJSONObject(it) }
    }
    AlertDialog(onDismissRequest = onDismiss,
        title = { Text(stringResource(R.string.group_policy_title)) },
        text = {
            Column(modifier = if (journal) Modifier.verticalScroll(rememberScrollState()) else Modifier,
                verticalArrangement = Arrangement.spacedBy(8.dp)) {
                Text(stringResource(R.string.group_policy_invite))
                for (all in listOf(false, true)) Row(verticalAlignment = Alignment.CenterVertically) {
                    RadioButton(selected = desired == all, enabled = canEdit && !busy, onClick = {
                        desired = all
                        if (!journal) request(all, false)
                    })
                    val label = when {
                        !all -> R.string.group_policy_admins
                        journal -> R.string.group_policy_verified
                        else -> R.string.group_policy_all
                    }
                    Text(stringResource(label))
                }
                if (busy) LinearProgressIndicator(Modifier.fillMaxWidth())
                Text(stringResource(if (journal) R.string.group_policy_new_joins else R.string.group_policy_explanation))
                if (journal) {
                    for ((flag, label) in listOf(VERIFIED_WRITE to R.string.group_policy_verified_write,
                        EDIT_OWN to R.string.group_policy_edit_own, DELETE_OWN to R.string.group_policy_delete_own)) {
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            Checkbox(checked = desiredFlags and flag != 0, enabled = canEdit && !busy,
                                onCheckedChange = { desiredFlags = if (it) desiredFlags or flag else desiredFlags and flag.inv() })
                            Text(stringResource(label))
                        }
                    }
                }
                if (snapshot != null && !canEdit) Text(stringResource(R.string.group_policy_owner_only))
                if (affected.isNotEmpty()) {
                    Text(stringResource(R.string.group_policy_affected, affected.size))
                    LazyColumn(Modifier.heightIn(max = 240.dp)) {
                        items(affected, key = { it.getString("node") }) { member ->
                            val node = member.getString("node")
                            Row(verticalAlignment = Alignment.CenterVertically) {
                                Checkbox(checked = node in selected, enabled = !busy && canEdit, onCheckedChange = {
                                    selected = if (it) selected + node else selected - node
                                })
                                Column {
                                    Text(member.optString("name").ifEmpty { node })
                                    Text(node, style = MaterialTheme.typography.bodySmall)
                                    Text(stringResource(R.string.group_policy_inviter, member.getString("inviter")), style = MaterialTheme.typography.bodySmall)
                                }
                            }
                        }
                    }
                }
                status?.let { Text(stringResource(it)) }
                if (!busy && snapshot?.optString("token").isNullOrEmpty())
                    TextButton(onClick = { request(desired, false) }) { Text(stringResource(R.string.group_policy_refresh)) }
            }
        },
        confirmButton = { TextButton(enabled = !busy && canEdit && snapshot?.optString("token")?.length == 64 &&
            (desired != current || (journal && desiredFlags != currentFlags)),
            onClick = { request(desired, true) }) { Text(stringResource(R.string.group_policy_apply)) } },
        dismissButton = { TextButton(onClick = onDismiss) { Text(stringResource(R.string.close)) } })
}
