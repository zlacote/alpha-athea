package iatheiya.ayana.ui.main

import androidx.compose.runtime.withFrameNanos
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.runtime.Composable
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.runtime.snapshotFlow
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.text.SpanStyle
import iatheiya.ayana.core.model.CommandBlock
import iatheiya.ayana.core.model.OutputBlock
import iatheiya.ayana.session.SearchState
import iatheiya.ayana.ui.theme.HighlightColor
import iatheiya.ayana.ui.theme.OnHighlightColor
import androidx.compose.foundation.relocation.BringIntoViewRequester
import androidx.compose.ui.text.TextLayoutResult
import kotlinx.coroutines.flow.filterNotNull
import kotlinx.coroutines.flow.first

/**
 * Marks every match of [query], as a browser's find does: all of them softly, and the one being
 * shown, starting at [current] (-1 for none here), in full.
 */
internal fun AnnotatedString.withSearchHighlights(query: String?, current: Int = -1): AnnotatedString {
    if (query.isNullOrBlank()) return this
    val needle = query.lowercase()
    val haystackLower = text.lowercase()
    val builder = AnnotatedString.Builder(this)
    val others = SpanStyle(background = HighlightColor.copy(alpha = OTHER_MATCH_ALPHA))
    val shown = SpanStyle(background = HighlightColor, color = OnHighlightColor)
    var from = 0
    while (true) {
        val idx = haystackLower.indexOf(needle, from)
        if (idx < 0) break
        builder.addStyle(if (idx == current) shown else others, idx, idx + needle.length)
        from = idx + needle.length
    }
    return builder.toAnnotatedString()
}

/** Every match of [query] in [text], as start and end pairs in order, never overlapping. */
internal fun matchRangesIn(text: String, query: String?): IntArray {
    if (query.isNullOrBlank()) return IntArray(0)
    val needle = query.lowercase()
    val haystack = text.lowercase()
    val out = ArrayList<Int>()
    var from = 0
    while (true) {
        val at = haystack.indexOf(needle, from)
        if (at < 0) break
        out.add(at)
        out.add(at + needle.length)
        from = at + needle.length
    }
    return out.toIntArray()
}

/** The matches of one search, per block, found when first asked for. */
internal class MatchRanges(private val query: String?) {
    private val byBlock = HashMap<String, Pair<String, IntArray>>()

    fun of(blockId: String, text: String): IntArray {
        val known = byBlock[blockId]
        if (known != null && known.first === text) return known.second
        return matchRangesIn(text, query).also { byBlock[blockId] = text to it }
    }
}

/**
 * Marks the matches ([ranges], in the whole block's text) that fall in this piece of it, which
 * begins at [base] in the block; a match cut by the piece's edge is marked as far as it reaches.
 * The one starting at [current] (in the block) is the one being shown.
 */
internal fun AnnotatedString.withMatchRanges(ranges: IntArray, base: Int, current: Int): AnnotatedString {
    if (ranges.isEmpty()) return this
    val end = base + length
    // The first match that ends past this piece's start.
    var lo = 0
    var hi = ranges.size / 2
    while (lo < hi) {
        val mid = (lo + hi) / 2
        if (ranges[mid * 2 + 1] <= base) lo = mid + 1 else hi = mid
    }
    val others = SpanStyle(background = HighlightColor.copy(alpha = OTHER_MATCH_ALPHA))
    val shown = SpanStyle(background = HighlightColor, color = OnHighlightColor)
    val builder = AnnotatedString.Builder(this)
    var k = lo
    while (k < ranges.size / 2) {
        val s0 = ranges[k * 2]
        val e0 = ranges[k * 2 + 1]
        if (s0 >= end) break
        builder.addStyle(if (s0 == current) shown else others, (s0 - base).coerceAtLeast(0), (e0 - base).coerceAtMost(length))
        k++
    }
    return builder.toAnnotatedString()
}

/** How strongly the matches other than the one being shown are marked. */
internal const val OTHER_MATCH_ALPHA = 0.4f

/** Where the [occurrence]-th match of [query] starts in [text], counted as the search counts; -1 if none. */
internal fun matchStart(text: String, query: String?, occurrence: Int): Int {
    if (query.isNullOrBlank() || occurrence < 0) return -1
    val needle = query.lowercase()
    val haystack = text.lowercase()
    var from = 0
    var n = 0
    while (true) {
        val at = haystack.indexOf(needle, from)
        if (at < 0) return -1
        if (n == occurrence) return at
        n++
        from = at + needle.length
    }
}

/** Where the match being shown starts in this block's [text]; -1 when it is in another block. */
internal fun currentAtIn(blockId: String, text: String, search: SearchState?): Int {
    val hit = search?.current ?: return -1
    if (hit.blockId != blockId) return -1
    return matchStart(text, search.query, hit.occurrence)
}

internal fun iatheiya.ayana.core.model.Block.searchText(): String = when (this) {
    is CommandBlock -> text
    is OutputBlock -> text
}

/**
 * A search step waiting to be shown: the text holding the match scrolls it into view once, then
 * the ticket is spent, so scrolling back to that text later does not pull the view to it again.
 */
internal class MatchTicket {
    var pending by mutableStateOf(0L)
        private set
    private var next = 0L

    fun request() {
        next++
        pending = next
    }

    fun spend(ticket: Long) {
        if (pending == ticket) pending = 0L
    }
}

/** A text's layout and its handle for scrolling a part of it into view. */
@OptIn(ExperimentalFoundationApi::class)
internal class MatchReveal {
    val requester = BringIntoViewRequester()
    var layout by mutableStateOf<TextLayoutResult?>(null)
        private set

    fun laidOut(result: TextLayoutResult) {
        layout = result
    }
}

/**
 * When a search step is waiting and the match it shows starts at [at] in this text, scrolls the
 * match's line into view, with a little room around it.
 */
@OptIn(ExperimentalFoundationApi::class)
@Composable
internal fun rememberMatchReveal(at: Int, ticket: MatchTicket, insideBox: Boolean = false): MatchReveal {
    val reveal = remember { MatchReveal() }
    val cover = if (insideBox) null else LocalRevealCover.current
    val pending = ticket.pending
    if (at >= 0 && pending != 0L) {
        LaunchedEffect(at, pending) {
            val layout = snapshotFlow { reveal.layout }.filterNotNull().first { at < it.layoutInput.text.length }
            val line = layout.getLineForOffset(at)
            val top = layout.getLineTop(line)
            val bottom = layout.getLineBottom(line)
            val room = (bottom - top) * MATCH_ROOM_LINES
            // The question is whether the match shows above the composer and below the top bar,
            // not whether it is inside the list: the area asked for reaches under both, so the list
            // moves until the match itself is clear of them, every time, not only on the first step.
            var over = cover?.top?.invoke() ?: 0f
            var under = cover?.bottom?.invoke() ?: 0f
            var around = room
            // The area asked for never outgrows the list: an area taller than the list counts as
            // already in view, and the list stays wherever it was (the end of a long message, say,
            // with the match far above). The room around the match gives way first, then the cover.
            val viewport = cover?.viewport?.invoke() ?: 0f
            if (viewport > 0f) {
                val spare = viewport - (bottom - top)
                around = minOf(room, ((spare - over - under) / 2).coerceAtLeast(0f))
                if (over + under > spare) {
                    over = minOf(over, spare.coerceAtLeast(0f))
                    under = (spare - over).coerceAtLeast(0f)
                }
            }
            val area = Rect(0f, top - around - over, layout.size.width.toFloat(), bottom + around + under)
            // A message search has just opened is still growing, from its bottom up, and carries
            // its top (where the match often is) up out of view as it grows: the match is brought
            // back into view until the growing is done.
            val until = System.nanoTime() + REVEAL_SETTLE_NANOS
            do {
                reveal.requester.bringIntoView(area)
                withFrameNanos { }
            } while (System.nanoTime() < until)
            ticket.spend(pending)
        }
    }
    return reveal
}

/** How much of the chat's list the top bar ([top]) and the composer ([bottom]) cover, and its height ([viewport]), in pixels. */
internal class RevealCover(val top: () -> Float, val bottom: () -> Float, val viewport: () -> Float)

internal val LocalRevealCover = staticCompositionLocalOf<RevealCover?> { null }

/** How long a match is held in view while the message it is in finishes opening. */
internal const val REVEAL_SETTLE_NANOS = 700_000_000L

/** Lines kept in view above and below a match scrolled to. */
internal const val MATCH_ROOM_LINES = 2f
