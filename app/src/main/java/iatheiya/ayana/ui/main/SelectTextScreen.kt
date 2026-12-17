package iatheiya.ayana.ui.main

import androidx.activity.compose.BackHandler
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.BasicTextField
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.positionInParent
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.input.TextFieldValue
import iatheiya.ayana.R
import iatheiya.ayana.ui.common.AyanaPageTitle
import iatheiya.ayana.ui.common.AyanaScaffold
import iatheiya.ayana.ui.common.FIELD_EDGE
import iatheiya.ayana.ui.common.TextFollowEffect
import iatheiya.ayana.ui.common.rememberTextFollow
import iatheiya.ayana.ui.common.scrolledFromOutside
import iatheiya.ayana.ui.common.take
import iatheiya.ayana.ui.common.tracksFinger
import iatheiya.ayana.ui.theme.Ui
import iatheiya.ayana.ui.theme.codeStyle

/**
 * A message's text on a page of its own, to select any part of it (a long press starts, as
 * anywhere), across the whole width of the screen. A selection dragged to the top or bottom edge
 * carries on, the page scrolling under it, as in the composer. The title stands as the settings
 * pages have theirs, and scrolls away with the text.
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
        Box(
            Modifier
                .weight(1f)
                .fillMaxWidth(),
        ) {
            val scroll = rememberScrollState()
            val follow = rememberTextFollow(scroll)
            val density = LocalDensity.current
            follow.edge = with(density) { FIELD_EDGE.toPx() }
            follow.textLeft = with(density) { Ui.screenPadding.toPx() }
            TextFollowEffect(follow)
            // Read only: the text is there to be selected and copied, never changed.
            var value by remember(text) { mutableStateOf(TextFieldValue(text)) }
            follow.onExtend = { stretched -> value = value.copy(selection = stretched) }
            Column(
                Modifier
                    .fillMaxSize()
                    .tracksFinger(follow)
                    .verticalScroll(scroll),
            ) {
                AyanaPageTitle(stringResource(R.string.select_text))
                BasicTextField(
                    value = value,
                    onValueChange = { raw ->
                        val next = follow.take(value, raw) ?: return@BasicTextField
                        value = next.copy(text = text)
                    },
                    readOnly = true,
                    // Lines wrap at the screen's edge, as in the chat; only a line break starts a
                    // new line by itself.
                    textStyle = codeStyle().copy(color = MaterialTheme.colorScheme.onBackground),
                    cursorBrush = SolidColor(MaterialTheme.colorScheme.primary),
                    onTextLayout = follow::laidOut,
                    modifier = Modifier
                        .fillMaxWidth()
                        // Where the text begins in the page, under the title.
                        .onGloballyPositioned { follow.textTop = it.positionInParent().y }
                        .padding(start = Ui.screenPadding, end = Ui.screenPadding, bottom = Ui.screenPadding)
                        .scrolledFromOutside(),
                )
            }
        }
    }
}
