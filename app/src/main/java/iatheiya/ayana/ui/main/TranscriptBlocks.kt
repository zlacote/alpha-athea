package iatheiya.ayana.ui.main

import androidx.compose.material3.LocalContentColor
import iatheiya.ayana.ui.common.DoneFlashIcon
import iatheiya.ayana.ui.common.rememberDoneFlash
import iatheiya.ayana.ui.common.showing
import iatheiya.ayana.ui.common.foldGlide
import iatheiya.ayana.ui.common.pressWash
import androidx.compose.material3.ButtonDefaults
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.foundation.interaction.collectIsPressedAsState
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.runtime.key
import androidx.compose.animation.core.tween
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.gestures.animateScrollBy
import androidx.compose.foundation.gestures.scrollBy
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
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
import androidx.compose.foundation.lazy.LazyListState
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.rememberScrollState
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
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.ui.layout.boundsInRoot
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalWindowInfo
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.text.rememberTextMeasurer
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import iatheiya.ayana.R
import iatheiya.ayana.core.model.CommandBlock
import iatheiya.ayana.core.model.OutputBlock
import iatheiya.ayana.ui.common.ContextMenuRequest
import iatheiya.ayana.ui.common.PressPoint
import iatheiya.ayana.ui.common.remembersPress
import iatheiya.ayana.ui.common.LocalContextMenu
import iatheiya.ayana.ui.theme.AccentColor
import iatheiya.ayana.ui.theme.contentOn
import iatheiya.ayana.ui.theme.Ui
import iatheiya.ayana.ui.theme.codeStyle
import iatheiya.ayana.ui.theme.glass
import iatheiya.ayana.ui.text.toAnnotated
import iatheiya.ayana.ui.theme.messageStyle
import iatheiya.ayana.util.trimCommand
import kotlinx.coroutines.flow.Flow
import androidx.compose.foundation.relocation.bringIntoViewRequester
import kotlinx.coroutines.flow.first

@OptIn(ExperimentalFoundationApi::class)
@Composable
internal fun CommandBubble(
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
    // A message past [MEASURE_CHARS] is long however it wraps, and is not laid out whole
    // just to count its lines: that, each time it scrolled into view, was what made the chat
    // stutter near one. A shorter one is measured once and remembered, not at every showing.
    val shownLines = remember(block.text, bubbleStyle, textWidthPx) {
        linesShown(block.text, bubbleStyle, textWidthPx, measurer)
    }
    val collapsible = shownLines > previewLines
    val text = remember(block.text, query, currentAt) { AnnotatedString(block.text).withSearchHighlights(query, currentAt) }
    // Folded, only the start is shown: only the start is laid out, however long the message is.
    val preview = remember(text, previewLines) {
        val room = previewLines * PREVIEW_LINE_CHARS
        if (text.length > room) text.subSequence(0, room) else text
    }
    // In a box that scrolls inside, the match is brought into view in the box.
    val boxed = scrollInside && shownLines > Ui.hugeLinesThreshold
    val reveal = rememberMatchReveal(currentAt, matchTicket, insideBox = boxed)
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
                            text = preview,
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
                        if (scrollInside && block.text.length > SENT_PIECES_CHARS) {
                            // In a box that scrolls inside, as the setting asks, and in pieces:
                            // too long for one text, which could not be drawn at all.
                            BubblePieces(text, bubbleStyle, bubbleText, currentAt, matchTicket)
                        } else if (scrollInside && shownLines > Ui.hugeLinesThreshold) {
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

/**
 * One piece of a huge message sent, opened: a slice of its bubble, rounded at the top on the first
 * piece and at the bottom on the last, which carries the fold. Each piece is its own list item, so
 * only those on screen are laid out, and the message reads as one bubble.
 */
@Composable
internal fun SentPiece(
    piece: DisplayItem.Chunk,
    maxWidth: Dp,
    query: String?,
    /** Where the match being shown starts in the whole message; -1 when it is elsewhere. */
    blockAt: Int,
    currentMatch: Boolean,
    matchTicket: MatchTicket,
    onToggle: () -> Unit,
    onCopy: () -> Unit,
    onSelectText: () -> Unit,
    onFavorite: (() -> Unit)?,
) {
    val bubbleStyle = messageStyle()
    val bubbleFill = AccentColor.shown
    val bubbleText = bubbleFill?.let(::contentOn) ?: MaterialTheme.colorScheme.onSecondaryContainer
    val contextMenu = LocalContextMenu.current
    val copyLabel = stringResource(R.string.copy)
    val selectLabel = stringResource(R.string.select_text)
    val favoriteLabel = stringResource(R.string.add_to_favorites)
    var bounds by remember { mutableStateOf(Rect.Zero) }
    val pressPoint = remember { PressPoint() }
    val radius = 22.dp
    val shape = RoundedCornerShape(
        topStart = if (piece.isFirst) radius else 0.dp,
        topEnd = if (piece.isFirst) radius else 0.dp,
        bottomStart = if (piece.isLast) radius else 0.dp,
        bottomEnd = if (piece.isLast) radius else 0.dp,
    )
    val chunkAt = (blockAt - piece.start).takeIf { blockAt >= 0 && it in 0 until piece.chunk.length } ?: -1
    val reveal = rememberMatchReveal(chunkAt, matchTicket)
    Row(
        Modifier
            .fillMaxWidth()
            .padding(
                start = Ui.outputPaddingH,
                end = Ui.outputPaddingH,
                top = if (piece.isFirst) Ui.headerPaddingV else 0.dp,
                bottom = if (piece.isLast) Ui.headerPaddingV else 0.dp,
            ),
        horizontalArrangement = Arrangement.End,
    ) {
        Column(
            Modifier
                .widthIn(max = maxWidth)
                .fillMaxWidth()
                .onGloballyPositioned { bounds = it.boundsInRoot() }
                .clip(shape)
                .then(if (bubbleFill != null) Modifier.background(bubbleFill) else Modifier.glass(shape))
                .then(if (currentMatch) Modifier.background(MaterialTheme.colorScheme.primary.copy(alpha = Ui.highlightAlpha)) else Modifier)
                .remembersPress(pressPoint)
                .combinedClickable(
                    onClick = {},
                    onLongClick = {
                        contextMenu?.show(
                            ContextMenuRequest(bounds, pressPoint.inRoot) {
                                item(icon = Icons.Default.ContentCopy, text = copyLabel) { onCopy() }
                                item(icon = Icons.Default.TextFields, text = selectLabel) { onSelectText() }
                                if (onFavorite != null) item(icon = Icons.Default.Star, text = favoriteLabel) { onFavorite() }
                            },
                        )
                    },
                )
                .padding(
                    start = Ui.bubblePaddingH,
                    end = Ui.bubblePaddingH,
                    top = if (piece.isFirst) Ui.bubblePaddingTop else 0.dp,
                    bottom = if (piece.isLast) Ui.bubblePaddingBottom else 0.dp,
                ),
        ) {
            Text(
                text = remember(piece.chunk, query, blockAt) { piece.chunk.withSearchHighlights(query, blockAt) },
                style = bubbleStyle,
                color = bubbleText,
                onTextLayout = reveal::laidOut,
                modifier = Modifier.bringIntoViewRequester(reveal.requester),
            )
            if (piece.isLast) {
                Icon(
                    Icons.Default.KeyboardArrowDown,
                    contentDescription = stringResource(R.string.cd_collapse),
                    tint = bubbleText.copy(alpha = Ui.chevronAlphaCollapsedPreview),
                    modifier = Modifier
                        .align(Alignment.CenterHorizontally)
                        .padding(top = Ui.keyRowPaddingV)
                        .size(Ui.chevronExpandSize)
                        .rotate(180f)
                        .clickable(onClick = onToggle),
                )
            }
        }
    }
}

/**
 * A huge message, opened in a box of half the screen that scrolls inside: cut into pieces, of which
 * only those in the box are laid out. A search step to a match in it scrolls the box to it.
 */
@Composable
private fun BubblePieces(
    text: AnnotatedString,
    style: androidx.compose.ui.text.TextStyle,
    color: Color,
    currentAt: Int,
    matchTicket: MatchTicket,
) {
    val starts = remember(text) { ArrayList<Int>() }
    val pieces = remember(text) { starts.clear(); chunkAnnotated(text, Ui.chunkSize / 2, starts) }
    val state = rememberLazyListState()
    val pending = matchTicket.pending
    if (currentAt >= 0 && pending != 0L) {
        LaunchedEffect(currentAt, pending) {
            val piece = starts.indexOfLast { it <= currentAt }
            if (piece >= 0) try { state.scrollToItem(piece) } catch (_: Exception) {}
        }
    }
    val screenHeight = androidx.compose.ui.platform.LocalConfiguration.current.screenHeightDp.dp
    LazyColumn(state = state, modifier = Modifier.heightIn(max = screenHeight * Ui.virtualizedMaxFraction)) {
        items(pieces.size) { i ->
            val pieceAt = (currentAt - starts[i]).takeIf { currentAt >= 0 && it in 0 until pieces[i].length } ?: -1
            val reveal = rememberMatchReveal(pieceAt, matchTicket, insideBox = true)
            Text(
                text = pieces[i],
                style = style,
                color = color,
                onTextLayout = reveal::laidOut,
                modifier = Modifier.bringIntoViewRequester(reveal.requester),
            )
        }
    }
}

/** How many lines [text] takes on screen, wrapped in [width]; as many as can be for a very long one. */
private fun linesShown(
    text: String,
    style: androidx.compose.ui.text.TextStyle,
    width: Int,
    measurer: androidx.compose.ui.text.TextMeasurer,
): Int {
    if (text.length > MEASURE_CHARS) return Int.MAX_VALUE
    val key = ShownLinesKey(text, style, width)
    return shownLineCounts[key] ?: measurer.measure(
        AnnotatedString(text),
        style,
        constraints = androidx.compose.ui.unit.Constraints(maxWidth = width),
    ).lineCount.also { shownLineCounts[key] = it }
}

/** What a text's line count is known by: its words, how they are set, and the width they wrap in. */
private data class ShownLinesKey(val text: String, val style: androidx.compose.ui.text.TextStyle, val width: Int)

/** Line counts of texts already measured, so scrolling back to one does not measure it again. */
private val shownLineCounts = object : LinkedHashMap<ShownLinesKey, Int>(64, 0.75f, true) {
    override fun removeEldestEntry(eldest: MutableMap.MutableEntry<ShownLinesKey, Int>?): Boolean = size > LINE_COUNTS_KEPT
}

/** Past this many characters a text is long however it wraps, and is never measured whole. */
private const val MEASURE_CHARS = 4_000
/** Characters a line of a folded text can hold at most, for the start that is laid out. */
private const val PREVIEW_LINE_CHARS = 400
private const val LINE_COUNTS_KEPT = 512

@Composable
internal fun OutputPanel(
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
    /** Whether it was a hand that folded those pieces into this. */
    foldedByHand: () -> Boolean = { false },
    onToggle: () -> Unit,
    onCopy: (String) -> Unit,
) {
    // A fold by hand keeps the top in place; the one Ayana makes as a command goes out glides with it.
    val startHeight = remember { glideFrom() }
    var foldByHand by remember { mutableStateOf(startHeight != null && foldedByHand()) }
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

        val plainText = remember(block.styled, block.running) { if (block.running) block.text else block.text.trimCommand() }
        // Trailing newlines are trimmed for display; running output keeps its tail as-is.
        val displayAnnotated = remember(block.styled, block.running) {
            (if (block.running) block.styled else block.styled.trimTrailingNewlines()).toAnnotated()
        }
        // Fast line count without allocating list (huge text 1.2M would allocate 20k strings)
        val lineCount = remember(plainText) { plainText.count { it == '\n' } + 1 }
        // Folds to the same number of lines as a message (Settings → Output). They are the lines it
        // takes on screen, as for a message: an answer in one long line, wrapped into twenty, had
        // no way to fold.
        val outputStyle = codeStyle()
        val measurer = rememberTextMeasurer()
        val textWidth = LocalWindowInfo.current.containerSize.width - with(LocalDensity.current) { (Ui.outputPaddingH * 2).roundToPx() }
        val collapsible = !block.running && (
            lineCount > previewLines ||
                remember(plainText, outputStyle, textWidth) { linesShown(plainText, outputStyle, textWidth.coerceAtLeast(1), measurer) } > previewLines
        )

        if (collapsed && collapsible) {
            // The first lines, as a message folds: what the answer starts with, the rest below the
            // fold. Cut from the shown text, so they keep their colours.
            val firstLines = remember(displayAnnotated, previewLines) {
                var end = -1
                repeat(previewLines) { end = displayAnnotated.text.indexOf('\n', end + 1).takeIf { it >= 0 } ?: displayAnnotated.length }
                displayAnnotated.subSequence(0, end.coerceIn(0, minOf(displayAnnotated.length, previewLines * PREVIEW_LINE_CHARS)))
            }
            // Fade at the bottom: suggests more content, tap to expand. The text itself fades out, so
            // a wallpaper behind it is not covered by a black band.
            Text(
                text = firstLines,
                style = outputStyle,
                color = MaterialTheme.colorScheme.onBackground,
                maxLines = previewLines,
                overflow = androidx.compose.ui.text.style.TextOverflow.Clip,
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
internal fun OutputFooter(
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
                .pressWash(copySource),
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

internal fun chunkAnnotated(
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
internal suspend fun LazyListState.scrollToEnd(lastIndex: Int) {
    scrollToItem(lastIndex)
    scrollRemainingToEnd()
}

/** How far the last item's end lies below the bottom of the list's room, or null when it is not on screen. */
internal fun LazyListState.pastEnd(lastIndex: Int): Int? {
    val info = layoutInfo
    val last = info.visibleItemsInfo.lastOrNull()?.takeIf { it.index == lastIndex } ?: return null
    return last.offset + last.size - (info.viewportEndOffset - info.afterContentPadding)
}

/** How a glide to a new message moves: quickly at first, settling softly, with no overshoot. */
internal val END_GLIDE = androidx.compose.animation.core.spring<Float>(stiffness = 500f)

/**
 * Glide to the actual end even when the final lazy-list item is very tall: to the item, then on
 * to its end in one more glide, rather than a jump.
 */
internal suspend fun LazyListState.animateScrollToEnd(lastIndex: Int) {
    animateScrollToItem(lastIndex)
    val past = pastEnd(lastIndex)
    if (past != null && past > 0) animateScrollBy(past.toFloat(), END_GLIDE) else scrollRemainingToEnd()
}

/**
 * Finish a jump through a tall final item one viewport at a time.  Passing a
 * giant synthetic offset to [scrollBy] can create numerical instability in
 * the lazy-list measurement code, so use the measured viewport instead.
 */
internal suspend fun LazyListState.scrollRemainingToEnd() {
    while (canScrollForward) {
        val viewportHeight =
            (layoutInfo.viewportEndOffset - layoutInfo.viewportStartOffset).toFloat()
        if (viewportHeight <= 0f || scrollBy(viewportHeight) <= 0f) return
    }
}

@Composable
internal fun VirtualizedOutput(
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
    // Opened by a search step to a match in here, it starts where the match is, not at its end:
    // following the end at once took the box away from the match the step had just scrolled to.
    var stickToBottom by remember { mutableStateOf(currentAt < 0) }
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
internal fun ChunkedExpanded(annotated: AnnotatedString, ranges: IntArray, currentAt: Int) {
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
