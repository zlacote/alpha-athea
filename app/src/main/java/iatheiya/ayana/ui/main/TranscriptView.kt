package iatheiya.ayana.ui.main

import androidx.compose.material3.LocalContentColor
import iatheiya.ayana.ui.common.DoneFlashIcon
import iatheiya.ayana.ui.common.rememberDoneFlash
import iatheiya.ayana.ui.common.showing
import iatheiya.ayana.ui.common.foldGlide
import iatheiya.ayana.ui.common.FoldFollow
import iatheiya.ayana.ui.common.LocalFoldFollow
import iatheiya.ayana.ui.common.pressWash
import androidx.compose.material3.ButtonDefaults
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.foundation.interaction.collectIsPressedAsState
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.key
import androidx.compose.runtime.compositionLocalOf
import androidx.compose.runtime.CompositionLocalProvider
import iatheiya.ayana.ui.common.rememberShimmerCycle
import iatheiya.ayana.ui.common.sweptWithIconColours
import iatheiya.ayana.ui.common.COLOUR_CYCLE_NANOS
import kotlin.math.abs
import kotlin.math.sin
import kotlin.math.cos
import kotlin.math.PI
import androidx.compose.runtime.withFrameNanos
import androidx.compose.ui.graphics.lerp
import androidx.compose.ui.graphics.Shadow
import androidx.compose.ui.text.TextStyle
import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.RepeatMode
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.infiniteRepeatable
import androidx.compose.animation.core.rememberInfiniteTransition
import androidx.compose.animation.core.tween
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.gestures.calculateZoom
import androidx.compose.foundation.gestures.animateScrollBy
import androidx.compose.foundation.gestures.scrollBy
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.interaction.collectIsDraggedAsState
import androidx.compose.foundation.lazy.LazyListState
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ContentCopy
import androidx.compose.material.icons.filled.KeyboardArrowDown
import androidx.compose.material.icons.filled.Star
import androidx.compose.material.icons.filled.TextFields
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.runtime.LaunchedEffect
import kotlinx.coroutines.delay
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.runtime.snapshotFlow
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.rotate
import androidx.compose.ui.draw.drawWithContent
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.layout.boundsInRoot
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.BlendMode
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.TileMode
import androidx.compose.ui.graphics.CompositingStrategy
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.text.SpanStyle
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
import iatheiya.ayana.ui.common.ContextMenuRequest
import iatheiya.ayana.ui.common.PressPoint
import iatheiya.ayana.ui.common.remembersPress
import iatheiya.ayana.ui.common.LocalContextMenu
import iatheiya.ayana.ui.theme.AccentColor
import iatheiya.ayana.ui.theme.contentOn
import iatheiya.ayana.ui.theme.HighlightColor
import iatheiya.ayana.ui.theme.OnHighlightColor
import iatheiya.ayana.ui.theme.Ui
import iatheiya.ayana.ui.theme.codeStyle
import iatheiya.ayana.ui.theme.glass
import iatheiya.ayana.ui.text.toAnnotated
import iatheiya.ayana.ui.theme.messageStyle
import iatheiya.ayana.util.trimCommand
import kotlinx.coroutines.flow.Flow
import androidx.compose.foundation.relocation.BringIntoViewRequester
import androidx.compose.foundation.relocation.bringIntoViewRequester
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.ui.text.TextLayoutResult
import kotlinx.coroutines.flow.filterNotNull
import kotlinx.coroutines.flow.first

/** Share of the viewport one page key scrolls. */
private const val PAGE_FRACTION = 0.85f

/** How far a pinch must scale before the font moves one step, so a slow pinch still lands. */
private const val ZOOM_STEP_IN = 1.08f
private const val ZOOM_STEP_OUT = 1f / ZOOM_STEP_IN

/**
 * Two-finger pinch anywhere on the transcript, over bubbles and output alike. It listens on the
 * initial pass, before the children: a bubble's long-press handler would otherwise swallow the
 * fingers. Only gestures with two or more pointers are taken; single taps and scrolls pass through.
 */
private fun Modifier.pinchToZoom(onZoom: (Float) -> Unit): Modifier = pointerInput(onZoom) {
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
                val layout = measurer.measure(AnnotatedString("M"), cellStyle)
                val cols = (constraints.maxWidth / layout.size.width.coerceAtLeast(1))
                    .coerceAtLeast(1)
                val rows = (constraints.maxHeight / layout.size.height.coerceAtLeast(1))
                    .coerceAtLeast(1)
                onAreaResized(rows, cols)
            }

            // An empty chat greets the same way in either view.
            if (session.blocks.isEmpty() && session.rawText.isBlank()) {
                EmptyGreeting(animated = greetingAnimated, modifier = Modifier.align(Alignment.Center))
                return@BoxWithConstraints
            }

            if (session.rawStream) {
                // Cap raw view rendering: the full text lives in the journal.
                val rawCapped = session.rawText.takeLast(10_000)
                RawStreamView(
                    text = rawCapped,
                    query = search?.query,
                    topPadding = contentTopPadding + Ui.contentPaddingV,
                    bottomPadding = contentBottomPadding,
                    modifier = Modifier.fillMaxSize(),
                )
                return@BoxWithConstraints
            }

            val memory = LocalTranscriptMemory.current ?: remember { TranscriptMemory() }
            val listState = rememberLazyListState()
            val matchTicket = remember { MatchTicket() }
            // Where the search's matches are in each block, found once per search for the whole
            // block: a block shown in pieces marks a match that runs over the cut between two.
            val matchRanges = remember(search?.query) { MatchRanges(search?.query) }
            val views = session.blocks
            // Viewport-adaptive chunk size: one screen of text, so each chunk fits viewport and scrollToItem(last) is truly very end.
            val viewportChunkSize = remember(constraints.maxHeight, constraints.maxWidth, cellStyle) {
                val charLayout = measurer.measure(AnnotatedString("M"), cellStyle)
                val rows = (constraints.maxHeight / charLayout.size.height.coerceAtLeast(1)).coerceAtLeast(20)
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
            LaunchedEffect(views, viewportChunkSize, virtualizeLargeOutput) {
                val out = kotlinx.coroutines.withContext(kotlinx.coroutines.Dispatchers.Default) {
                    val list = mutableListOf<DisplayItem>()
                    for (view in views) {
                        val block = view.block
                        if (block is OutputBlock && !view.collapsed && !virtualizeLargeOutput) {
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
            // The list built in the background lags the session by a frame or two. Blocks it has not
            // seen yet (a command just sent, its answer just begun, both small) are shown as they
            // are at once, so a sent message is in the list in the same frame the composer clears.
            val displayItems = remember(builtItems, views) {
                val builtNow = builtItems ?: return@remember emptyList()
                val built = builtNow.mapTo(HashSet()) { item ->
                    when (item) {
                        is DisplayItem.Block -> item.view.block.id
                        is DisplayItem.Chunk -> item.blockId
                    }
                }
                val fresh = views.filter { it.block.id !in built }
                if (fresh.isEmpty()) builtNow else builtNow + fresh.map { DisplayItem.Block(it) }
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
            // A new message, while at the end, comes in as in a messenger: the whole chat, the new
            // message with it, rises as one piece by the new message's height. That is a real
            // scroll, not a picture of one. The list keeps the messages where they were in the
            // layout that first has the new one (it holds its place by the item's key), so the new
            // message is laid out just below the old end, under the composer; then the list glides
            // to its very end. Nothing jumps first: a jump (scrollToItem) would also reset the
            // list's item animations, which is what made the old messages leap up before the new
            // one caught up with them.
            // A command just sent from the composer flies out of it on the same glide.
            val newest = listItems.firstOrNull()
            val newestKey = newest?.let(::listKeyOf)
            val arrival = remember(session.id) { Arrival() }
            val flight = LocalMessageFlight.current
            when (arrival.note(newestKey, stickToBottom)) {
                // Only from the very end: the flight lands just above the composer.
                true -> if (newest is DisplayItem.Block && newest.view.block is CommandBlock && !listState.canScrollBackward) {
                    flight?.board(newestKey!!)
                } else {
                    flight?.cancelTakeoff()
                }
                false -> flight?.cancelTakeoff()
                null -> {}
            }
            LaunchedEffect(arrival.count) {
                if (arrival.count == 0) return@LaunchedEffect
                listState.glideToEnd()
            }

            // Search navigation: open the block, bring its item (the chunk holding the match, in a
            // huge output) on screen, then let the text holding the match scroll it into view.
            val itemsNow by rememberUpdatedState(displayItems)
            val viewsNow by rememberUpdatedState(views)
            val queryNow by rememberUpdatedState(search?.query)
            LaunchedEffect(session.id) {
                scrollRequests.collect { hit ->
                    onRevealBlock(hit.blockId)
                    val items = itemsNow
                    val text = viewsNow.firstOrNull { it.block.id == hit.blockId }?.block?.searchText()
                    val at = if (text != null) matchStart(text, queryNow, hit.occurrence) else -1
                    var target = -1
                    items.forEachIndexed { i, item ->
                        when (item) {
                            is DisplayItem.Block -> if (item.view.block.id == hit.blockId) target = i
                            is DisplayItem.Chunk -> if (item.blockId == hit.blockId && (target < 0 || item.start <= at)) target = i
                        }
                    }
                    if (target < 0) return@collect
                    val listIndex = items.size - 1 - target
                    if (listState.layoutInfo.visibleItemsInfo.none { it.index == listIndex }) {
                        try { listState.animateScrollToItem(listIndex) } catch (_: Exception) {}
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
                    if (!listState.canScrollBackward) return@collect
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
                snapshotFlow { listState.canScrollBackward }.collect { onJumpAvailableChange(it) }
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
                        Box(Modifier.flyingItem(flight, listKeyOf(item))) {
                            when (item) {
                                is DisplayItem.Block -> {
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
                                            onToggle = { onToggleBlock(block.id) },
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
                                            onToggle = { onToggleBlock(block.id) },
                                            onCopy = onCopyOutput,
                                        )
                                    }
                                }
                                is DisplayItem.Chunk -> {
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
                                        if (item.isFirst && item.exitCode != null && item.exitCode != 0) {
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
                                        if (item.isLast) {
                                            OutputFooter(
                                                expandable = true,
                                                collapsed = false,
                                                onCopy = { onCopyOutput(item.text.trimCommand()) },
                                                onToggle = { onToggleBlock(item.blockId) },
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
                    }
                }
            }

        }
    }
}

/** The circle shown above the chat while earlier history is there to read. */
private const val EARLIER_KEY = "earlier-history"
private val EARLIER_SPINNER = 22.dp

/** How many items before the top of what is shown the stretch above it starts being read. */
private const val EARLIER_AHEAD = 4

/** Grows by one each time a tap lets go of the transcript's selections; see [ClearableSelection]. */
private val LocalSelectionEpoch = compositionLocalOf { 0 }

/** A selection area that a tap anywhere on the transcript clears, not only one on itself. */
@Composable
private fun ClearableSelection(content: @Composable () -> Unit) {
    key(LocalSelectionEpoch.current) { SelectionContainer(content = content) }
}

@Composable
private fun EmptyGreeting(animated: Boolean, modifier: Modifier = Modifier) {
    Column(
        modifier = modifier.padding(horizontal = 32.dp),
        horizontalAlignment = Alignment.CenterHorizontally,
    ) {
        ShimmeringName(stringResource(R.string.greeting_title), MaterialTheme.typography.headlineSmall, animated)
        Spacer(Modifier.height(8.dp))
        Text(
            text = stringResource(R.string.greeting_hint),
            style = MaterialTheme.typography.bodyMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
}

/**
 * The name in the icon's colours, sweeping across it from left to right in bands that lean like
 * a backslash, brightening and dimming as they go, with a faint glow around it. With [animated]
 * off it is the plain white name, nothing more.
 */
@Composable
private fun ShimmeringName(text: String, style: TextStyle, animated: Boolean) {
    if (!animated) {
        Text(text = text, style = style, color = Color.White)
        return
    }
    val shade = rememberShimmerCycle()
    val colours = rememberShimmerCycle(cycleNanos = COLOUR_CYCLE_NANOS)
    // Two layers of the same text: the glow behind, on its own, so the colours never fill it; and
    // over it the letters, filled with the colours.
    Box(contentAlignment = Alignment.Center) {
        Text(
            text = text,
            style = style.copy(shadow = Shadow(color = NAME_GLOW, blurRadius = NAME_GLOW_BLUR)),
            color = Color.Transparent,
        )
        Text(
            text = text,
            style = style,
            color = Color.White,
            modifier = Modifier.sweptWithIconColours(colours = colours, shade = shade),
        )
    }
}

private const val NAME_GLOW_BLUR = 20f
private val NAME_GLOW = Color(0x66B9A0FF)

@OptIn(ExperimentalFoundationApi::class)
@Composable
private fun CommandBubble(
    block: CommandBlock,
    collapsed: Boolean,
    maxWidth: Dp,
    previewLines: Int,
    currentMatch: Boolean,
    /** Where the search match being shown starts in this message; -1 when it is elsewhere. */
    currentAt: Int,
    matchTicket: MatchTicket,
    /** Large output inside scroll: a long expanded message scrolls inside a bounded box too. */
    scrollInside: Boolean,
    /** The search text, highlighted in the message like in the outputs. */
    query: String?,
    onToggle: () -> Unit,
    onCopy: () -> Unit,
    onSelectText: () -> Unit,
    onFavorite: (() -> Unit)?,
) {
    val bubbleStyle = messageStyle()
    // Sent messages wear the accent colour (softened, as everywhere) when one is chosen; without
    // one they are glass.
    val bubbleFill = AccentColor.shown
    val bubbleText = bubbleFill?.let(::contentOn) ?: MaterialTheme.colorScheme.onSecondaryContainer
    val contextMenu = LocalContextMenu.current
    // Read here: the menu's items are composed in the screen's menu layer, not in this bubble.
    val copyLabel = stringResource(R.string.copy)
    val selectLabel = stringResource(R.string.select_text)
    val favoriteLabel = stringResource(R.string.add_to_favorites)
    var bubbleBounds by remember { mutableStateOf(Rect.Zero) }
    val pressPoint = remember { PressPoint() }
    // A fold made by hand keeps the top in place and moves the bottom; one Ayana makes itself (the
    // previous answer folding as a new command goes out) glides with the send (see foldGlide).
    var foldByHand by remember { mutableStateOf(false) }
    val toggle = {
        foldByHand = true
        onToggle()
    }
    val pressSource = remember { MutableInteractionSource() }
    val pressed by pressSource.collectIsPressedAsState()
    val pressWashAlpha by animateFloatAsState(if (pressed) BUBBLE_PRESS_ALPHA else 0f, tween(120), label = "bubblePress")
    // Long is counted in the lines the message takes on screen, not in its line breaks: one long
    // paragraph without a break wraps into many lines and must fold and scroll like any other.
    val measurer = rememberTextMeasurer()
    val density = LocalDensity.current
    val textWidthPx = with(density) { (maxWidth - Ui.bubblePaddingH * 2).roundToPx() }.coerceAtLeast(1)
    val shownLines = remember(block.text, bubbleStyle, textWidthPx) {
        measurer.measure(
            AnnotatedString(block.text),
            bubbleStyle,
            constraints = androidx.compose.ui.unit.Constraints(maxWidth = textWidthPx),
        ).lineCount
    }
    val collapsible = shownLines > previewLines
    val text = remember(block.text, query, currentAt) { AnnotatedString(block.text).withSearchHighlights(query, currentAt) }
    val reveal = rememberMatchReveal(currentAt, matchTicket)
    // Sent from the composer, the message flies out of it: its words stay where they stood in the
    // field and the bubble fills in around them, then it rises to its place (see MessageFlight).
    val flight = LocalMessageFlight.current
    val textInset = with(density) { Offset(Ui.bubblePaddingH.toPx(), Ui.bubblePaddingTop.toPx()) }

    Row(
        Modifier
            .fillMaxWidth()
            .padding(horizontal = Ui.outputPaddingH, vertical = Ui.headerPaddingV),
        horizontalArrangement = Arrangement.End,
    ) {
        Surface(
            shape = Ui.bubbleShape,
            color = Color.Transparent,
            border = if (currentMatch) {
                BorderStroke(1.dp, MaterialTheme.colorScheme.primary)
            } else {
                null
            },
            modifier = Modifier
                .widthIn(max = maxWidth)
                .onGloballyPositioned { bubbleBounds = it.boundsInRoot() }
                .flyingBubble(flight, block.id, textInset)
                // Clipped first, so the press shows in the bubble's own round shape, not as a
                // square around it.
                .clip(Ui.bubbleShape)
                .remembersPress(pressPoint)
                .combinedClickable(
                    interactionSource = pressSource,
                    // The press is shown by the wash below, in the bubble's own ink.
                    indication = null,
                    // Tapping the bubble body is reserved for text
                    // selection; expand/collapse lives on the chevrons.
                    onClick = {},
                    onLongClick = {
                        contextMenu?.show(
                            ContextMenuRequest(bubbleBounds, pressPoint.inRoot) {
                                item(icon = Icons.Default.ContentCopy, text = copyLabel) { onCopy() }
                                item(icon = Icons.Default.TextFields, text = selectLabel) { onSelectText() }
                                if (onFavorite != null) item(icon = Icons.Default.Star, text = favoriteLabel) { onFavorite() }
                            },
                        )
                    },
                )
                // Held, the bubble is washed with its own text colour: dark on a light accent,
                // light on a dark one, so the press shows on any colour the bubble wears.
                .drawWithContent {
                    drawContent()
                    if (pressWashAlpha > 0f) drawRect(bubbleText.copy(alpha = pressWashAlpha))
                },
        ) {
            Box {
                // The bubble's fill under its words, apart from them, so a flying message can fill in
                // around words that are already there.
                Box(
                    Modifier
                        .matchParentSize()
                        .graphicsLayer { alpha = if (flight != null && flight.key == block.id) flight.bubbleAlpha else 1f }
                        .then(
                            if (bubbleFill != null) {
                                Modifier.clip(Ui.bubbleShape).background(bubbleFill)
                            } else {
                                Modifier.glass(Ui.bubbleShape)
                            },
                        ),
                )
                // Folding and opening glide, instead of the bubble snapping to its new height.
                Column(
                    Modifier
                        .foldGlide(collapsed, foldByHand) { foldByHand = false }
                        .padding(start = Ui.bubblePaddingH, end = Ui.bubblePaddingH, top = Ui.bubblePaddingTop, bottom = Ui.bubblePaddingBottom),
                ) {
                    if (collapsed && collapsible) {
                        // The tail fades out to transparent, so it sinks into whatever the bubble is
                        // (a tinted glass, a wallpaper behind it) instead of under a painted black band.
                        Text(
                            text = text,
                            style = bubbleStyle,
                            color = bubbleText,
                            maxLines = previewLines,
                            overflow = androidx.compose.ui.text.style.TextOverflow.Clip,
                            modifier = Modifier.fadeOutBottom(Ui.tailFadeHeight),
                        )
                        Icon(
                            Icons.Default.KeyboardArrowDown,
                            contentDescription = stringResource(R.string.cd_expand_editor),
                            // The same ink as the message, so it reads on any accent the bubble wears.
                            tint = bubbleText.copy(alpha = Ui.chevronAlphaCollapsedPreview),
                            modifier = Modifier
                                .align(Alignment.CenterHorizontally)
                                .padding(top = Ui.keyRowPaddingV)
                                .size(Ui.chevronExpandSize)
                                .clickable(onClick = toggle),
                        )
                    } else {
                        if (scrollInside && shownLines > Ui.hugeLinesThreshold) {
                            // The same bound as a large output: the message scrolls inside it.
                            val screenHeight = androidx.compose.ui.platform.LocalConfiguration.current.screenHeightDp.dp
                            Box(
                                Modifier
                                    .heightIn(max = screenHeight * Ui.virtualizedMaxFraction)
                                    .verticalScroll(rememberScrollState()),
                            ) {
                                Text(
                                    text = text,
                                    style = bubbleStyle,
                                    color = bubbleText,
                                    onTextLayout = reveal::laidOut,
                                    modifier = Modifier.bringIntoViewRequester(reveal.requester),
                                )
                            }
                        } else {
                            Text(
                                text = text,
                                style = bubbleStyle,
                                color = bubbleText,
                                onTextLayout = reveal::laidOut,
                                modifier = Modifier.bringIntoViewRequester(reveal.requester),
                            )
                        }
                        if (collapsible) {
                            // Calm collapse affordance at the tail, mirroring
                            // the expand chevron of the collapsed preview.
                            Icon(
                                Icons.Default.KeyboardArrowDown,
                                contentDescription = stringResource(R.string.cd_collapse),
                                tint = bubbleText
                                    .copy(alpha = Ui.chevronAlphaCollapsedPreview),
                                modifier = Modifier
                                    .align(Alignment.CenterHorizontally)
                                    .padding(top = Ui.keyRowPaddingV)
                                    .size(Ui.chevronExpandSize)
                                    .rotate(180f)
                                    .clickable(onClick = toggle),
                            )
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun OutputPanel(
    block: OutputBlock,
    collapsed: Boolean,
    query: String?,
    currentMatch: Boolean,
    /** Where the search match being shown starts in this output; -1 when it is elsewhere. */
    currentAt: Int,
    matchTicket: MatchTicket,
    matchRanges: MatchRanges,
    virtualizeEnabled: Boolean,
    previewLines: Int,
    jumpToBottom: Flow<Unit>,
    /** The height it had as separate pieces, when it was shown that way just before; read once. */
    glideFrom: () -> Int? = { null },
    onToggle: () -> Unit,
    onCopy: (String) -> Unit,
) {
    // A fold by hand keeps the top in place; the one Ayana makes as a command goes out glides with it.
    var foldByHand by remember { mutableStateOf(false) }
    val startHeight = remember { glideFrom() }
    val toggle = {
        foldByHand = true
        onToggle()
    }
    Column(
        Modifier
            .fillMaxWidth()
            // Folding and opening glide, instead of the panel snapping to its new height. Not
            // while it runs: there it grows with every line, and must keep up with the output.
            .then(
                if (block.running) {
                    Modifier
                } else {
                    Modifier.foldGlide(collapsed, foldByHand, startHeight) { foldByHand = false }
                },
            )
            .padding(horizontal = Ui.outputPaddingH, vertical = Ui.headerPaddingV)
            .then(
                if (currentMatch) {
                    Modifier.background(MaterialTheme.colorScheme.primary.copy(alpha = Ui.highlightAlpha))
                } else {
                    Modifier
                },
            ),
    ) {
        val code = block.exitCode
        if (!block.running && code != null && code != 0) {
            Text(
                text = stringResource(R.string.exit_code, code),
                color = MaterialTheme.colorScheme.error,
                style = MaterialTheme.typography.labelSmall,
                modifier = Modifier.padding(bottom = Ui.keyRowPaddingV),
            )
        }

        val plainText = if (block.running) block.text else block.text.trimCommand()
        // Trailing newlines are trimmed for display; running output keeps its tail as-is.
        val displayAnnotated = remember(block.styled, block.running) {
            (if (block.running) block.styled else block.styled.trimTrailingNewlines()).toAnnotated()
        }
        // Fast line count without allocating list (huge text 1.2M would allocate 20k strings)
        val lineCount = plainText.count { it == '\n' } + 1
        // Folds to the same number of lines as a message (Settings → Output).
        val collapsible = lineCount > previewLines && !block.running

        if (collapsed && collapsible) {
            // The first lines, as a message folds: what the answer starts with, the rest below the
            // fold. Cut from the shown text, so they keep their colours.
            val firstLines = remember(displayAnnotated, previewLines) {
                var end = -1
                repeat(previewLines) { end = displayAnnotated.text.indexOf('\n', end + 1).takeIf { it >= 0 } ?: displayAnnotated.length }
                displayAnnotated.subSequence(0, end.coerceIn(0, displayAnnotated.length))
            }
            // Fade at the bottom: suggests more content, tap to expand. The text itself fades out, so
            // a wallpaper behind it is not covered by a black band.
            Text(
                text = firstLines,
                style = codeStyle(),
                color = MaterialTheme.colorScheme.onBackground,
                modifier = Modifier.fadeOutBottom(Ui.fadeHeight),
            )
        } else if (virtualizeEnabled && lineCount > Ui.hugeLinesThreshold) {
            // Large output: internal scroll only when toggle on.
            VirtualizedOutput(
                annotated = displayAnnotated,
                ranges = matchRanges.of(block.id, block.text),
                currentAt = currentAt,
                matchTicket = matchTicket,
                jumpToBottom = jumpToBottom,
            )
            if (block.running) {
                BlinkingCursor()
            }
        } else {
            // Always chunk huge text to avoid Compose Text OOM, even when
            // virtualize toggle is off. Off = fully expanded Column (no inner
            // scroll, no label), on = bounded LazyColumn inside 50% box.
            // Huge text is split into chunks, one Text each.
            val isHuge = lineCount > Ui.hugeLinesThreshold || plainText.length > Ui.hugeCharsThreshold
            if (isHuge) {
                ChunkedExpanded(annotated = displayAnnotated, ranges = matchRanges.of(block.id, block.text), currentAt = currentAt)
            } else {
                val reveal = rememberMatchReveal(currentAt, matchTicket)
                ClearableSelection {
                    val annotated = remember(displayAnnotated, query, currentAt) { displayAnnotated.withSearchHighlights(query, currentAt) }
                    Text(
                        text = annotated,
                        style = codeStyle(),
                        color = MaterialTheme.colorScheme.onBackground,
                        onTextLayout = reveal::laidOut,
                        modifier = Modifier
                            .fillMaxWidth()
                            .bringIntoViewRequester(reveal.requester),
                    )
                }
            }
            if (block.running) {
                BlinkingCursor()
            }
        }
        if (!block.running) {
            OutputFooter(
                expandable = collapsible,
                collapsed = collapsed,
                onCopy = { onCopy(plainText) },
                onToggle = toggle,
            )
        }
    }
}

/**
 * The row under a finished output: copy on the left, the expand or collapse chevron centred.
 * Copy is a plain text button without an outline.
 */
@Composable
private fun OutputFooter(
    expandable: Boolean,
    collapsed: Boolean,
    onCopy: () -> Unit,
    onToggle: () -> Unit,
) {
    Box(
        Modifier
            .fillMaxWidth()
            .padding(top = Ui.keyRowPaddingV),
        contentAlignment = Alignment.Center,
    ) {
        // Its press shows as the same soft wash as the glass buttons', in its own rounded shape.
        val copySource = remember { MutableInteractionSource() }
        val copied = rememberDoneFlash()
        TextButton(
            onClick = {
                onCopy()
                copied.fire()
            },
            interactionSource = copySource,
            modifier = Modifier
                .align(Alignment.CenterStart)
                .clip(ButtonDefaults.textShape)
                .background(pressWash(copySource)),
        ) {
            DoneFlashIcon(
                Icons.Default.ContentCopy,
                flash = copied,
                contentDescription = null,
                tint = LocalContentColor.current,
                modifier = Modifier.size(16.dp),
            )
            Spacer(Modifier.width(6.dp))
            Text(
                stringResource(if (copied.showing) R.string.copied else R.string.copy),
                style = MaterialTheme.typography.labelMedium,
            )
        }
        if (expandable) {
            Icon(
                Icons.Default.KeyboardArrowDown,
                contentDescription = stringResource(if (collapsed) R.string.cd_expand_editor else R.string.cd_collapse),
                tint = MaterialTheme.colorScheme.onSurfaceVariant.copy(alpha = Ui.chevronAlpha),
                modifier = Modifier
                    .align(Alignment.Center)
                    .size(if (collapsed) Ui.chevronExpandSize else Ui.chevronCollapseSize)
                    .rotate(if (collapsed) 0f else 180f)
                    .clickable(onClick = onToggle),
            )
        }
    }
}

private fun chunkAnnotated(
    annotated: AnnotatedString,
    chunkSize: Int = Ui.chunkSize,
    /** Filled with where each chunk begins in [annotated], when given. */
    starts: MutableList<Int>? = null,
): List<AnnotatedString> {
    val total = annotated.text.length
    val list = mutableListOf<AnnotatedString>()
    var offset = 0
    while (offset < total) {
        val end = minOf(offset + chunkSize, total)
        val chunkEnd = if (end < total) {
            val nextNl = annotated.text.indexOf('\n', end)
            // Do not include trailing \n — separate Text items already provide line break,
            // including it would render an extra empty line at chunk boundary.
            if (nextNl != -1 && nextNl - offset < chunkSize + Ui.chunkSlack) nextNl else end
        } else end
        // Avoid empty chunks when nextNl == offset
        starts?.add(offset)
        if (chunkEnd == offset) {
            list.add(annotated.subSequence(offset, offset + 1))
            offset += 1
        } else {
            list.add(annotated.subSequence(offset, chunkEnd))
            offset = if (chunkEnd < total && annotated.text[chunkEnd] == '\n') chunkEnd + 1 else chunkEnd
        }
    }
    return list
}

/** Move to the actual end even when the final lazy-list item is very tall. */
private suspend fun LazyListState.scrollToEnd(lastIndex: Int) {
    scrollToItem(lastIndex)
    scrollRemainingToEnd()
}

/** How far the last item's end lies below the bottom of the list's room, or null when it is not on screen. */
private fun LazyListState.pastEnd(lastIndex: Int): Int? {
    val info = layoutInfo
    val last = info.visibleItemsInfo.lastOrNull()?.takeIf { it.index == lastIndex } ?: return null
    return last.offset + last.size - (info.viewportEndOffset - info.afterContentPadding)
}

/** How a glide to a new message moves: quickly at first, settling softly, with no overshoot. */
private val END_GLIDE = androidx.compose.animation.core.spring<Float>(stiffness = 500f)

/**
 * Glide to the actual end even when the final lazy-list item is very tall: to the item, then on
 * to its end in one more glide, rather than a jump.
 */
private suspend fun LazyListState.animateScrollToEnd(lastIndex: Int) {
    animateScrollToItem(lastIndex)
    val past = pastEnd(lastIndex)
    if (past != null && past > 0) animateScrollBy(past.toFloat(), END_GLIDE) else scrollRemainingToEnd()
}

/**
 * Finish a jump through a tall final item one viewport at a time.  Passing a
 * giant synthetic offset to [scrollBy] can create numerical instability in
 * the lazy-list measurement code, so use the measured viewport instead.
 */
private suspend fun LazyListState.scrollRemainingToEnd() {
    while (canScrollForward) {
        val viewportHeight =
            (layoutInfo.viewportEndOffset - layoutInfo.viewportStartOffset).toFloat()
        if (viewportHeight <= 0f || scrollBy(viewportHeight) <= 0f) return
    }
}

@Composable
private fun VirtualizedOutput(
    annotated: AnnotatedString,
    ranges: IntArray,
    currentAt: Int,
    matchTicket: MatchTicket,
    jumpToBottom: Flow<Unit>? = null,
) {
    // Inner viewport is 50% screen, so chunk is half of outer viewport-adaptive size. Cut into
    // pieces away from the main thread: a running output changes many times a second, and cutting
    // a long one on the main thread at each change showed as stutter. The first cut is made at once,
    // so the box never shows empty.
    var pieces by remember {
        val firstStarts = ArrayList<Int>()
        mutableStateOf(chunkAnnotated(annotated, Ui.chunkSize / 2, firstStarts) to firstStarts.toList())
    }
    LaunchedEffect(annotated) {
        val cut = kotlinx.coroutines.withContext(kotlinx.coroutines.Dispatchers.Default) {
            val cutStarts = ArrayList<Int>()
            chunkAnnotated(annotated, Ui.chunkSize / 2, cutStarts) to cutStarts.toList()
        }
        if (cut != pieces) pieces = cut
    }
    val chunks = pieces.first
    val starts = pieces.second
    val innerState = rememberLazyListState()
    // A search step to a match in here: the box scrolls to the piece that holds it, and that piece
    // brings the match's line into view (in the box, and the box in the chat).
    val pendingReveal = matchTicket.pending
    if (currentAt >= 0 && pendingReveal != 0L) {
        LaunchedEffect(currentAt, pendingReveal) {
            val piece = starts.indexOfLast { it <= currentAt }
            if (piece >= 0 && innerState.layoutInfo.visibleItemsInfo.none { it.index == piece }) {
                try { innerState.scrollToItem(piece) } catch (_: Exception) {}
            }
        }
    }
    // Do not pull a reader back to the end after they scroll inside a large
    // output block; follow only while they were at its actual bottom — 600ms idle required
    var stickToBottom by remember { mutableStateOf(true) }
    androidx.compose.runtime.LaunchedEffect(innerState) {
        snapshotFlow { (!innerState.canScrollForward) to innerState.isScrollInProgress }.collect { (atBottom, inProgress) ->
            if (!atBottom || inProgress) {
                stickToBottom = false
            } else {
                kotlinx.coroutines.delay(600)
                if (!innerState.canScrollForward && !innerState.isScrollInProgress) stickToBottom = true
            }
        }
    }
    // Inner virtualized list pinned to bottom — auto instant, jump slightly slower (animate)
    // Keyed on the text's length, not on the number of pieces: new lines usually land in the last
    // piece without adding one, and the box did not follow them.
    androidx.compose.runtime.LaunchedEffect(chunks.size, chunks.lastOrNull()?.length) {
        if (chunks.isNotEmpty() && stickToBottom) {
            try { innerState.scrollToEnd(chunks.size - 1) } catch (_: Exception) {}
        }
    }
    if (jumpToBottom != null) {
        androidx.compose.runtime.LaunchedEffect(jumpToBottom) {
            jumpToBottom.collect {
                if (chunks.isNotEmpty()) try { innerState.animateScrollToEnd(chunks.size - 1) } catch (_: Exception) {}
            }
        }
    }
    val screenHeight = androidx.compose.ui.platform.LocalConfiguration.current.screenHeightDp.dp
    val maxH = screenHeight * Ui.virtualizedMaxFraction
    Column(Modifier.fillMaxWidth()) {
        Box(
            Modifier
                .fillMaxWidth()
                .heightIn(max = maxH),
        ) {
            androidx.compose.foundation.lazy.LazyColumn(
                state = innerState,
                modifier = Modifier.fillMaxSize(),
            ) {
                items(chunks.size) { idx ->
                    val chunk = chunks[idx]
                    val start = starts.getOrElse(idx) { 0 }
                    val at = (currentAt - start).takeIf { currentAt >= 0 && it in 0 until chunk.length } ?: -1
                    // Inside a box with its own scroll: the box shows the match; the chat then
                    // shows the box, so the covered parts are left to it.
                    val reveal = rememberMatchReveal(at, matchTicket, insideBox = true)
                    ClearableSelection {
                        Text(
                            text = remember(chunk, ranges, currentAt) { chunk.withMatchRanges(ranges, start, currentAt) },
                            style = codeStyle(),
                            color = MaterialTheme.colorScheme.onBackground,
                            onTextLayout = reveal::laidOut,
                            modifier = Modifier
                                .fillMaxWidth()
                                .bringIntoViewRequester(reveal.requester),
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun ChunkedExpanded(annotated: AnnotatedString, ranges: IntArray, currentAt: Int) {
    // Same chunking but fully expanded (no inner scroll, no label)
    // Prevents single huge Text OOM while keeping default fully visible.
    val starts = remember(annotated) { ArrayList<Int>() }
    val chunks = remember(annotated) { starts.clear(); chunkAnnotated(annotated, starts = starts) }
    ClearableSelection {
        Column(Modifier.fillMaxWidth()) {
            chunks.forEachIndexed { idx, chunk ->
                val start = starts.getOrElse(idx) { 0 }
                Text(
                    text = remember(chunk, ranges, currentAt) { chunk.withMatchRanges(ranges, start, currentAt) },
                    style = codeStyle(),
                    color = MaterialTheme.colorScheme.onBackground,
                    modifier = Modifier.fillMaxWidth(),
                )
            }
        }
    }
}

/**
 * Marks every match of [query], as a browser's find does: all of them softly, and the one being
 * shown, starting at [current] (-1 for none here), in full.
 */
private fun AnnotatedString.withSearchHighlights(query: String?, current: Int = -1): AnnotatedString {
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
private fun matchRangesIn(text: String, query: String?): IntArray {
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
private class MatchRanges(private val query: String?) {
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
private fun AnnotatedString.withMatchRanges(ranges: IntArray, base: Int, current: Int): AnnotatedString {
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
private const val OTHER_MATCH_ALPHA = 0.4f

/** Where the [occurrence]-th match of [query] starts in [text], counted as the search counts; -1 if none. */
private fun matchStart(text: String, query: String?, occurrence: Int): Int {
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
private fun currentAtIn(blockId: String, text: String, search: SearchState?): Int {
    val hit = search?.current ?: return -1
    if (hit.blockId != blockId) return -1
    return matchStart(text, search.query, hit.occurrence)
}

private fun iatheiya.ayana.core.model.Block.searchText(): String = when (this) {
    is CommandBlock -> text
    is OutputBlock -> text
}

/**
 * A search step waiting to be shown: the text holding the match scrolls it into view once, then
 * the ticket is spent, so scrolling back to that text later does not pull the view to it again.
 */
private class MatchTicket {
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
private class MatchReveal {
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
private fun rememberMatchReveal(at: Int, ticket: MatchTicket, insideBox: Boolean = false): MatchReveal {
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
private const val REVEAL_SETTLE_NANOS = 700_000_000L

/** Lines kept in view above and below a match scrolled to. */
private const val MATCH_ROOM_LINES = 2f

@Composable
private fun RawStreamView(
    text: String,
    query: String?,
    topPadding: Dp,
    bottomPadding: Dp,
    modifier: Modifier = Modifier,
) {
    val scroll = rememberScrollState()
    // Follows the end only while the reader is there: once they scroll up, neither new text nor
    // the keyboard opening or closing pulls them back down.
    var following by remember { mutableStateOf(true) }
    val endSlop = with(LocalDensity.current) { RAW_END_SLOP.roundToPx() }
    LaunchedEffect(scroll) {
        snapshotFlow { scroll.isScrollInProgress }.collect { moving ->
            if (!moving) following = scroll.value >= scroll.maxValue - endSlop
        }
    }
    LaunchedEffect(text.length, scroll.maxValue) { if (following) scroll.scrollTo(scroll.maxValue) }
    ClearableSelection {
        Text(
            text = AnnotatedString(text.ifEmpty { " " }).withSearchHighlights(query),
            style = codeStyle(),
            color = MaterialTheme.colorScheme.onBackground,
            modifier = modifier
                .verticalScroll(scroll)
                .padding(start = Ui.outputPaddingH, end = Ui.outputPaddingH, top = topPadding, bottom = bottomPadding),
        )
    }
}

@Composable
private fun BlinkingCursor() {
    val transition = rememberInfiniteTransition(label = "cursor")
    val alpha by transition.animateFloat(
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
            .alpha(alpha)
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

/** How close to the end of the raw stream still counts as being at the end. */
private val RAW_END_SLOP = 24.dp

/** How strongly a held message is washed with its own ink. */
private const val BUBBLE_PRESS_ALPHA = 0.18f

/** Padding whose bottom is read each time the list is laid out, not fixed when it is composed. */
private class LivePadding(private val top: Dp, private val bottom: () -> Dp) : PaddingValues {
    override fun calculateLeftPadding(layoutDirection: LayoutDirection): Dp = 0.dp
    override fun calculateRightPadding(layoutDirection: LayoutDirection): Dp = 0.dp
    override fun calculateTopPadding(): Dp = top
    override fun calculateBottomPadding(): Dp = bottom()
}

/** The newest item at the end of the chat; counts the ones that come in while the chat is followed. */
private class Arrival {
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
 * Glides the chat to its very end (the newest item's end above the composer) once the layout that
 * has the newest item is measured. The distance is read from that layout: how far below its place
 * the newest item lies. An answer growing during the glide moves the end further, so the glide is
 * repeated, a few times at most, until the end is reached; a finger on the list stops it.
 */
private suspend fun LazyListState.glideToEnd() {
    // The effect may start before the frame that first has the new item is laid out; by the next
    // frame that layout is done, and the distance can be read from it.
    withFrameNanos { }
    repeat(ARRIVAL_GLIDES) {
        val newest = layoutInfo.visibleItemsInfo.firstOrNull { it.index == 0 }
        if (newest == null) {
            // Too far below to measure: one glide by item, which covers any distance.
            animateScrollToItem(0)
            return
        }
        // At rest the newest item lies at offset 0; below its place its offset is negative.
        if (newest.offset >= 0) return
        animateScrollBy(newest.offset.toFloat(), FLIGHT_SPRING)
    }
}

private const val ARRIVAL_GLIDES = 3

/** The key an item has in the list. */
private fun listKeyOf(item: DisplayItem): Any = when (item) {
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
internal class CutBlock(val styled: Any, val exitCode: Int?, val size: Int, val pieces: List<DisplayItem.Chunk>)

/** A long output cut into screen-sized pieces, each its own list item; none for a short one. */
private fun cutIntoPieces(block: OutputBlock, size: Int): List<DisplayItem.Chunk> {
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
