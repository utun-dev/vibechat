package com.utun.chat.ui.screens

import androidx.annotation.StringRes
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.ui.platform.LocalClipboardManager
import androidx.compose.ui.res.stringResource
import com.utun.chat.R
import com.utun.chat.data.LogManager

/** Чтение буфера заполняет поле; запрос выполняется по кнопке. onOpen возвращает ID ошибки ввода либо null при передаче запроса. */
@Composable
fun OpenLinkDialog(
    onOpen: (String) -> Int?,
    onDismiss: () -> Unit,
    @StringRes title: Int = R.string.open_link,
    @StringRes action: Int = title,
    @StringRes fieldLabel: Int = R.string.link_url
) {
    val clipboard = LocalClipboardManager.current
    var text by rememberSaveable { mutableStateOf("") }
    var error by remember { mutableStateOf<Int?>(null) }
    LaunchedEffect(Unit) {
        try { if (text.isEmpty()) text = clipboard.getText()?.text?.trim().orEmpty() }
        catch (e: Exception) {
            error = R.string.invite_paste_failed
            LogManager.addLog("ERROR", "LINK", "Clipboard read failed: ${e.javaClass.simpleName}")
        }
    }
    AlertDialog(onDismissRequest = onDismiss, title = { Text(stringResource(title)) },
        text = { OutlinedTextField(value = text, onValueChange = { text = it; error = null },
            label = { Text(stringResource(fieldLabel)) }, placeholder = { Text("utun://…") }, singleLine = true,
            isError = error != null, supportingText = { error?.let { Text(stringResource(it)) } }) },
        confirmButton = { TextButton(enabled = text.isNotBlank(), onClick = { error = onOpen(text.trim()) }) {
            Text(stringResource(action))
        } }, dismissButton = { TextButton(onClick = onDismiss) { Text(stringResource(R.string.close)) } })
}
