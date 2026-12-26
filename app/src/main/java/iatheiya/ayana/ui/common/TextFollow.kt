package iatheiya.ayana.ui.common

import androidx.compose.foundation.ScrollState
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
import kotlinx.coroutines.flow.collectLatest
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.LayoutCoordinates
import androidx.compose.ui.layout.boundsInRoot
import androidx.compose.ui.layout.findRootCoordinates
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.node.ModifierNodeElement
import androidx.compose.ui.relocation.BringIntoViewModifierNode
import androidx.compose.ui.text.input.OffsetMapping
import androidx.compose.ui.text.input.TextFieldValue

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
    /** How places in the text stand in [layout], when that shows it changed (see [laidOut]). */
    private var mapping: OffsetMapping = OffsetMapping.Identity
    internal var active by mutableIntStateOf(-1)
    internal var dragging by mutableStateOf(false)
    internal var ticket by mutableIntStateOf(0)
    /** Where the moving end was before this change. */
    internal var from = -1
    /** The end that stays put while the other is dragged. */
    internal var anchor = -1
    var textTop = 0f
    /** Where the text begins across, from where the finger is seen (see [tracksFinger]). */
    var textLeft = 0f

    /**
     * The finger on the field, in the field's own (unscrolled) place, while it is down; null when
     * none is. A handle dragged lives in a window of its own, and is never seen here.
     */
    internal var finger by mutableStateOf<Offset?>(null)
    /** This press is stretching a selection: held past the field, it carries it on. */
    internal var selectingPress by mutableStateOf(false)
    /** The word the press first selected: the selection always keeps it, and grows from it. */
    private var pressWord: TextRange? = null
    /** Room on screen above and below the field: how far a finger can go past each edge. */
    internal var roomAbove = 0f
    internal var roomBelow = 0f

    /**
     * How far inside the field's view a finger already counts as held past its edge. Nothing for a
     * field a few lines tall, which has the screen around it to hold the finger on; a band of a few
     * lines for one as tall as the screen, past whose edges a finger cannot go.
     */
    var edge = 0f

    /** Called with the new selection while a finger held past an edge carries it on. */
    var onExtend: ((TextRange) -> Unit)? = null

    /**
     * A finger stretching a selection is held past the top or the bottom of the field, with more
     * text that way: the text scrolls by itself and the selection goes with it, and the field's own
     * idea of where the selection ends (which does not know the text has moved) is not taken.
     */
    val carrying: Boolean
        get() {
            val at = finger ?: return false
            if (!selectingPress) return false
            return (at.y < edge && scroll.canScrollBackward) ||
                (at.y > scroll.viewportSize - edge && scroll.canScrollForward)
        }

    fun fingerAt(position: Offset?) {
        finger = position
        if (position == null) {
            selectingPress = false
            pressWord = null
        }
    }

    /** The place in the text under the finger, as the text is now scrolled. */
    fun offsetUnderFinger(): Int? {
        val at = finger ?: return null
        val result = layout ?: return null
        return result.placeAt(Offset(at.x - textLeft, at.y + scroll.value - textTop))
    }

    /**
     * A finger stretching a selection decides it alone, by where it is: the field's own idea is
     * taken from where the drag began, and goes wrong once the text has scrolled under the finger.
     */
    val fingerSelects: Boolean get() = selectingPress && finger != null && pressWord != null

    /** The selection reaching [offset]: from the first word's far side, so the word stays in it. */
    fun selectionTo(offset: Int): TextRange {
        val word = pressWord ?: return TextRange(offset)
        val start = minOf(word.start, word.end)
        val end = maxOf(word.start, word.end)
        return if (offset >= start) TextRange(start, maxOf(offset, end)) else TextRange(end, offset)
    }

    fun room(above: Float, below: Float) {
        roomAbove = above
        roomBelow = below
    }

    fun laidOut(result: TextLayoutResult, shownAs: OffsetMapping = OffsetMapping.Identity) {
        mapping = shownAs
        layout = result
    }

    internal fun TextLayoutResult.placeAt(position: Offset): Int =
        mapping.transformedToOriginal(getOffsetForPosition(position))

    /** The line [place] of the text is on; the last one for a place past the text laid out. */
    internal fun TextLayoutResult.lineOf(place: Int): Int {
        val length = layoutInput.text.length
        val end = mapping.transformedToOriginal(length)
        return getLineForOffset(if (place >= end) length else mapping.originalToTransformed(place.coerceAtLeast(0)).coerceIn(0, length))
    }

    /** The text laid out reaches [place]. */
    internal fun TextLayoutResult.holds(place: Int): Boolean = place <= mapping.transformedToOriginal(layoutInput.text.length)

    /** Brings [offset] into view, as the caret is: for a place set from outside the field. */
    fun reveal(offset: Int) {
        from = -1
        active = offset
        anchor = -1
        dragging = false
        ticket++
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
        anchor = if (moved == new.start && new.start != old.start) new.end else new.start
        dragging = !new.collapsed && newText == oldText
        if (dragging && finger != null && !selectingPress) {
            selectingPress = true
            pressWord = new
        }
        ticket++
    }
}

@Composable
fun rememberTextFollow(scroll: ScrollState): TextFollow = remember(scroll) { TextFollow(scroll) }

/**
 * A field's new value as [TextFollow] takes it, for a field that holds its own value: null when
 * the field's own idea is left out (a selection carried on past an edge, or stretched by a finger,
 * which the finger alone decides). Every change it takes is noted with [TextFollow.changed].
 */
fun TextFollow.take(old: TextFieldValue, raw: TextFieldValue): TextFieldValue? {
    if (carrying && raw.text == old.text) return null
    if (raw.text == old.text && fingerSelects) {
        val under = offsetUnderFinger() ?: return null
        return old.copy(selection = selectionTo(under))
    }
    changed(old.text, old.selection, raw.text, raw.selection)
    return raw
}

/**
 * Tells [follow] where a finger on the field is and how much screen lies past it each way. Put it
 * on the field before its scroll, so the finger is seen where the field's view is, not in the text.
 */
fun Modifier.tracksFinger(follow: TextFollow): Modifier = this
    .onGloballyPositioned {
        val bounds = it.boundsInRoot()
        follow.room(bounds.top, it.findRootCoordinates().size.height - bounds.bottom)
    }
    .pointerInput(follow) {
        awaitPointerEventScope {
            while (true) {
                val change = awaitPointerEvent(PointerEventPass.Initial).changes.firstOrNull() ?: continue
                follow.fingerAt(change.position.takeIf { change.pressed })
            }
        }
    }

/**
 * A field scrolled from outside (see [TextFollow]) is never scrolled by its own requests: the
 * field asks for its caret to be shown whenever it takes the focus, before a tap has put the caret
 * where it was made, and the text was carried to its end while the caret stood where the finger
 * was. Put it right after the field's scroll.
 */
fun Modifier.scrolledFromOutside(): Modifier = this then ScrolledFromOutside

private object ScrolledFromOutside : ModifierNodeElement<IgnoreBringIntoView>() {
    override fun create() = IgnoreBringIntoView()
    override fun update(node: IgnoreBringIntoView) {}
    override fun hashCode(): Int = 0x5c011ed
    override fun equals(other: Any?): Boolean = other === this
}

private class IgnoreBringIntoView : Modifier.Node(), BringIntoViewModifierNode {
    override suspend fun bringIntoView(childCoordinates: LayoutCoordinates, boundsProvider: () -> Rect?) {}
}

/** Runs [follow]: brings what it marks into view, and scrolls on while a dragged end holds at an edge. */
@Composable
fun TextFollowEffect(follow: TextFollow) {
    // A finger held past the top or bottom of the field: one steady motion for as long as it is
    // there, each frame a step that way, slow just past the edge and faster the further the finger
    // goes, against the room there is on screen that way; the selection's end follows the line
    // that comes to the edge, under the finger's side to side.
    LaunchedEffect(follow) {
        snapshotFlow { follow.carrying }.collectLatest { carrying ->
            if (!carrying) return@collectLatest
            var reachedLast = -1
            while (true) {
                val finger = follow.finger ?: break
                val layout = follow.layout ?: break
                val scroll = follow.scroll
                val view = scroll.viewportSize.toFloat()
                val edge = follow.edge
                val depth = when {
                    finger.y < edge && scroll.canScrollBackward ->
                        (finger.y - edge) / (follow.roomAbove + edge).coerceAtLeast(1f)
                    finger.y > view - edge && scroll.canScrollForward ->
                        (finger.y - (view - edge)) / (follow.roomBelow + edge).coerceAtLeast(1f)
                    else -> break
                }
                val lineHeight = layout.multiParagraph.height / layout.lineCount.coerceAtLeast(1)
                val step = lineHeight * fingerStepFor(kotlin.math.abs(depth))
                scroll.dispatchRawDelta(if (depth < 0f) -step else step)
                val edgeY = if (depth < 0f) {
                    scroll.value - follow.textTop + 1f
                } else {
                    scroll.value + view - follow.textTop - 1f
                }
                val reached = with(follow) { layout.placeAt(Offset(finger.x - textLeft, edgeY)) }
                if (reached != reachedLast) {
                    reachedLast = reached
                    follow.onExtend?.invoke(follow.selectionTo(reached))
                }
                withFrameNanos { }
            }
        }
    }
    val ticket = follow.ticket
    LaunchedEffect(ticket) {
        if (ticket == 0) return@LaunchedEffect
        val moved = follow.active
        // The layout that already holds the change.
        val layout = snapshotFlow { follow.layout }.filterNotNull().first { with(follow) { it.holds(moved) } }
        val scroll = follow.scroll
        // An end that jumped (select all, a double tap far away) is shown at once, as the caret is;
        // only an end dragged a line at a time scrolls the text along at the edge.
        val jumped = follow.from < 0 || with(follow) { kotlin.math.abs(layout.lineOf(moved) - layout.lineOf(from)) } > JUMP_LINES
        val dragging = follow.dragging && !jumped
        val offset = moved
        // A finger stretching the selection inside the field has it exactly where the finger is:
        // the text is not moved under it. Past the field, the effect above carries it on.
        if (dragging && follow.finger != null) return@LaunchedEffect
        while (true) {
            if (follow.carrying) return@LaunchedEffect
            val now = follow.layout ?: layout
            val line = with(follow) { now.lineOf(offset) }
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
                if (by != 0f) scroll.dispatchRawDelta(by)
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
            scroll.dispatchRawDelta(by)
            withFrameNanos { }
        }
    }
}

/** How far inside a field as tall as the screen a finger already carries a selection on past its edge. */
val FIELD_EDGE = 44.dp

/** How near the edge, in lines, a dragged end starts the text scrolling. */
private const val EDGE_LINES = 1f
/** How far the text scrolls each frame while a dragged end holds at an edge, in lines: from the slowest, at the edge, to the fastest, deep past it. */
private const val STEP_MIN_LINES = 0.35f
private const val STEP_MAX_LINES = 1.2f

/** A move of the end by more lines than this is a jump, not a drag. */
private const val JUMP_LINES = 2

/** The same, for a finger held past the field: from barely moving just past it to fast at the screen's edge. */
private const val FINGER_STEP_MIN_LINES = 0.08f
private const val FINGER_STEP_MAX_LINES = 1.6f

private fun fingerStepFor(depth: Float): Float {
    val d = depth.coerceIn(0f, 1f)
    return FINGER_STEP_MIN_LINES + (FINGER_STEP_MAX_LINES - FINGER_STEP_MIN_LINES) * d * d
}

private fun stepFor(depth: Float): Float = STEP_MIN_LINES + (STEP_MAX_LINES - STEP_MIN_LINES) * depth.coerceIn(0f, 1f)
