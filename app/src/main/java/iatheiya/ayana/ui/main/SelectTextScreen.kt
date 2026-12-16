package iatheiya.ayana.ui.main

import androidx.activity.compose.BackHandler
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import iatheiya.ayana.R
import iatheiya.ayana.ui.common.AyanaScaffold
import iatheiya.ayana.ui.common.AyanaScrollHeader
import iatheiya.ayana.ui.theme.Ui
import iatheiya.ayana.ui.theme.codeStyle

/**
 * Dedicated full-screen text selection surface (long-press to select),
 * mirroring the familiar chat-app pattern. Selection is bounded to the
 * given text by design.
 */
@Composable
fun SelectTextScreen(
    text: String,
    onClose: () -> Unit,
    modifier: Modifier = Modifier,
) {
    // Back, as a gesture too, leaves this screen; nothing under it took it, so it closed the app.
    BackHandler(onBack = onClose)
    AyanaScaffold(onBack = onClose, modifier = modifier) {
        AyanaScrollHeader(stringResource(R.string.select_text))
        SelectionContainer(
            Modifier
                .weight(1f)
                .fillMaxWidth(),
        ) {
            Text(
                text = text,
                style = codeStyle().copy(color = MaterialTheme.colorScheme.onBackground),
                // Lines wrap at the screen's edge, as in the chat; only a line break starts a new
                // line by itself.
                modifier = Modifier
                    .verticalScroll(rememberScrollState())
                    .padding(Ui.screenPadding),
            )
        }
    }
}
