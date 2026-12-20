package com.utun.chat.ui.components

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import com.utun.chat.R
import com.utun.chat.data.OwnJournalReview

@Composable
fun OwnJournalReviewDialog(review: OwnJournalReview, decide: (Boolean) -> Unit) {
    AlertDialog(
        onDismissRequest = {},
        title = { Text(stringResource(if (review.conflict) R.string.own_conflict_title else R.string.own_review_title)) },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                if (review.conflict) Text(stringResource(R.string.own_conflict_intro, review.name, review.first))
                else Text(stringResource(R.string.own_review_intro, review.name))
                LazyColumn(Modifier.heightIn(max = 260.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    items(review.actions, key = { it.seq }) { row ->
                        val label = when (row.kind) {
                            "message" -> R.string.own_review_message
                            "attachment" -> R.string.own_review_attachment
                            "edit" -> R.string.own_review_edit
                            "delete" -> R.string.own_review_delete
                            "poll" -> R.string.own_review_poll
                            "vote" -> R.string.own_review_vote
                            "remove_vote" -> R.string.own_review_remove_vote
                            "reaction" -> R.string.own_review_reaction
                            "remove_reaction" -> R.string.own_review_remove_reaction
                            "invitation" -> R.string.own_review_invitation
                            else -> R.string.own_review_unknown
                        }
                        Column {
                            Text("#${row.seq}  ${stringResource(label)}", style = MaterialTheme.typography.labelLarge)
                            if (row.preview.isNotEmpty()) Text(row.preview)
                            if (row.kind == "delete" || "reaction" in row.kind || "vote" in row.kind)
                                Text(row.target.take(16), style = MaterialTheme.typography.labelSmall)
                        }
                    }
                }
                if (review.failed) Text(stringResource(R.string.own_review_error), color = MaterialTheme.colorScheme.error)
            }
        },
        confirmButton = {
            TextButton(onClick = { decide(true) }, enabled = !review.waiting) {
                Text(stringResource(if (review.conflict) R.string.own_conflict_keep else R.string.own_review_confirm))
            }
        },
        dismissButton = {
            TextButton(onClick = { decide(false) }, enabled = !review.waiting) { Text(stringResource(R.string.own_review_block)) }
        },
    )
}
