package iatheiya.ayana.ui.main

import iatheiya.ayana.ui.common.FoldFollow
import iatheiya.ayana.ui.common.LocalFoldFollow
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.key
import androidx.compose.runtime.compositionLocalOf
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.withFrameNanos
import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.RepeatMode
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.infiniteRepeatable
import androidx.compose.animation.core.rememberInfiniteTransition
import androidx.compose.animation.core.tween
import kotlin.math.roundToInt
import androidx.compose.animation.core.animate
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.gestures.calculateZoom
import androidx.compose.foundation.gestures.animateScrollBy
import androidx.compose.foundation.gestures.scrollBy
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.interaction.collectIsDraggedAsState
import androidx.compose.foundation.lazy.LazyListState
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.runtime.LaunchedEffect
import kotlinx.coroutines.delay
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.runtime.SideEffect
import androidx.compose.runtime.snapshotFlow
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.draw.drawWithContent
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.BlendMode
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.CompositingStrategy
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.text.rememberTextMeasurer
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import iatheiya.ayana.R
import iatheiya.ayana.core.model.CommandBlock
import iatheiya.ayana.core.model.OutputBlock
import iatheiya.ayana.transcript.BlockView
import iatheiya.ayana.session.SearchHit
import iatheiya.ayana.session.SearchState
import iatheiya.ayana.session.SessionView
import iatheiya.ayana.ui.theme.Ui
import iatheiya.ayana.ui.theme.codeStyle
import iatheiya.ayana.ui.text.toAnnotated
import iatheiya.ayana.util.trimCommand
import kotlinx.coroutines.flow.Flow
import androidx.compose.foundation.relocation.bringIntoViewRequester
import androidx.compose.runtime.rememberUpdatedState
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.conflate

/** Share of the viewport one page key scrolls. */
internal const val PAGE_FRACTION = 0.85f

/** How far a pinch must scale before the font moves one step, so a slow pinch still lands. */
internal const val ZOOM_STEP_IN = 1.08f
internal const val ZOOM_STEP_OUT = 1f / ZOOM_STEP_IN

/**
 * Two-finger pinch anywhere on the transcript, over bubbles and output alike. It listens on the
 * initial pass, before the children: a bubble's long-press handler would otherwise swallow the
 * fingers. Only gestures with two or more pointers are taken; single taps and scrolls pass through.
 */
internal fun Modifier.pinchToZoom(onZoom: (Float) -> Unit): Modifier = pointerInput(onZoom) {
    awaitEachGesture {
        awaitFirstDown(requireUnconsumed = false, pass = PointerEventPass.Initial)
        var accumulated = 1f
        do {
            val event = awaitPointerEvent(PointerEventPass.Initial)
            if (event.changes.count { it.pressed } >= 2) {
                accumulated *= event.calculateZoom()
                if (accumulated >= ZOOM_STEP_IN || accumulated <= ZOOM_STEP_OUT) {
                    onZoom(accumulated)
                    accumulated = 1f
                }
                event.changes.forEach { it.consume() }
            }
        } while (event.changes.any { it.pressed })
    }
}

internal sealed interface DisplayItem {
    data class Block(val view: BlockView) : DisplayItem
    data class Chunk(
        val blockId: String,
        val chunk: AnnotatedString,
        /** Where the chunk begins in its block's text, for finding a search match in it. */
        val start: Int,
        val chunkIndex: Int,
        val isFirst: Boolean,
        val isLast: Boolean,
        val exitCode: Int?,
        val text: String,
        /** A piece of a long message the user sent, shown as a slice of its bubble. */
        val sent: Boolean = false,
    ) : DisplayItem
}

@OptIn(ExperimentalFoundationApi::class)
@Composable
fun TranscriptView(
    session: SessionView,
    search: SearchState?,
    scrollRequests: Flow<SearchHit>,
    jumpToBottom: Flow<Unit>,
    pageScroll: Flow<Int>,
    previewLines: Int,
    contentTopPadding: Dp,
    contentBottomPadding: Dp = Ui.contentPaddingV,
    /**
     * The room under the list, read while the list is laid out rather than when it is composed,
     * so it follows the composer in the same frame. Falls back to [contentBottomPadding].
     */
    contentBottomPaddingNow: (() -> Dp)? = null,
    /** Whether the transcript is scrolled up from its end; the composer shows a jump-down button then. */
    onJumpAvailableChange: (Boolean) -> Unit = {},
    pinchZoomEnabled: Boolean,
    /** The name on the empty chat shimmers (the first session's greeting, or always if chosen). */
    greetingAnimated: Boolean = false,
    virtualizeLargeOutput: Boolean = false,
    onTranscriptFontZoom: (Float) -> Unit,
    onToggleBlock: (String) -> Unit,
    onRevealBlock: (String) -> Unit,
    onLocateBlock: (String) -> Int,
    onCopyCommand: (String) -> Unit,
    onCopyOutput: (String) -> Unit,
    onSelectCommandText: (String) -> Unit,
    /** Null while favorites are off: then a message offers no way to keep it. */
    onAddToFavorites: ((String) -> Unit)?,
    onAreaResized: (rows: Int, cols: Int) -> Unit,
    /** Reads the stretch of history above what the chat shows. */
    onLoadEarlier: () -> Unit = {},
    modifier: Modifier = Modifier,
) {
    // A tap anywhere on the transcript lets go of a selection, not only a tap on the message that
    // holds it: after a long press (which is how a selection starts), the next plain tap renews
    // every selection area, and with it whatever was selected.
    var selectionEpoch by remember { mutableIntStateOf(0) }
    var maySelect by remember { mutableStateOf(false) }
    CompositionLocalProvider(LocalSelectionEpoch provides selectionEpoch) {
        BoxWithConstraints(
            modifier.pointerInput(Unit) {
                awaitEachGesture {
                    val down = awaitFirstDown(requireUnconsumed = false, pass = PointerEventPass.Initial)
                    var moved = false
                    var held = false
                    while (true) {
                        val event = awaitPointerEvent(PointerEventPass.Initial)
                        val change = event.changes.firstOrNull { it.id == down.id } ?: break
                        if ((change.position - down.position).getDistance() > viewConfiguration.touchSlop) moved = true
                        if (change.uptimeMillis - down.uptimeMillis >= viewConfiguration.longPressTimeoutMillis) held = true
                        if (!change.pressed) break
                    }
                    if (held) {
                        maySelect = true
                    } else if (!moved && maySelect) {
                        maySelect = false
                        selectionEpoch++
                    }
                }
            },
        ) {
            val density = LocalDensity.current
            val maxBubbleWidth = with(density) {
                (constraints.maxWidth * Ui.bubbleMaxWidthFraction).toInt().toDp()
            }

            // Report the real cell geometry to the engine so line wrapping matches.
            val measurer = rememberTextMeasurer()
            val cellStyle = codeStyle()
            LaunchedEffect(constraints.maxWidth, constraints.maxHeight, cellStyle) {
                // Once the size stands: the keyboard sliding in changes it on every frame, and the
                // shell was told of each one.
                delay(AREA_SETTLE_MS)
                val layout = measurer.measure(AnnotatedString("M"), cellStyle)
                val cols = (constraints.maxWidth / layout.size.width.coerceAtLeast(1))
                    .coerceAtLeast(1)
                val rows = (constraints.maxHeight / layout.size.height.coerceAtLeast(1))
                    .coerceAtLeast(1)
                onAreaResized(rows, cols)
            }

            // Nothing yet while its history is read: the circle over the screen says so.
            if (!session.loaded) return@BoxWithConstraints

            // An empty chat greets the same way in either view.
            if (session.blocks.isEmpty()) {
                EmptyGreeting(animated = greetingAnimated, modifier = Modifier.align(Alignment.Center))
                return@BoxWithConstraints
            }

            // The raw stream is the same blocks as the chat, shown as one plain text: every answer
            // open and in pieces, no bubbles, no footers. So it loads, scrolls and searches the same way.
            val raw = session.rawStream

            val memory = LocalTranscriptMemory.current ?: remember { TranscriptMemory() }
            val listState = rememberLazyListState()
            val matchTicket = remember { MatchTicket() }
            // Where the search's matches are in each block, found once per search for the whole
            // block: a block shown in pieces marks a match that runs over the cut between two.
            val matchRanges = remember(search?.query) { MatchRanges(search?.query) }
            val views = session.blocks
            // Viewport-adaptive chunk size: one screen of text, so each chunk fits viewport and scrollToItem(last) is truly very end.
            // Sized on the screen, not on the room the chat has: that changes on every frame of the
            // keyboard sliding in or out, and every long message was cut up again on each.
            val screenHeightPx = with(density) { androidx.compose.ui.platform.LocalConfiguration.current.screenHeightDp.dp.roundToPx() }
            val viewportChunkSize = remember(screenHeightPx, constraints.maxWidth, cellStyle) {
                val charLayout = measurer.measure(AnnotatedString("M"), cellStyle)
                val rows = (screenHeightPx / charLayout.size.height.coerceAtLeast(1)).coerceAtLeast(20)
                val cols = (constraints.maxWidth / charLayout.size.width.coerceAtLeast(1)).coerceAtLeast(40)
                (rows * cols).coerceIn(Ui.chunkSize / 2, Ui.chunkSize * 2)
            }
            // Architectural: huge fully-expanded output is split into multiple outer
            // LazyColumn items (chunks) so outer virtualization composes only visible
            // chunks and scrollToItem(last) is truly very end — no large offset hack.
            // Offload chunking from main thread to avoid jank when scrolling tools.
            // Null until built for this session; a session shown before starts from what it showed.
            var builtItems by remember { mutableStateOf(memory.itemsFor(session.id)) }
            // Each block's pieces, kept while the block is the same: a refresh while a command runs
            // cuts up only the block that grew, not every long block in the chat again.
            val pieceCache = remember { java.util.concurrent.ConcurrentHashMap<String, CutBlock>() }
            // Built from the newest blocks once the build before is done, never started over: a build
            // restarted at every change never finished while an answer streamed in, and the chat
            // kept showing the list from before (the previous answer still open after a send).
            val viewsToBuild by rememberUpdatedState(views)
            LaunchedEffect(viewportChunkSize, virtualizeLargeOutput, raw) {
                snapshotFlow { viewsToBuild }.conflate().collect { views ->
                val out = kotlinx.coroutines.withContext(kotlinx.coroutines.Dispatchers.Default) {
                    val list = mutableListOf<DisplayItem>()
                    for (view in views) {
                        val block = view.block
                        // A huge message sent, opened and not shown in a box: in pieces too, as an
                        // output is, so only the pieces on screen are ever laid out.
                        if (block is CommandBlock && (raw || (!view.collapsed && !virtualizeLargeOutput)) &&
                            block.text.length > SENT_PIECES_CHARS
                        ) {
                            val cut = pieceCache[block.id]
                                ?.takeIf { it.text === block.text && it.size == viewportChunkSize }
                                ?: CutBlock(null, null, viewportChunkSize, cutSentIntoPieces(block, viewportChunkSize), block.text)
                                    .also { pieceCache[block.id] = it }
                            list.addAll(cut.pieces)
                            continue
                        }
                        if (block is OutputBlock && (raw || (!view.collapsed && !virtualizeLargeOutput))) {
                            val cut = pieceCache[block.id]
                                ?.takeIf { it.styled === block.styled && it.exitCode == block.exitCode && it.size == viewportChunkSize }
                                ?: CutBlock(block.styled, block.exitCode, viewportChunkSize, cutIntoPieces(block, viewportChunkSize))
                                    .also { pieceCache[block.id] = it }
                            if (cut.pieces.isNotEmpty()) {
                                list.addAll(cut.pieces)
                                continue
                            }
                        }
                        list.add(DisplayItem.Block(view))
                    }
                    pieceCache.keys.retainAll(views.mapTo(HashSet()) { it.block.id })
                    list
                }
                builtItems = out
                memory.keepItems(session.id, out)
                }
            }
            // The list built in the background lags the session by a frame or two. Blocks it has not
            // seen yet below everything it has (a command just sent, its answer just begun, both
            // small) are shown as they are at once, so a sent message is in the list in the same
            // frame the composer clears; ones read from earlier in the history wait for the build,
            // which puts them at the top, where they belong. A block folded since (the previous
            // answer as a command goes out) is folded at once too, and one gone is left out.
            val displayItems = remember(builtItems, views) {
                val builtNow = builtItems ?: return@remember emptyList()
                val viewOf = HashMap<String, BlockView>(views.size * 2)
                for (view in views) viewOf[view.block.id] = view
                val built = HashSet<String>()
                val out = ArrayList<DisplayItem>(builtNow.size + 2)
                // Whether anything differs from the list as built; if not, that list is shown as it is.
                var same = true
                for (item in builtNow) {
                    val id = blockIdOf(item)
                    val view = viewOf[id]
                    if (view == null) {
                        same = false
                        continue
                    }
                    val first = built.add(id)
                    if (!raw && view.collapsed) {
                        if (!first) {
                            same = false
                            continue
                        }
                        if (item is DisplayItem.Block && item.view == view) {
                            out.add(item)
                        } else {
                            out.add(DisplayItem.Block(view))
                            same = false
                        }
                    } else {
                        out.add(item)
                    }
                }
                val lastBuilt = views.indexOfLast { it.block.id in built }
                for (i in lastBuilt + 1 until views.size) {
                    out.add(DisplayItem.Block(views[i]))
                    same = false
                }
                if (same) builtNow else out
            }
            // The list runs from the bottom up, newest first, as a chat does: index 0 is the newest
            // item, its end held at the bottom of the room above the composer. So an answer that
            // grows, the keyboard rising or falling, and a message folding or opening above all
            // leave the end where it is, with nothing to correct after the fact.
            val listItems = remember(displayItems) { displayItems.reversed() }

            // At the end means the newest item's end is in view: nothing newer below it.
            // Only the finger lets go of the end; a glide of our own does not count as scrolling away.
            val saved = remember { memory.scrollFor(session.id) }
            var stickToBottom by remember { mutableStateOf(saved?.atEnd ?: true) }
            // Back from settings or the favorites, or from another chat, the chat is where it was
            // left: the item that was at the bottom of the room, as far into it as it was.
            var restored by remember { mutableStateOf(saved == null || saved.atEnd) }
            if (!restored && listItems.isNotEmpty()) {
                restored = true
                val at = listItems.indexOfFirst { listKeyOf(it) == saved!!.key }
                if (at >= 0) listState.requestScrollToItem(at, saved!!.offset)
            }
            DisposableEffect(listState) {
                onDispose {
                    val first = listState.layoutInfo.visibleItemsInfo.firstOrNull()
                    memory.keepScroll(
                        session.id,
                        SavedScroll(key = first?.key, offset = listState.firstVisibleItemScrollOffset, atEnd = stickToBottom && !listState.canScrollBackward),
                    )
                }
            }
            val dragged by listState.interactionSource.collectIsDraggedAsState()
            LaunchedEffect(listState) {
                snapshotFlow { Triple(!listState.canScrollBackward, listState.isScrollInProgress, dragged) }
                    .collect { (atBottom, inProgress, byFinger) ->
                        if (byFinger && !atBottom) {
                            stickToBottom = false
                        } else if (atBottom && !inProgress && !stickToBottom) {
                            kotlinx.coroutines.delay(600)
                            if (!listState.canScrollBackward && !listState.isScrollInProgress) stickToBottom = true
                        }
                    }
            }
            // A message opened or folded by hand keeps its top where it is, on screen or above it, and
            // what is below it moves. Shown whole, its item does that itself (see foldGlide). A huge
            // one is shown in pieces when open, so opening or folding it replaces its items with
            // others; the list, holding the item at its bottom in place, held the message's end
            // there, its start carried off the top. So the item just above the message (there is
            // always one: an older message, the circle of history still to read, or the edge at the
            // very top) is held where it was instead, once the new items are in.
            val itemHeights = remember(session.id) { HashMap<Any, Int>() }
            val keepTop = remember { arrayOfNulls<KeptTop>(1) }
            val heldTop = remember { arrayOfNulls<HeldTop>(1) }
            var heldTopTicket by remember { mutableIntStateOf(0) }
            val hasEarlierNow = session.hasEarlier
            keepTop[0]?.let { kept ->
                val holding = listItems.filter { it.holds(kept.blockId) }
                val openNow = holding.any { it is DisplayItem.Chunk } ||
                    holding.any { it is DisplayItem.Block && !it.view.collapsed }
                if (holding.isNotEmpty() && openNow != kept.wasOpen) {
                    keepTop[0] = null
                    if (holding.size != kept.items) {
                        val above = if (kept.aboveKey == EARLIER_KEY || kept.aboveKey == TOP_EDGE_KEY) {
                            listItems.size
                        } else {
                            listItems.indexOfFirst { listKeyOf(it) == kept.aboveKey }
                        }
                        if (above >= 0) {
                            listState.requestScrollToItem(above, -kept.top)
                            // Not at the end any more, whatever was below now further down.
                            stickToBottom = false
                            val aboveKey = when {
                                above < listItems.size -> listKeyOf(listItems[above])
                                hasEarlierNow -> EARLIER_KEY
                                else -> TOP_EDGE_KEY
                            }
                            heldTop[0] = HeldTop(aboveKey, kept.top)
                            heldTopTicket++
                        }
                    }
                }
            }
            // For a moment after, the item above is held where it was put, frame by frame, until
            // the list stands: a message opened in pieces lays its pieces out over a few frames, and
            // nothing in them may carry its top away.
            LaunchedEffect(heldTopTicket) {
                val hold = heldTop[0] ?: return@LaunchedEffect
                kotlinx.coroutines.withTimeoutOrNull(HOLD_TOP_MS) {
                    while (true) {
                        withFrameNanos { }
                        if (dragged || listState.isScrollInProgress) break
                        val info = listState.layoutInfo.visibleItemsInfo.firstOrNull { it.key == hold.key } ?: continue
                        if (kotlin.math.abs(info.offset - hold.top) > 1) listState.requestScrollToItem(info.index, -hold.top)
                    }
                }
                heldTop[0] = null
            }
            val toggleKeepingTop: (String) -> Unit = { blockId ->
                val items = listItems
                val holding = items.indices.filter { items[it].holds(blockId) }
                // The block's top: from the highest of its items in view, and the heights of any of
                // its items above that, out of view.
                val seen = listState.layoutInfo.visibleItemsInfo
                    .filter { it.index in holding }
                    .maxByOrNull { it.index }
                keepTop[0] = if (holding.isEmpty() || seen == null) {
                    null
                } else {
                    val topIndex = holding.max()
                    val known = holding.mapNotNull { itemHeights[listKeyOf(items[it])] }
                    val guess = if (known.isEmpty()) seen.size else known.sum() / known.size
                    var top = seen.offset + seen.size
                    for (i in seen.index + 1..topIndex) top += itemHeights[listKeyOf(items[i])] ?: guess
                    KeptTop(
                        blockId = blockId,
                        wasOpen = holding.any { items[it] is DisplayItem.Chunk } ||
                            holding.any { (items[it] as? DisplayItem.Block)?.view?.collapsed == false },
                        items = holding.size,
                        aboveKey = if (topIndex + 1 < items.size) listKeyOf(items[topIndex + 1]) else TOP_EDGE_KEY,
                        top = top,
                    )
                }
                onToggleBlock(blockId)
            }

            // A new message, while at the end, comes in as in a messenger: the whole chat, the new
            // message with it, rises as one piece by the new message's height. The list keeps the
            // messages where they were in the layout that first has the new one (it holds its place
            // by the item's key), so the new message is laid out just below the old end, under the
            // composer; from then on the list is set, frame by frame, that much less below its end.
            // A command just sent flies out of the composer meanwhile, and the composer shrinks:
            // the chat then rises on the flight's own frames, from the very value the message and
            // the composer move by, so the three never drift apart by a frame (the chat had risen a
            // step ahead of the shrinking composer and sunk back after it).
            // A new message means a new block: a block shown in pieces once opened is not one.
            val newest = listItems.firstOrNull()
            val newestKey = newest?.let(::listKeyOf)
            val newestBlock = newest?.let(::blockIdOf)
            val arrival = remember(session.id) { Arrival() }
            // Which arrival the chat is rising for; 0 when at rest. Meanwhile the newest message is
            // below its place on purpose, and the button back down to it is not offered.
            var risingFor by remember { mutableIntStateOf(0) }
            val flight = LocalMessageFlight.current
            // Where the newest item comes to rest: at offset 0; below it, its offset is negative.
            if (flight != null) {
                SideEffect {
                    flight.restOffset = {
                        listState.layoutInfo.visibleItemsInfo.firstOrNull { it.index == 0 }?.offset?.coerceAtMost(0)?.toFloat() ?: 0f
                    }
                }
            }
            val rise = remember(session.id) { arrayOfNulls<ChatRise>(1) }
            when (arrival.note(newestBlock, stickToBottom)) {
                // Only from the very end: the flight lands just above the composer.
                true -> {
                    // At the end, or rising to it for the message before.
                    val atEnd = !listState.canScrollBackward || risingFor != 0
                    risingFor = arrival.count
                    if (newest is DisplayItem.Block && newest.view.block is CommandBlock && atEnd) {
                        flight?.board(newestKey!!)
                    } else {
                        flight?.cancelTakeoff()
                    }
                    // Set here, as the message boards, so the flight's very first frame already
                    // moves the chat.
                    val flying = flight != null && newestKey != null && flight.key == newestKey
                    val next = ChatRise(listState, arrival.count, flying = flying, held = { dragged })
                    rise[0] = next
                    if (flying) flight!!.beat = next.beat
                }
                false -> flight?.cancelTakeoff()
                null -> {}
            }
            LaunchedEffect(arrival.count) {
                if (arrival.count == 0) return@LaunchedEffect
                val mine = rise[0]?.takeIf { it.arrival == arrival.count } ?: return@LaunchedEffect
                try {
                    if (mine.flying && flight != null) {
                        // On the flight's beat until it lands (or another message takes over).
                        snapshotFlow { flight.key }.first { it != newestKey }
                    } else {
                        animate(0f, 1f, animationSpec = FLIGHT_SPRING) { value, _ -> mine.step(value) }
                    }
                } finally {
                    if (flight != null && flight.beat === mine.beat) flight.beat = null
                    if (risingFor == mine.arrival) risingFor = 0
                }
            }

            // Search navigation: open the block, bring its item (the chunk holding the match, in a
            // huge output) on screen, then let the text holding the match scroll it into view.
            val itemsNow by rememberUpdatedState(displayItems)
            val viewsNow by rememberUpdatedState(views)
            val queryNow by rememberUpdatedState(search?.query)
            LaunchedEffect(session.id) {
                scrollRequests.collect { hit ->
                    onRevealBlock(hit.blockId)
                    // A match found by reading back through the history is in a block the list may
                    // not have yet (it is built in the background), and a block just opened is shown
                    // folded until the list is built again (a huge one then becomes pieces, other
                    // items than the one folded): the block's items, open, are waited for, briefly.
                    // Aimed at the folded item, the step lost it the moment the pieces came, and
                    // the list was left at the end of the message, the match far above.
                    val items = kotlinx.coroutines.withTimeoutOrNull(SEARCH_ITEM_WAIT_MS) {
                        snapshotFlow { itemsNow }.first { list -> list.any { it.holds(hit.blockId) && it.isOpen(raw) } }
                    } ?: itemsNow
                    val text = viewsNow.firstOrNull { it.block.id == hit.blockId }?.block?.searchText()
                    val at = if (text != null) matchStart(text, queryNow) else -1
                    var target = -1
                    items.forEachIndexed { i, item ->
                        when (item) {
                            is DisplayItem.Block -> if (item.view.block.id == hit.blockId) target = i
                            is DisplayItem.Chunk -> if (item.blockId == hit.blockId && (target < 0 || item.start <= at)) target = i
                        }
                    }
                    if (target < 0) return@collect
                    val listIndex = items.size - 1 - target
                    val targetKey = listKeyOf(items[target])
                    // Opened, the message grows for a moment, from its bottom up, carrying its top
                    // (where the match often is) out of view: the match is shown once it has
                    // grown, so it is shown once, where it stays.
                    listState.awaitSettled(targetKey)
                    if (listState.layoutInfo.visibleItemsInfo.none { it.key == targetKey }) {
                        val at = itemsNow.indexOfFirst { listKeyOf(it) == targetKey }
                        val index = if (at >= 0) itemsNow.size - 1 - at else listIndex
                        try { listState.animateScrollToItem(index) } catch (_: Exception) {}
                        listState.awaitSettled(targetKey)
                    }
                    matchTicket.request()
                }
            }

            // Forced jumps to the very bottom (after sending, the jump-down button): one glide to
            // the newest item's end.
            LaunchedEffect(session.id) {
                jumpToBottom.collect {
                    stickToBottom = true
                    // Already at the end: the message being sent glides in on its own. A glide by
                    // item here would race it and, ending, snap the new message into place at once.
                    if (!listState.canScrollBackward || risingFor != 0) return@collect
                    try { listState.animateScrollToItem(0) } catch (_: Exception) {}
                }
            }

            // The page keys at an idle prompt: scroll most of a screen, keeping a few lines for
            // context. The list runs upward, so a page down is a scroll back.
            LaunchedEffect(session.id) {
                pageScroll.collect { direction ->
                    val viewport = listState.layoutInfo.viewportEndOffset - listState.layoutInfo.viewportStartOffset
                    listState.animateScrollBy(-direction * viewport * PAGE_FRACTION)
                }
            }

            // The jump-down button (in the composer) shows whenever even part of the newest item
            // is below the room, and goes away only at the true end.
            LaunchedEffect(listState) {
                snapshotFlow { listState.canScrollBackward && risingFor == 0 }.collect { onJumpAvailableChange(it) }
            }
            DisposableEffect(Unit) { onDispose { onJumpAvailableChange(false) } }

            // Near the top of what is shown, the stretch above it is read, as a messenger does: the
            // list grows upward, past the circle, while the messages in view stay where they are.
            val hasEarlier = session.hasEarlier
            val loadEarlierNow by rememberUpdatedState(onLoadEarlier)
            // Keyed on the list's size too: a stretch read while still near the top asks for the next.
            LaunchedEffect(listState, hasEarlier, listItems.size) {
                if (!hasEarlier) return@LaunchedEffect
                snapshotFlow {
                    val info = listState.layoutInfo
                    val last = info.visibleItemsInfo.lastOrNull()?.index ?: -1
                    info.totalItemsCount > 0 && last >= info.totalItemsCount - 1 - EARLIER_AHEAD
                }.collect { near -> if (near) loadEarlierNow() }
            }

            val currentHit = search?.current
            val currentMatchId = currentHit?.blockId

            if (views.isEmpty()) {
                EmptyGreeting(animated = greetingAnimated, modifier = Modifier.align(Alignment.Center))
                return@BoxWithConstraints
            }

            // An item folded or opened by hand keeps its top where it is: the list scrolls by what
            // it grows, so its bottom moves instead (the list is laid out from the bottom up).
            val foldFollow = remember(listState) {
                FoldFollow(scrollBy = { listState.dispatchRawDelta(it) })
            }
            // The height each piece of a large open output last had, so the output, folded into one
            // piece, glides down from that height instead of snapping to its folded size.
            val pieceHeights = remember(session.id) { HashMap<String, HashMap<Int, Int>>() }
            // What the composer and the top bar cover of the list: a search match is brought above
            // them, not merely somewhere inside the list, part of which lies under them.
            val topCoverNow by rememberUpdatedState(with(density) { (contentTopPadding + Ui.contentPaddingV).toPx() })
            val bottomCoverNow by rememberUpdatedState(contentBottomPaddingNow)
            val bottomCoverFixed by rememberUpdatedState(with(density) { contentBottomPadding.toPx() })
            val revealCover = remember(density) {
                RevealCover(
                    top = { topCoverNow },
                    bottom = { bottomCoverNow?.let { with(density) { it().toPx() } } ?: bottomCoverFixed },
                    viewport = { listState.layoutInfo.viewportSize.height.toFloat() },
                )
            }
            CompositionLocalProvider(LocalFoldFollow provides foldFollow, LocalRevealCover provides revealCover) {
                LazyColumn(
                    state = listState,
                    reverseLayout = true,
                    modifier = Modifier
                        .fillMaxSize()
                        .then(if (pinchZoomEnabled) Modifier.pinchToZoom(onTranscriptFontZoom) else Modifier),
                    contentPadding = remember(contentTopPadding, contentBottomPadding, contentBottomPaddingNow) {
                        LivePadding(
                            top = contentTopPadding + Ui.contentPaddingV,
                            bottom = contentBottomPaddingNow ?: { contentBottomPadding },
                        )
                    },
                ) {
                    items(listItems, key = ::listKeyOf) { item ->
                        val itemKey = listKeyOf(item)
                        Box(Modifier.onSizeChanged { itemHeights[itemKey] = it.height }.flyingItem(flight, itemKey)) {
                            when (item) {
                                is DisplayItem.Block -> if (raw) {
                                    RawText(item.view.block.searchText(), search?.query)
                                } else {
                                    val view = item.view
                                    when (val block = view.block) {
                                        is CommandBlock -> CommandBubble(
                                            block = block,
                                            collapsed = view.collapsed,
                                            maxWidth = maxBubbleWidth,
                                            previewLines = previewLines,
                                            currentMatch = block.id == currentMatchId,
                                            currentAt = currentAtIn(block.id, block.text, search),
                                            matchTicket = matchTicket,
                                            scrollInside = virtualizeLargeOutput,
                                            query = search?.query,
                                            onToggle = { toggleKeepingTop(block.id) },
                                            onCopy = { onCopyCommand(block.text) },
                                            onSelectText = { onSelectCommandText(block.text) },
                                            onFavorite = onAddToFavorites?.let { add -> { add(block.text) } },
                                        )
                                        is OutputBlock -> OutputPanel(
                                            block = block,
                                            collapsed = view.collapsed,
                                            query = search?.query,
                                            currentMatch = block.id == currentMatchId,
                                            currentAt = currentAtIn(block.id, block.text, search),
                                            matchTicket = matchTicket,
                                            matchRanges = matchRanges,
                                            virtualizeEnabled = virtualizeLargeOutput,
                                            previewLines = previewLines,
                                            jumpToBottom = jumpToBottom,
                                            glideFrom = { pieceHeights.remove(block.id)?.values?.sum() },
                                            onToggle = { toggleKeepingTop(block.id) },
                                            onCopy = onCopyOutput,
                                        )
                                    }
                                }
                                is DisplayItem.Chunk -> if (item.sent && !raw) {
                                    val blockAt = if (item.blockId == currentMatchId) currentAtIn(item.blockId, item.text, search) else -1
                                    SentPiece(
                                        piece = item,
                                        maxWidth = maxBubbleWidth,
                                        query = search?.query,
                                        blockAt = blockAt,
                                        currentMatch = item.blockId == currentMatchId,
                                        matchTicket = matchTicket,
                                        onToggle = { toggleKeepingTop(item.blockId) },
                                        onCopy = { onCopyCommand(item.text) },
                                        onSelectText = { onSelectCommandText(item.text) },
                                        onFavorite = onAddToFavorites?.let { add -> { add(item.text) } },
                                    )
                                } else {
                                    // Huge fully-expanded block split into outer items — true virtualization
                                    // No inner scroll, no label, fully visible but composed only when on screen.
                                    Column(
                                        Modifier
                                            .fillMaxWidth()
                                            .onSizeChanged { pieceHeights.getOrPut(item.blockId) { HashMap() }[item.chunkIndex] = it.height }
                                            .background(
                                                if (item.blockId == currentMatchId) MaterialTheme.colorScheme.primary.copy(alpha = Ui.highlightAlpha)
                                                else androidx.compose.ui.graphics.Color.Transparent
                                            )
                                            .padding(horizontal = Ui.outputPaddingH, vertical = if (item.isFirst) Ui.headerPaddingV else 0.dp)
                                    ) {
                                        if (!raw && item.isFirst && item.exitCode != null && item.exitCode != 0) {
                                            Text(
                                                text = stringResource(R.string.exit_code, item.exitCode),
                                                color = MaterialTheme.colorScheme.error,
                                                style = MaterialTheme.typography.labelSmall,
                                                modifier = Modifier.padding(bottom = Ui.keyRowPaddingV),
                                            )
                                        }
                                        val blockAt = if (item.blockId == currentMatchId) currentAtIn(item.blockId, item.text, search) else -1
                                        val chunkAt = (blockAt - item.start).takeIf { blockAt >= 0 && it in 0 until item.chunk.length } ?: -1
                                        val reveal = rememberMatchReveal(chunkAt, matchTicket)
                                        ClearableSelection {
                                            Text(
                                                text = remember(item.chunk, search?.query, blockAt) {
                                                    item.chunk.withMatchRanges(matchRanges.of(item.blockId, item.text), item.start, blockAt)
                                                },
                                                style = codeStyle(),
                                                color = MaterialTheme.colorScheme.onBackground,
                                                onTextLayout = reveal::laidOut,
                                                modifier = Modifier
                                                    .fillMaxWidth()
                                                    .bringIntoViewRequester(reveal.requester),
                                            )
                                        }
                                        if (!raw && item.isLast) {
                                            OutputFooter(
                                                expandable = true,
                                                collapsed = false,
                                                onCopy = { onCopyOutput(item.text.trimCommand()) },
                                                onToggle = { toggleKeepingTop(item.blockId) },
                                            )
                                        }
                                    }
                                }
                            }
                        }
                    }
                    // The circle at the top while there is more above; the list being laid out from the
                    // bottom up, the last item is the topmost.
                    if (hasEarlier) {
                        item(key = EARLIER_KEY) {
                            Box(Modifier.fillMaxWidth().padding(vertical = Ui.spaceM), contentAlignment = Alignment.Center) {
                                androidx.compose.material3.CircularProgressIndicator(
                                    modifier = Modifier.size(EARLIER_SPINNER),
                                    strokeWidth = 2.dp,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                )
                            }
                        }
                    } else {
                        // The very top: something above the oldest message for a message opened or
                        // folded at the top to be held by (see keepTop).
                        item(key = TOP_EDGE_KEY) { Box(Modifier.fillMaxWidth().height(1.dp)) }
                    }
                }
            }

        }
    }
}

/** How long the chat's size must stand before the shell is told of it. */
private const val AREA_SETTLE_MS = 150L

/** The circle shown above the chat while earlier history is there to read. */
internal const val EARLIER_KEY = "earlier-history"
internal val EARLIER_SPINNER = 22.dp

/** How many items before the top of what is shown the stretch above it starts being read. */
internal const val EARLIER_AHEAD = 4

/** Grows by one each time a tap lets go of the transcript's selections; see [ClearableSelection]. */
internal val LocalSelectionEpoch = compositionLocalOf { 0 }

/** A selection area that a tap anywhere on the transcript clears, not only one on itself. */
@Composable
internal fun ClearableSelection(content: @Composable () -> Unit) {
    key(LocalSelectionEpoch.current) { SelectionContainer(content = content) }
}

/** One block of the raw stream: its text as the shell put it, with nothing around it. */
@Composable
private fun RawText(text: String, query: String?) {
    if (text.isEmpty()) return
    ClearableSelection {
        Text(
            text = remember(text, query) { AnnotatedString(text).withSearchHighlights(query) },
            style = codeStyle(),
            color = MaterialTheme.colorScheme.onBackground,
            modifier = Modifier.fillMaxWidth().padding(horizontal = Ui.outputPaddingH),
        )
    }
}

@Composable
internal fun BlinkingCursor() {
    val transition = rememberInfiniteTransition(label = "cursor")
    val alpha = transition.animateFloat(
        initialValue = 1f,
        targetValue = 0.1f,
        animationSpec = infiniteRepeatable(
            tween(600, easing = LinearEasing),
            RepeatMode.Reverse,
        ),
        label = "cursorAlpha",
    )
    Text(
        text = "▊",
        style = codeStyle(),
        color = MaterialTheme.colorScheme.primary,
        modifier = Modifier
            // Read while drawing, so the blink repaints without recomposing.
            .graphicsLayer { this.alpha = alpha.value }
            .padding(top = Ui.keyRowPaddingV),
    )
}

/** Fades the last [height] of the content out to transparent: what is behind shows through, untouched. */
internal fun Modifier.fadeOutBottom(height: Dp): Modifier =
    graphicsLayer { compositingStrategy = CompositingStrategy.Offscreen }
        .drawWithContent {
            drawContent()
            val fade = height.toPx().coerceAtMost(size.height)
            val top = size.height - fade
            drawRect(
                brush = Brush.verticalGradient(listOf(Color.Black, Color.Transparent), startY = top, endY = size.height),
                topLeft = Offset(0f, top),
                size = Size(size.width, fade),
                blendMode = BlendMode.DstIn,
            )
        }


/** How strongly a held message is washed with its own ink. */
internal const val BUBBLE_PRESS_ALPHA = 0.18f

/** Padding whose bottom is read each time the list is laid out, not fixed when it is composed. */
internal class LivePadding(private val top: Dp, private val bottom: () -> Dp) : PaddingValues {
    override fun calculateLeftPadding(layoutDirection: LayoutDirection): Dp = 0.dp
    override fun calculateRightPadding(layoutDirection: LayoutDirection): Dp = 0.dp
    override fun calculateTopPadding(): Dp = top
    override fun calculateBottomPadding(): Dp = bottom()
}

/** The newest item at the end of the chat; counts the ones that come in while the chat is followed. */
internal class Arrival {
    private var seen = false
    private var lastKey: Any? = null
    /** Arrivals so far; each new one starts the glide again. */
    var count by mutableIntStateOf(0)
        private set

    /**
     * Notes the newest item. A new one at the end of the chat is an arrival: true when the chat is
     * followed (it glides to it), false when it is not; null when nothing new came. What the chat
     * holds when it is first shown is not new.
     */
    fun note(newestKey: Any?, following: Boolean): Boolean? {
        // Nothing laid out yet (the list still being built): not a first sight either.
        if (newestKey == null) return null
        if (seen && newestKey == lastKey) return null
        val first = !seen
        seen = true
        lastKey = newestKey
        if (first || newestKey == null) return null
        if (!following) return false
        count++
        return true
    }
}

/**
 * Brings the chat to its very end, the newest item's end above the composer, from where the layout
 * that first has a new item put it: below its place, by the new item's height. That distance is
 * read on the first step, from the layout before it; each [step] then sets the list that much less
 * below its end, by the progress given (0 to 1). Stepped in a frame's animation callback, it moves
 * the list in that frame's layout. A finger on the list ([held]) stops it where it is.
 */
internal class ChatRise(
    private val list: LazyListState,
    val arrival: Int,
    val flying: Boolean,
    private val held: () -> Boolean,
) {
    private var from = -1
    private var stopped = false

    /** The step, as the flight calls it on each of its frames. */
    val beat: (Float) -> Unit = { step(it) }

    fun step(progress: Float) {
        if (stopped || held()) {
            stopped = true
            return
        }
        if (from < 0) {
            val newest = list.layoutInfo.visibleItemsInfo.firstOrNull { it.index == 0 }
            // Too far below to measure: straight to the end.
            from = if (newest == null) 0 else (-newest.offset).coerceAtLeast(0)
        }
        list.requestScrollToItem(0, (from * (1f - progress)).roundToInt())
    }
}

/** A message opened or folded by hand: the item above it, and where it was, to hold it there. */
private class KeptTop(
    val blockId: String,
    val wasOpen: Boolean,
    val items: Int,
    /** The item above the message; [TOP_EDGE_KEY] for the topmost item, whichever it is. */
    val aboveKey: Any,
    /** Where the message's top was, up from the list's bottom: where the item above is held. */
    val top: Int,
)

/** The item above a message just opened or folded by hand, and where it is held: its bottom, up from the list's bottom. */
private class HeldTop(val key: Any, val top: Int)

/** How long the item above a message opened or folded by hand is held where it was put. */
private const val HOLD_TOP_MS = 400L

/** The item at the very top of the chat, above its oldest message, when no history is left to read. */
private const val TOP_EDGE_KEY = "top-edge"

/** Whether the item shows (all or a piece of) the block [blockId]. */
private fun DisplayItem.holds(blockId: String): Boolean = when (this) {
    is DisplayItem.Block -> view.block.id == blockId
    is DisplayItem.Chunk -> this.blockId == blockId
}

/** How long a search jump waits for the list to have the block it goes to. */
private const val SEARCH_ITEM_WAIT_MS = 2_000L

/** Whether the item shows its block open: a piece of it, or the block itself unfolded. */
private fun DisplayItem.isOpen(raw: Boolean): Boolean = raw || when (this) {
    is DisplayItem.Block -> !view.collapsed
    is DisplayItem.Chunk -> true
}

/**
 * Waits, a frame at a time, until the item [key] keeps its height and the list stands still for a
 * few frames in a row (a message just opened has stopped growing), or for [SETTLE_WAIT_MS] at most.
 */
private suspend fun LazyListState.awaitSettled(key: Any) {
    kotlinx.coroutines.withTimeoutOrNull(SETTLE_WAIT_MS) {
        var last = Int.MIN_VALUE
        var still = 0
        while (still < SETTLE_FRAMES) {
            withFrameNanos { }
            val size = layoutInfo.visibleItemsInfo.firstOrNull { it.key == key }?.size ?: -1
            if (size == last && !isScrollInProgress) still++ else still = 0
            last = size
        }
    }
}

private const val SETTLE_WAIT_MS = 1_500L
private const val SETTLE_FRAMES = 3

/** The block an item shows, whole or a piece of it. */
internal fun blockIdOf(item: DisplayItem): String = when (item) {
    is DisplayItem.Block -> item.view.block.id
    is DisplayItem.Chunk -> item.blockId
}

/** The key an item has in the list. */
internal fun listKeyOf(item: DisplayItem): Any = when (item) {
    is DisplayItem.Block -> item.view.block.id
    is DisplayItem.Chunk -> "${item.blockId}-chunk-${item.chunkIndex}"
}

/** Where a chat was left: the key of the item at the bottom of the room, how far into it, or at the end. */
internal class SavedScroll(val key: Any?, val offset: Int, val atEnd: Boolean)

/**
 * What the chat remembers while it is not on screen (settings or the favorites over it, another chat
 * shown): where each chat was scrolled, and the list last built for the chat shown, so coming back
 * shows it at once, where it was, instead of at the end after a frame of nothing.
 */
internal val LocalTranscriptMemory = staticCompositionLocalOf<TranscriptMemory?> { null }

internal class TranscriptMemory {
    private val scrolls = HashMap<Long, SavedScroll>()
    private var itemsSession = -1L
    private var items: List<DisplayItem>? = null

    fun scrollFor(sessionId: Long): SavedScroll? = scrolls[sessionId]

    fun keepScroll(sessionId: Long, scroll: SavedScroll) {
        scrolls[sessionId] = scroll
    }

    fun itemsFor(sessionId: Long): List<DisplayItem>? = items.takeIf { itemsSession == sessionId }

    /** Only the chat shown is kept: the lists of huge outputs are large. */
    fun keepItems(sessionId: Long, built: List<DisplayItem>) {
        itemsSession = sessionId
        items = built
    }
}

/** A block's pieces as last cut, with what they were cut from, to tell when they still hold. */
internal class CutBlock(val styled: Any?, val exitCode: Int?, val size: Int, val pieces: List<DisplayItem.Chunk>, val text: String? = null)

/** A huge message sent, cut into pieces of about [size] characters. */
internal fun cutSentIntoPieces(block: CommandBlock, size: Int): List<DisplayItem.Chunk> {
    val starts = ArrayList<Int>()
    val chunks = chunkAnnotated(AnnotatedString(block.text), size, starts)
    return chunks.mapIndexed { idx, chunk ->
        DisplayItem.Chunk(block.id, chunk, starts[idx], idx, idx == 0, idx == chunks.lastIndex, null, block.text, sent = true)
    }
}

/** Past this many characters a message sent is opened in pieces, never as one text. */
internal const val SENT_PIECES_CHARS = 20_000

/** A long output cut into screen-sized pieces, each its own list item; none for a short one. */
internal fun cutIntoPieces(block: OutputBlock, size: Int): List<DisplayItem.Chunk> {
    val plain = block.text.trimCommand()
    val lineCount = plain.count { it == '\n' } + 1
    val isHuge = lineCount > Ui.hugeLinesThreshold || plain.length > Ui.hugeCharsThreshold
    if (!isHuge) return emptyList()
    val annotated = block.styled.trimTrailingNewlines().toAnnotated()
    val starts = ArrayList<Int>()
    val chunks = chunkAnnotated(annotated, size, starts)
    return chunks.mapIndexed { idx, chunk ->
        DisplayItem.Chunk(block.id, chunk, starts[idx], idx, idx == 0, idx == chunks.lastIndex, block.exitCode, block.text)
    }
}
