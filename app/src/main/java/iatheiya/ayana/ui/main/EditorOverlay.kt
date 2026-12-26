package iatheiya.ayana.ui.main

import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.runtime.getValue
import androidx.compose.ui.Alignment
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawingPadding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.text.BasicTextField
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.remember
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.text.TextRange
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.input.KeyboardCapitalization
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.input.TextFieldValue
import androidx.compose.ui.text.input.VisualTransformation
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.CloseFullscreen
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.res.stringResource
import iatheiya.ayana.R
import iatheiya.ayana.session.listAfterBreak
import iatheiya.ayana.ui.common.TextFollowEffect
import iatheiya.ayana.ui.common.rememberTextFollow
import iatheiya.ayana.ui.common.take
import iatheiya.ayana.ui.common.tracksFinger
import iatheiya.ayana.ui.common.FIELD_EDGE
import androidx.compose.ui.platform.LocalDensity
import iatheiya.ayana.ui.theme.Ui
import iatheiya.ayana.ui.theme.MessageStyle

/**
 * Full-screen editing surface, chat-app style: plain text over the whole canvas, a collapse
 * control top-right, send bottom-right. It opens with the cursor (or the selection) where it was
 * in the composer. Enter always starts a new line here, whatever it does in the composer: this
 * is where long commands are written. Markdown shows as it is meant (see [markdownLook]), and a
 * list goes on by itself from line to line.
 */
@Composable
fun EditorOverlay(
    draft: String,
    onDraftChange: (String) -> Unit,
    /** The composer's own cursor or selection, shared with it both ways. */
    selection: TextRange?,
    onSelectionChange: (TextRange) -> Unit,
    onSend: () -> Unit,
    onClose: () -> Unit,
    modifier: Modifier = Modifier,
) {
    Surface(modifier = modifier.fillMaxSize(), color = MaterialTheme.colorScheme.background) {
        // The text runs the whole height and reaches the left edge. On the right a lane is kept
        // free, the whole height too: the collapse control at its top, the send button (the
        // composer's own, at its size) at its bottom.
        BoxWithConstraints(
            Modifier
                .fillMaxSize()
                .safeDrawingPadding(),
        ) {
            val viewport = maxHeight
            val scroll = rememberScrollState()
            // What is being worked on stays in view: the caret as it types, a dragged selection end
            // carried to an edge scrolls the page on.
            val follow = rememberTextFollow(scroll)
            val density = LocalDensity.current
            follow.textTop = with(density) { Ui.spaceS.toPx() }
            // As tall as the screen, the field has no screen past its edges to hold a finger on: a
            // finger near its top or bottom edge carries a selection on, as one held past the
            // composer's edge does.
            follow.edge = with(density) { FIELD_EDGE.toPx() }
            TextFollowEffect(follow)
            val focus = remember { FocusRequester() }
            // Focused at once, so the keyboard is up and the cursor shows where it was.
            LaunchedEffect(Unit) { focus.requestFocus() }
            // The field holds its own value while it is open and tells the app of every change.
            // Fed back through the app instead, each step of a selection being dragged arrived a
            // frame late, and the dragged end jumped back and forth at the edge of the screen.
            var value by remember {
                mutableStateOf(
                    TextFieldValue(
                        text = draft,
                        selection = selection?.let {
                            TextRange(it.start.coerceIn(0, draft.length), it.end.coerceIn(0, draft.length))
                        } ?: TextRange(draft.length),
                    ),
                )
            }
            // A change made elsewhere (a favorite, a key) still comes in: a draft that is neither
            // the field's own text nor the last text it sent out. Its own text comes back a frame
            // after it is typed, and must not be taken for a change from elsewhere.
            val sent = remember { ArrayDeque<String>() }
            val seen = remember { arrayOf(draft) }
            if (seen[0] != draft) {
                seen[0] = draft
                val echo = sent.indexOf(draft)
                if (echo >= 0) {
                    // Our own text, coming back: what was sent before it is past.
                    repeat(echo + 1) { sent.removeFirst() }
                } else if (draft != value.text) {
                    value = TextFieldValue(draft, TextRange(draft.length))
                }
            }
            follow.onExtend = { stretched ->
                value = value.copy(selection = stretched)
                onSelectionChange(stretched)
            }
            val codeBackground = MaterialTheme.colorScheme.surfaceVariant
            val signs = MaterialTheme.colorScheme.onSurfaceVariant
            val caret = value.selection.end.takeIf { value.selection.collapsed }
            val look = remember(value.text, caret, codeBackground, signs) { markdownLook(value.text, caret, codeBackground, signs) }
            BasicTextField(
                value = value,
                onValueChange = { raw ->
                    // A selection carried on past an edge, or stretched by a finger, is the
                    // finger's; the field's own idea of it is left out.
                    val taken = follow.take(value, raw) ?: return@BasicTextField
                    val next = listGoneOn(value, taken) ?: taken
                    val changed = next.text != value.text
                    value = next
                    if (changed) {
                        sent.addLast(next.text)
                        onDraftChange(next.text)
                    }
                    onSelectionChange(next.selection)
                },
                // The field is as tall as its text (at least the screen) and the page scrolls it,
                // not the field itself. Scrolling inside the field while a selection was dragged
                // moved the text under the finger: the selection ran the wrong way, jumped by whole
                // paragraphs and swallowed everything to the end. The composer, a few lines tall,
                // never scrolled far enough to show it.
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(start = Ui.spaceL, end = EDITOR_LANE)
                    .tracksFinger(follow)
                    .verticalScroll(scroll)
                    .padding(top = Ui.spaceS, bottom = Ui.spaceS)
                    .heightIn(min = viewport - Ui.spaceS * 2)
                    .focusRequester(focus),
                textStyle = MessageStyle.copy(color = MaterialTheme.colorScheme.onBackground),
                visualTransformation = remember(look) { VisualTransformation { look } },
                onTextLayout = { follow.laidOut(it, look.offsetMapping) },
                cursorBrush = SolidColor(MaterialTheme.colorScheme.primary),
                keyboardOptions = KeyboardOptions(
                    capitalization = KeyboardCapitalization.None,
                    keyboardType = KeyboardType.Text,
                    imeAction = ImeAction.None,
                ),
            )
            IconButton(
                onClick = onClose,
                modifier = Modifier
                    .align(Alignment.TopEnd)
                    .padding(end = Ui.sendButtonInset - Ui.spaceXs, top = Ui.spaceXs)
                    .size(Ui.composerButtonSize + Ui.spaceS),
            ) {
                Icon(
                    Icons.Default.CloseFullscreen,
                    contentDescription = stringResource(R.string.cd_collapse),
                    tint = MaterialTheme.colorScheme.onSurface,
                )
            }
            SendCircleButton(
                enabled = true,
                onClick = onSend,
                modifier = Modifier
                    .align(Alignment.BottomEnd)
                    .padding(end = Ui.sendButtonInset, bottom = Ui.spaceM),
            )
        }
    }
}

/** The right-hand lane the text leaves free for the collapse and send buttons. */
private val EDITOR_LANE = Ui.sendButtonInset + Ui.composerButtonSize + Ui.spaceL

/** The list item that a line break just typed begins or ends; null when [now] is anything else. */
private fun listGoneOn(before: TextFieldValue, now: TextFieldValue): TextFieldValue? {
    val cursor = now.selection.start
    if (!now.selection.collapsed || now.text.getOrNull(cursor - 1) != '\n') return null
    // What stood before the place of the break and after it is as it was; only a word the keyboard
    // was still working on may have been put right by the same key.
    val kept = now.text.length - cursor
    val replacedTo = before.text.length - kept
    if (replacedTo < before.selection.max || !now.text.regionMatches(cursor, before.text, replacedTo, kept)) return null
    val word = before.composition
    val from = if (word != null && word.max == replacedTo) minOf(word.min, before.selection.min) else before.selection.min
    if (from >= cursor || !now.text.regionMatches(0, before.text, 0, from)) return null
    if (now.text.indexOf('\n', from) != cursor - 1 || (word == null && from != cursor - 1)) return null
    return listAfterBreak(now.text, cursor)?.let { TextFieldValue(it.text, TextRange(it.cursor)) }
}
