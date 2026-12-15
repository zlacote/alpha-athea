package iatheiya.ayana.ui.common

import androidx.compose.foundation.border
import androidx.compose.foundation.layout.Column
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.unit.dp
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import iatheiya.ayana.R
import iatheiya.ayana.ui.theme.Ui

/**
 * One AlertDialog skeleton for the whole app: shape, surface color and
 * the cancel button live here; dialogs only supply their title, content,
 * confirm action and save-label. No more per-dialog AlertDialog boilerplate.
 */
@Composable
fun AyanaDialogContainer(
    title: String,
    onDismiss: () -> Unit,
    modifier: Modifier = Modifier,
    confirm: @Composable () -> Unit,
    content: @Composable ColumnScope.() -> Unit,
    // The dialog's bottom buttons. The default is just a Cancel; a dialog that needs its own
    // row (e.g. a destructive action on the far left) passes an empty lambda and lays the
    // buttons out inside its own [content] instead.
    dismiss: @Composable () -> Unit = {
        TextButton(onClick = onDismiss) {
            Text(stringResource(R.string.dialog_cancel))
        }
    },
) {
    AlertDialog(
        onDismissRequest = onDismiss,
        shape = Ui.dialogShape,
        // Pure black, as the sessions drawer is; a faint rim keeps it apart from a black screen.
        containerColor = Color.Black,
        title = {
            Text(
                text = title,
                style = MaterialTheme.typography.titleMedium,
            )
        },
        // AlertDialog's own `text` slot has no ColumnScope receiver, so the
        // content lambda gets one from a Column instead of being called bare.
        text = {
            KeepImmersive()
            Column { content() }
        },
        confirmButton = confirm,
        dismissButton = dismiss,
        modifier = modifier.border(DIALOG_RIM, Color.White.copy(alpha = DIALOG_RIM_ALPHA), Ui.dialogShape),
    )
}

private val DIALOG_RIM = 1.dp
private const val DIALOG_RIM_ALPHA = 0.12f

/**
 * One text-input dialog: a labeled [OutlinedTextField] backed by local state
 * so callers hand in an initial value and get the result. Covers rename,
 * favorite edit and the key editor's payload field.
 */
@Composable
fun AyanaTextFieldDialog(
    title: String,
    initialValue: String,
    onDismiss: () -> Unit,
    onSave: (String) -> Unit,
    label: String? = null,
    singleLine: Boolean = true,
) {
    var value by remember { mutableStateOf(initialValue) }

    AyanaDialogContainer(
        title = title,
        onDismiss = onDismiss,
        content = {
            OutlinedTextField(
                value = value,
                onValueChange = { value = it },
                label = { if (label != null) Text(label) },
                singleLine = singleLine,
                modifier = Modifier
                    .fillMaxWidth()
                    .verticalScroll(rememberScrollState()),
            )
        },
        confirm = {
            TextButton(onClick = { onSave(value) }) {
                Text(stringResource(R.string.dialog_save))
            }
        },
    )
}

/**
 * One confirm dialog for destructive/one-shot actions; [confirmTinted]
 * renders the confirm button in the error color (deletes).
 */
@Composable
fun AyanaConfirmDialog(
    title: String,
    text: String,
    onConfirm: () -> Unit,
    onDismiss: () -> Unit,
    confirmLabel: String,
    confirmTinted: Boolean = false,
) {
    AyanaDialogContainer(
        title = title,
        onDismiss = onDismiss,
        content = {
            Text(
                text = text,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        },
        confirm = {
            TextButton(onClick = onConfirm) {
                Text(
                    text = confirmLabel,
                    color = if (confirmTinted) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.primary,
                )
            }
        },
    )
}
