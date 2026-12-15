package iatheiya.ayana.ui.common

import androidx.compose.foundation.ScrollState
import androidx.compose.foundation.gestures.scrollBy
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.runtime.snapshotFlow
import androidx.compose.runtime.withFrameNanos
import androidx.compose.ui.text.TextLayoutResult
import androidx.compose.ui.text.TextRange
import kotlinx.coroutines.flow.filterNotNull
import kotlinx.coroutines.flow.first

/**
 * Keeps the part of a text field being worked on in view, when the field does not scroll itself
 * but sits in a [scroll] that is shorter than its text. The field scrolling itself moved the text
 * under a finger dragging a selection, and the selection ran off; here only the place being worked
 * on decides: the caret as it types, and the end of a selection as it is dragged. Dragged to the
 * top or bottom edge, the end keeps the text scrolling that way while it stays there, so a
 * selection can be stretched past what is in view.
 *
 * Give it each change of the field with [changed], and the field's layout with [laidOut];
 * [textTop] is where the text begins inside the scrolled content.
 */
class TextFollow(val scroll: ScrollState) {
    internal var layout by mutableStateOf<TextLayoutResult?>(null)
    internal var active by mutableIntStateOf(-1)
    internal var dragging by mutableStateOf(false)
    internal var ticket by mutableIntStateOf(0)
    /** Where the moving end was before this change. */
    internal var from = -1
    var textTop = 0f

    fun laidOut(result: TextLayoutResult) {
        layout = result
    }

    /** A change of the field: which end moved, if any, and whether a selection is being stretched. */
    fun changed(oldText: String, old: TextRange, newText: String, new: TextRange) {
        val (moved, before) = when {
            new.start != old.start && new.end == old.end -> new.start to old.start
            new.end != old.end -> new.end to old.end
            newText != oldText -> new.end to old.end
            else -> return
        }
        from = before
        active = moved
        dragging = !new.collapsed && newText == oldText
        ticket++
    }
}

@Composable
fun rememberTextFollow(scroll: ScrollState): TextFollow = remember(scroll) { TextFollow(scroll) }

/** Runs [follow]: brings what it marks into view, and scrolls on while a dragged end holds at an edge. */
@Composable
fun TextFollowEffect(follow: TextFollow) {
    val ticket = follow.ticket
    LaunchedEffect(ticket) {
        if (ticket == 0) return@LaunchedEffect
        val offset = follow.active
        // The layout that already holds the change.
        val layout = snapshotFlow { follow.layout }.filterNotNull().first { offset <= it.layoutInput.text.length }
        val scroll = follow.scroll
        // An end that jumped (select all, a double tap far away) is shown at once, as the caret is;
        // only an end dragged a line at a time scrolls the text along at the edge.
        val length = layout.layoutInput.text.length
        val jumped = follow.from < 0 || kotlin.math.abs(
            layout.getLineForOffset(offset.coerceIn(0, length)) - layout.getLineForOffset(follow.from.coerceIn(0, length)),
        ) > JUMP_LINES
        val dragging = follow.dragging && !jumped
        while (true) {
            val now = follow.layout ?: layout
            val line = now.getLineForOffset(offset.coerceIn(0, now.layoutInput.text.length))
            val top = follow.textTop + now.getLineTop(line)
            val bottom = follow.textTop + now.getLineBottom(line)
            val lineHeight = (bottom - top).coerceAtLeast(1f)
            val viewTop = scroll.value.toFloat()
            val viewBottom = viewTop + scroll.viewportSize
            if (scroll.viewportSize <= 0) return@LaunchedEffect
            if (!dragging) {
                // The caret: just into view, with nothing more moved than that.
                val by = when {
                    top < viewTop -> top - viewTop
                    bottom > viewBottom -> bottom - viewBottom
                    else -> 0f
                }
                if (by != 0f) scroll.scrollBy(by)
                return@LaunchedEffect
            }
            // A dragged end at an edge (or past it) keeps the text moving that way each frame, the
            // faster the deeper into the edge it is held.
            val edge = lineHeight * EDGE_LINES
            val by = when {
                top < viewTop + edge && scroll.canScrollBackward ->
                    -lineHeight * stepFor((viewTop + edge - top) / edge)
                bottom > viewBottom - edge && scroll.canScrollForward ->
                    lineHeight * stepFor((bottom - (viewBottom - edge)) / edge)
                else -> return@LaunchedEffect
            }
            scroll.scrollBy(by)
            withFrameNanos { }
        }
    }
}

/** How near the edge, in lines, a dragged end starts the text scrolling. */
private const val EDGE_LINES = 1f
/** How far the text scrolls each frame while a dragged end holds at an edge, in lines: from the slowest, at the edge, to the fastest, deep past it. */
private const val STEP_MIN_LINES = 0.35f
private const val STEP_MAX_LINES = 1.2f

/** A move of the end by more lines than this is a jump, not a drag. */
private const val JUMP_LINES = 2

private fun stepFor(depth: Float): Float = STEP_MIN_LINES + (STEP_MAX_LINES - STEP_MIN_LINES) * depth.coerceIn(0f, 1f)
