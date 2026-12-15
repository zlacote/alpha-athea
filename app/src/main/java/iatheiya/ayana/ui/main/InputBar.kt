package iatheiya.ayana.ui.main

import androidx.compose.animation.core.keyframes
import androidx.compose.animation.core.infiniteRepeatable
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.rememberInfiniteTransition
import androidx.compose.ui.platform.LocalSoftwareKeyboardController
import androidx.compose.ui.draw.drawWithContent
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.geometry.Offset
import iatheiya.ayana.ui.common.rememberTextFollow
import iatheiya.ayana.ui.common.TextFollowEffect
import iatheiya.ayana.ui.common.LocalScreenInFront
import androidx.compose.foundation.verticalScroll
import androidx.compose.foundation.rememberScrollState
import androidx.compose.ui.focus.focusRequester
import androidx.compose.animation.animateContentSize
import androidx.compose.ui.unit.Constraints
import androidx.compose.ui.text.AnnotatedString
import iatheiya.ayana.session.suggestionStep
import iatheiya.ayana.session.suggestionHasMore
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.foundation.text.selection.TextSelectionColors
import androidx.compose.foundation.text.selection.LocalTextSelectionColors
import androidx.compose.ui.text.SpanStyle
import androidx.compose.ui.text.withStyle
import androidx.compose.ui.text.buildAnnotatedString
import androidx.compose.ui.text.input.OffsetMapping
import androidx.compose.ui.text.input.TransformedText
import androidx.compose.ui.text.input.VisualTransformation
import iatheiya.ayana.ui.theme.glassInk
import androidx.activity.compose.BackHandler
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.animation.animateColorAsState
import androidx.compose.animation.core.FastOutSlowInEasing
import androidx.compose.animation.core.tween
import androidx.compose.foundation.background
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.BasicTextField
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Add
import androidx.compose.material.icons.filled.ArrowUpward
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.KeyboardArrowDown
import androidx.compose.material.icons.filled.KeyboardArrowUp
import androidx.compose.material.icons.filled.OpenInFull
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.layout.boundsInRoot
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.findRootCoordinates
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.graphics.RectangleShape
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.TextRange
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.input.KeyboardCapitalization
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.input.TextFieldValue
import androidx.compose.ui.unit.dp
import iatheiya.ayana.R
import iatheiya.ayana.session.SearchState
import iatheiya.ayana.ui.theme.Ui
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.ui.text.TextMeasurer
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.rememberTextMeasurer
import androidx.compose.ui.unit.isSpecified
import androidx.compose.ui.unit.sp
import iatheiya.ayana.ui.liquid.LiquidBackdrop
import iatheiya.ayana.ui.liquid.liquidGlass
import iatheiya.ayana.ui.theme.glass
import iatheiya.ayana.ui.theme.messageStyle

/** The drawn send circle, kept smaller than its touch target so it sits inside the field. */


/** Space the buttons occupy at the tail of the field, shared by every
 *  layout that reserves room for them. */


@Composable
fun InputBar(
    draft: String,
    suggestion: String?,
    onDraftChange: (String) -> Unit,
    onSend: () -> Unit,
    onExpandEditor: () -> Unit,
    /** The + was tapped; it passes where it is, for the menu that opens from it. */
    onAddClick: (Rect) -> Unit,
    search: SearchState?,
    onSearchQueryChange: (String) -> Unit,
    onSearchNext: () -> Unit,
    onSearchPrevious: () -> Unit = {},
    onExitSearch: () -> Unit,
    enterSends: Boolean,
    selection: TextRange?,
    onSelectionChange: (TextRange) -> Unit,
    composerBackdrop: LiquidBackdrop? = null,
    /** The shell's working directory (`~` for home), shown as the prompt while the field is empty. */
    directory: String? = null,
    running: Boolean = false,
    /**
     * True when the key row sits right below. Then the composer has no glass of its own: it and
     * the key row share one container (see [DockedPanelShape]), drawn by the caller.
     */
    docked: Boolean = false,
    /** Hides the caret and its handle (the + panel is over the composer), keeping the focus. */
    caretHidden: Boolean = false,
    /** Reports where the send circle is on screen, so the jump-down button can stand right above it. */
    onSendBounds: (Rect) -> Unit = {},
    /** Reports the panel's own outline on screen (composer or search), whatever its height. */
    onPanelBounds: (Rect) -> Unit = {},
    modifier: Modifier = Modifier,
) {
    if (search == null) {
        DraftPanel(
            draft = draft,
            suggestion = suggestion,
            onDraftChange = onDraftChange,
            onSend = onSend,
            onExpandEditor = onExpandEditor,
            onAddClick = onAddClick,
            enterSends = enterSends,
            selection = selection,
            onSelectionChange = onSelectionChange,
            backdrop = composerBackdrop,
            directory = directory,
            running = running,
            docked = docked,
            caretHidden = caretHidden,
            onSendBounds = onSendBounds,
            onPanelBounds = onPanelBounds,
            modifier = modifier,
        )
    } else {
        SearchPanel(
            query = search.query,
            matchIndex = search.index,
            matchCount = search.hits.size,
            onQueryChange = onSearchQueryChange,
            onNext = onSearchNext,
            onPrevious = onSearchPrevious,
            onExit = onExitSearch,
            onPanelBounds = onPanelBounds,
            backdrop = composerBackdrop,
            modifier = modifier,
        )
    }
}

/** Floating gap — visibly lifted above key row, no solid black stripe; side margins 16dp let transcript peek with dimming */
@Composable
private fun Modifier.barPadding(): Modifier =
    this
        .padding(horizontal = Ui.floatingMarginH)
        .padding(top = 10.dp, bottom = 8.dp)

/** Rounded on top only: the panel's flat bottom continues straight into the key row below it. */
internal val DockedPanelShape = RoundedCornerShape(topStart = Ui.panelRadius, topEnd = Ui.panelRadius)

/**
 * One morphing panel, chat-app style:
 *  - short text: slim single row, buttons vertically centered beside it;
 *  - growing text: the field rises to full width, buttons stay on their
 *    own line at the tail, so no dead space appears beside the text.
 * The field is a single instance, so focus survives the morph.
 */
@Composable
private fun DraftPanel(
    draft: String,
    suggestion: String?,
    onDraftChange: (String) -> Unit,
    onSend: () -> Unit,
    onExpandEditor: () -> Unit,
    /** The + was tapped; it passes where it is, for the menu that opens from it. */
    onAddClick: (Rect) -> Unit,
    enterSends: Boolean,
    selection: TextRange?,
    onSelectionChange: (TextRange) -> Unit,
    backdrop: LiquidBackdrop?,
    directory: String?,
    running: Boolean,
    docked: Boolean,
    caretHidden: Boolean,
    onSendBounds: (Rect) -> Unit,
    onPanelBounds: (Rect) -> Unit,
    modifier: Modifier = Modifier,
) {
    var addBounds by remember { mutableStateOf(Rect.Zero) }
    val ghostColor = MaterialTheme.colorScheme.onSurfaceVariant.copy(alpha = Ui.ghostAlpha)
    val fieldStyle = messageStyle().copy(color = MaterialTheme.colorScheme.onSurface)
    val flight = LocalMessageFlight.current
    var fieldWidthPx by remember { mutableStateOf(0) }
    val measurer = rememberTextMeasurer()
    // The part of the suggestion shown: to the end of the line on screen it starts on.
    val ghost = remember(draft, suggestion, fieldWidthPx, fieldStyle) {
        visibleGhost(measurer, fieldStyle, fieldWidthPx, draft, suggestion)
    }
    var lineCount by remember { mutableStateOf(1) }
    // Six lines, then the field scrolls. It is scrolled from outside, not by the field itself: the
    // field scrolling itself pulled its text back to the end while a selection near its top was
    // being made, and ran off with a selection dragged past its edge.
    val density = LocalDensity.current
    val sixLines = remember(fieldStyle, density) {
        with(density) { measurer.measure(AnnotatedString("1\n2\n3\n4\n5\n6"), fieldStyle).size.height.toDp() }
    }
    val fieldScroll = rememberScrollState()
    val follow = rememberTextFollow(fieldScroll)
    TextFollowEffect(follow)
    // The caret placed from outside the field (back in another chat, Home and End on the keys)
    // is brought into view; one the field itself moved is already followed.
    val shownSelection = selection ?: TextRange(draft.length)
    var reported by remember { mutableStateOf<TextRange?>(null) }
    follow.onExtend = {
        reported = it
        onSelectionChange(it)
    }
    LaunchedEffect(shownSelection, draft) {
        if (shownSelection != reported) follow.reveal(shownSelection.end)
        follow.caretAtLineEnd?.let { if (shownSelection != TextRange(it)) follow.caretAtLineEnd = null }
    }
    val caretColor = MaterialTheme.colorScheme.primary
    val composerFocus = LocalComposerFocus.current
    val keyboard = LocalSoftwareKeyboardController.current
    // The caret drawn at a line's end blinks as the field's own does; only while it is shown.
    val caretBlink = if (follow.caretAtLineEnd == null) null else rememberInfiniteTransition(label = "caret").animateFloat(
        initialValue = 1f,
        targetValue = 0f,
        animationSpec = infiniteRepeatable(
            animation = keyframes {
                durationMillis = CARET_BLINK_MS * 2
                1f at 0
                1f at CARET_BLINK_MS - 1
                0f at CARET_BLINK_MS
                0f at CARET_BLINK_MS * 2 - 1
            },
        ),
        label = "caretBlink",
    )
    var grown by remember { mutableStateOf(false) }
    if (draft.isEmpty()) grown = false
    if (lineCount > 1) grown = true
    // Sticky growth: a mid-length draft wraps in the narrow width but
    // fits in the wide one - without the latch the panel flip-flops.
    val compact = !grown

    Surface(
        shape = if (docked) RectangleShape else Ui.panelShape,
        color = Color.Transparent,
        modifier = modifier
            .fillMaxWidth()
            // Growing with a long draft and shrinking back once it is sent, it glides between
            // heights instead of snapping: a big message sent made the composer, and the chat
            // above it, jump down in one frame.
            .animateContentSize(
                // Shrinking after a send, on the spring the message flies on; otherwise a plain glide.
                if (LocalMessageFlight.current?.launching == true) {
                    FLIGHT_RESIZE
                } else {
                    tween(durationMillis = COMPOSER_RESIZE_MS, easing = FastOutSlowInEasing)
                },
            )
            .then(
                if (docked) {
                    Modifier
                } else {
                    Modifier
                        .barPadding()
                        .liquidGlass(backdrop, Ui.panelShape, Ui.panelRadius)
                },
            )
            .onGloballyPositioned { onPanelBounds(it.boundsInRoot()) },
    ) {
        Column(Modifier.padding(horizontal = if (docked) Ui.composerPaddingH else Ui.floatingPaddingH, vertical = 4.dp)) {
            val selectionColours = LocalTextSelectionColors.current
            Box {
                CompositionLocalProvider(
                    LocalTextSelectionColors provides if (caretHidden) {
                        TextSelectionColors(handleColor = Color.Transparent, backgroundColor = selectionColours.backgroundColor)
                    } else {
                        selectionColours
                    },
                ) {
                    BasicTextField(
                        value = TextFieldValue(
                            text = draft,
                            selection = selection?.let {
                                TextRange(
                                    it.start.coerceIn(0, draft.length),
                                    it.end.coerceIn(0, draft.length),
                                )
                            } ?: TextRange(draft.length),
                        ),
                        onValueChange = { raw ->
                            // Held past the field, the selection is carried on from outside; the
                            // field's own end for it, worked out as if the text had not moved, is
                            // left out.
                            if (follow.carrying && raw.text == draft) return@BasicTextField
                            // A finger stretching the selection inside the field: exactly to the
                            // character under it.
                            if (raw.text == draft && follow.fingerSelects) {
                                follow.offsetUnderFinger()?.let { under ->
                                    val stretched = follow.selectionTo(under)
                                    reported = stretched
                                    onSelectionChange(stretched)
                                }
                                return@BasicTextField
                            }
                            val value = raw
                            // Anything else moving the caret, or the text changing, ends the caret
                            // shown at a line's end.
                            follow.caretAtLineEnd?.let { at ->
                                // The field's own answer to the same tap, just before the character:
                                // not taken.
                                val sameTap = value.text == draft && value.selection == TextRange(at - 1) &&
                                    android.os.SystemClock.uptimeMillis() - follow.caretAtLineEndSince < SAME_TAP_MS
                                if (sameTap) return@BasicTextField
                                if (value.text != draft || value.selection != TextRange(at)) follow.caretAtLineEnd = null
                            }
                            follow.changed(draft, selection ?: TextRange(draft.length), value.text, value.selection)
                            reported = value.selection
                            if (value.text != draft) onDraftChange(value.text)
                            onSelectionChange(value.selection)
                        },
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(
                                start = if (compact) 50.dp else 16.dp,
                                end = if (compact) Ui.composerButtonSpace else Ui.composerFieldEndGrown,
                                top = if (compact) 4.dp else Ui.composerFieldTopGrown,
                                bottom = if (compact) 0.dp else Ui.composerButtonRowHeight,
                            )
                            .heightIn(max = sixLines)
                            // Where a finger dragging a selection is, and how much screen there is
                            // past the field each way: held past it, it carries the selection on.
                            .onGloballyPositioned {
                                val bounds = it.boundsInRoot()
                                follow.room(bounds.top, it.findRootCoordinates().size.height - bounds.bottom)
                            }
                            .pointerInput(follow) {
                                val slop = viewConfiguration.touchSlop
                                val longPress = viewConfiguration.longPressTimeoutMillis
                                awaitPointerEventScope {
                                    var down: Offset? = null
                                    var downAt = 0L
                                    var moved = false
                                    while (true) {
                                        val change = awaitPointerEvent(PointerEventPass.Initial).changes.firstOrNull()
                                            ?: continue
                                        follow.fingerAt(change.position.takeIf { change.pressed })
                                        if (change.pressed && !change.previousPressed) {
                                            down = change.position
                                            downAt = change.uptimeMillis
                                            moved = false
                                        } else if (change.pressed) {
                                            val from = down
                                            if (from != null && (change.position - from).getDistance() > slop) moved = true
                                        } else if (change.previousPressed) {
                                            // A tap past the middle of the last character of a line the text
                                            // runs on past: the caret goes after it, and is shown there. The
                                            // field would put it before that character.
                                            val at = down
                                            down = null
                                            if (at != null && !moved && change.uptimeMillis - downAt < longPress) {
                                                follow.lineEndTappedAt(at)?.let { end ->
                                                    change.consume()
                                                    follow.caretAtLineEnd = end
                                                    follow.caretAtLineEndSince = change.uptimeMillis
                                                    reported = TextRange(end)
                                                    onSelectionChange(TextRange(end))
                                                    composerFocus?.requestFocus()
                                                    keyboard?.show()
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                            // The caret at a line's end, drawn here: the field would draw it at the
                            // start of the next line.
                            .drawWithContent {
                                drawContent()
                                val at = follow.caretAtLineEnd ?: return@drawWithContent
                                val result = follow.layout ?: return@drawWithContent
                                if (caretHidden || at < 1 || at > result.layoutInput.text.length || (caretBlink?.value ?: 0f) < 0.5f) {
                                    return@drawWithContent
                                }
                                val line = result.getLineForOffset(at - 1)
                                val width = CARET_WIDTH.toPx()
                                val x = result.getLineRight(line).coerceAtMost(size.width - width)
                                val top = result.getLineTop(line) - fieldScroll.value + follow.textTop
                                drawRect(
                                    caretColor,
                                    topLeft = Offset(x, top),
                                    size = Size(width, result.getLineBottom(line) - result.getLineTop(line)),
                                )
                            }
                            .verticalScroll(fieldScroll)
                            .onSizeChanged { fieldWidthPx = it.width }
                            .then(LocalComposerFocus.current?.let { Modifier.focusRequester(it) } ?: Modifier),
                        textStyle = fieldStyle,
                        cursorBrush = SolidColor(
                            if (caretHidden || follow.caretAtLineEnd != null) Color.Transparent else caretColor,
                        ),
                        // The ghost suggestion is part of the text as it is laid out, after its end: it
                        // wraps with it and stays at the end wherever the cursor goes.
                        visualTransformation = remember(ghost, ghostColor) { ghostTail(ghost, ghostColor) },
                        onTextLayout = {
                            lineCount = it.lineCount
                            follow.laidOut(it)
                        },
                        keyboardOptions = KeyboardOptions(
                            capitalization = KeyboardCapitalization.None,
                            keyboardType = KeyboardType.Text,
                            // None keeps the IME newline key: multi-line drafts stay possible.
                            imeAction = if (enterSends) ImeAction.Send else ImeAction.None,
                        ),
                        keyboardActions = KeyboardActions(
                            onSend = { onSend() },
                        ),
                        decorationBox = { inner ->
                            Box(
                                Modifier
                                    .fillMaxWidth()
                                    .then(if (compact) Modifier.heightIn(min = 40.dp) else Modifier),
                                contentAlignment = Alignment.CenterStart,
                            ) {
                                if (draft.isEmpty()) {
                                    // The live prompt, like a terminal shows it: the shell's real working
                                    // directory, `~` for home, updated after every command. It shrinks to
                                    // fit; a path still too long loses its start, the end being what tells
                                    // where you are. While a command runs, the field feeds that program
                                    // instead, and the hint says so.
                                    Box(Modifier.align(Alignment.CenterStart).padding(bottom = 2.dp)) {
                                        FittingText(
                                            text = if (running) {
                                                stringResource(R.string.input_hint_running)
                                            } else {
                                                stringResource(R.string.input_prompt, directory ?: "").trimStart()
                                            },
                                            style = if (running) {
                                                messageStyle()
                                            } else {
                                                messageStyle().copy(fontFamily = FontFamily.Monospace)
                                            },
                                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                                            cutStart = !running,
                                        )
                                    }
                                }
                                // Where the words start: a sent message flies out from here.
                                Box(
                                    Modifier
                                        .align(Alignment.CenterStart)
                                        .onGloballyPositioned { flight?.composerText = it },
                                ) { inner() }
                            }
                        },
                    )
                }
                if (compact) {
                    IconButton(
                        onClick = { onAddClick(addBounds) },
                        modifier = Modifier
                            .align(Alignment.CenterStart)
                            .size(Ui.composerButtonSize)
                            .onGloballyPositioned { addBounds = it.boundsInRoot() },
                    ) {
                        Icon(
                            Icons.Default.Add,
                            contentDescription = stringResource(R.string.attach_add),
                            tint = MaterialTheme.colorScheme.onSurface,
                        )
                    }
                }
                Row(
                    Modifier
                        .align(if (compact) Alignment.CenterEnd else Alignment.BottomEnd)
                        .padding(end = Ui.composerButtonRowEnd, bottom = if (compact) 0.dp else 4.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    if (!compact) {
                        IconButton(onClick = onExpandEditor, modifier = Modifier.size(Ui.composerButtonSize)) {
                            Icon(
                                Icons.Default.OpenInFull,
                                contentDescription = stringResource(R.string.cd_expand_editor),
                                tint = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                        }
                    }
                    SendCircleButton(
                        enabled = draft.isNotBlank(),
                        onClick = onSend,
                        onBounds = onSendBounds,
                    )
                }
                if (!compact) {
                    IconButton(
                        onClick = { onAddClick(addBounds) },
                        modifier = Modifier
                            .align(Alignment.BottomStart)
                            .size(Ui.composerButtonSize)
                            .onGloballyPositioned { addBounds = it.boundsInRoot() },
                    ) {
                        Icon(
                            Icons.Default.Add,
                            contentDescription = stringResource(R.string.attach_add),
                            tint = MaterialTheme.colorScheme.onSurface,
                        )
                    }
                }
            }
        }
    }
}

/**
 * Search in the session, built like the composer with the key row off: a panel of its own,
 * rounded all round, floating above the bottom edge, as wide and as tall as the composer, and
 * growing with a longer query. The field takes the whole start (no search icon), and the matches
 * are walked up or down. Back closes it, as the cross does.
 */
@Composable
private fun SearchPanel(
    query: String,
    matchIndex: Int,
    matchCount: Int,
    onQueryChange: (String) -> Unit,
    onNext: () -> Unit,
    onPrevious: () -> Unit,
    onExit: () -> Unit,
    onPanelBounds: (Rect) -> Unit,
    backdrop: LiquidBackdrop?,
    modifier: Modifier = Modifier,
) {
    // Only while the chat is the screen in front: kept under settings, back is theirs.
    BackHandler(enabled = LocalScreenInFront.current, onBack = onExit)
    // Words and buttons in white, or black on a panel a bright accent has lit, so they read on
    // the glass whatever its colour.
    val ink = glassInk()
    // Like the composer: one line sits beside the buttons; once the query wraps, the field takes
    // the whole width and the buttons move to a row of their own under it (and stay there until
    // the query is cleared, so a query just at the edge does not flip back and forth).
    var lineCount by remember { mutableStateOf(1) }
    var grown by remember { mutableStateOf(false) }
    if (query.isEmpty()) grown = false
    if (lineCount > 1) grown = true
    var buttonsWidthPx by remember { mutableStateOf(0) }
    val buttonsWidth = with(LocalDensity.current) { buttonsWidthPx.toDp() }
    Box(
        modifier
            .fillMaxWidth()
            .barPadding()
            .liquidGlass(backdrop, Ui.panelShape, Ui.panelRadius)
            .onGloballyPositioned { onPanelBounds(it.boundsInRoot()) }
            .padding(horizontal = Ui.floatingPaddingH, vertical = 4.dp),
    ) {
        Box(
            Modifier
                .fillMaxWidth()
                .heightIn(min = Ui.composerFieldMinHeight)
                .padding(
                    start = Ui.spaceM,
                    end = if (grown) Ui.spaceM else buttonsWidth + Ui.spaceXs,
                    bottom = if (grown) Ui.composerFieldMinHeight else 0.dp,
                ),
            contentAlignment = Alignment.CenterStart,
        ) {
            BasicTextField(
                value = query,
                onValueChange = onQueryChange,
                modifier = Modifier.fillMaxWidth(),
                textStyle = messageStyle().copy(color = ink),
                cursorBrush = SolidColor(MaterialTheme.colorScheme.primary),
                maxLines = 6,
                onTextLayout = { lineCount = it.lineCount },
                keyboardOptions = KeyboardOptions(
                    capitalization = KeyboardCapitalization.None,
                    keyboardType = KeyboardType.Text,
                    imeAction = ImeAction.Search,
                ),
                keyboardActions = KeyboardActions(onSearch = { onNext() }),
                decorationBox = { inner ->
                    Box(contentAlignment = Alignment.CenterStart) {
                        if (query.isEmpty()) {
                            FittingText(
                                text = stringResource(R.string.search_in_session_hint),
                                style = messageStyle(),
                                color = ink.copy(alpha = Ui.hintAlpha),
                            )
                        }
                        inner()
                    }
                },
            )
        }
        Row(
            Modifier
                .align(if (grown) Alignment.BottomEnd else Alignment.CenterEnd)
                .heightIn(min = Ui.composerFieldMinHeight)
                .onSizeChanged { buttonsWidthPx = it.width },
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = if (matchCount == 0) "0/0" else "${matchIndex + 1}/$matchCount",
                style = MaterialTheme.typography.labelMedium.copy(fontFamily = FontFamily.Monospace),
                color = ink.copy(alpha = Ui.hintAlpha),
                modifier = Modifier.padding(horizontal = Ui.spaceXs),
            )
            IconButton(onClick = onPrevious, modifier = Modifier.size(Ui.composerButtonSize)) {
                Icon(
                    Icons.Default.KeyboardArrowUp,
                    contentDescription = stringResource(R.string.cd_search_previous),
                    tint = ink,
                )
            }
            IconButton(onClick = onNext, modifier = Modifier.size(Ui.composerButtonSize)) {
                Icon(
                    Icons.Default.KeyboardArrowDown,
                    contentDescription = stringResource(R.string.cd_search_next),
                    tint = ink,
                )
            }
            IconButton(onClick = onExit, modifier = Modifier.size(Ui.composerButtonSize)) {
                Icon(
                    Icons.Default.Close,
                    contentDescription = stringResource(R.string.cd_close),
                    tint = ink,
                )
            }
        }
    }
}

/**
 * One line of text that shrinks its font until it fits the width, so it never widens the field
 * beside it. With [cutStart], text that still does not fit at the smallest size drops characters
 * from its start behind an ellipsis, keeping its end.
 */
@Composable
private fun FittingText(text: String, style: TextStyle, color: Color, cutStart: Boolean = false) {
    val measurer = rememberTextMeasurer()
    BoxWithConstraints(Modifier.fillMaxWidth()) {
        val maxWidth = constraints.maxWidth
        val fitted = fittedStyle(measurer, text, style, maxWidth)
        val shown = if (cutStart) cutToFit(measurer, text, fitted, maxWidth) else text
        Text(
            shown,
            style = fitted,
            color = color,
            maxLines = 1,
            softWrap = false,
        )
    }
}

/** [text] as is when it fits [maxWidth], else an ellipsis and as much of its end as fits. */
private fun cutToFit(measurer: TextMeasurer, text: String, style: TextStyle, maxWidth: Int): String {
    if (measurer.measure(text, style).size.width <= maxWidth) return text
    var start = 1
    while (start < text.length && measurer.measure(ELLIPSIS + text.substring(start), style).size.width > maxWidth) {
        start++
    }
    return ELLIPSIS + text.substring(start)
}

private const val ELLIPSIS = "\u2026"

/** The largest font size, down to [MIN_FIT_SP], at which [text] fits [maxWidth] pixels on one line. */
private fun fittedStyle(measurer: TextMeasurer, text: String, style: TextStyle, maxWidth: Int): TextStyle {
    var size = if (style.fontSize.isSpecified) style.fontSize.value else MIN_FIT_SP
    while (size > MIN_FIT_SP && measurer.measure(text, style.copy(fontSize = size.sp)).size.width > maxWidth) {
        size -= FIT_STEP_SP
    }
    return style.copy(fontSize = size.sp)
}

private const val MIN_FIT_SP = 11f
private const val FIT_STEP_SP = 0.5f

/**
 * The send button: a circle with an arrow, without fill until there is something to send, then
 * the accent eases in (background and arrow cross-fade slowly, so it is gentle, not a pop). The
 * drawn circle sits inside its touch target. The composer and the Keys page share it.
 */
@Composable
internal fun SendCircleButton(
    enabled: Boolean,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
    onBounds: (Rect) -> Unit = {},
) {
    val background by animateColorAsState(
        targetValue = if (enabled) MaterialTheme.colorScheme.primary else Color.Transparent,
        animationSpec = tween(durationMillis = 320, easing = FastOutSlowInEasing),
        label = "sendBackground",
    )
    val tint by animateColorAsState(
        targetValue = if (enabled) MaterialTheme.colorScheme.onPrimary else MaterialTheme.colorScheme.onSurfaceVariant,
        animationSpec = tween(durationMillis = 320, easing = FastOutSlowInEasing),
        label = "sendTint",
    )
    IconButton(onClick = onClick, enabled = enabled, modifier = modifier.size(Ui.composerButtonSize)) {
        Box(
            Modifier
                .size(Ui.sendCircleSize)
                .onGloballyPositioned { onBounds(it.boundsInRoot()) }
                .clip(CircleShape)
                .background(background),
            contentAlignment = Alignment.Center,
        ) {
            Icon(Icons.Default.ArrowUpward, contentDescription = stringResource(R.string.cd_send), tint = tint)
        }
    }
}

/** The part of a suggestion shown after the draft, and whether more of it follows. */
private class Ghost(val text: String, val more: Boolean)

/**
 * The part of [suggestion] to show after [draft]: from the end of the draft to the end of the
 * line it falls on as the field lays it out, [widthPx] wide, so a long line wrapped over several
 * on screen shows its first, and a line break ends it too. Written up to there by hand, the next
 * call shows the next line, and so on to the end.
 */
private fun visibleGhost(
    measurer: TextMeasurer,
    style: TextStyle,
    widthPx: Int,
    draft: String,
    suggestion: String?,
): Ghost? {
    val step = suggestionStep(draft, suggestion) ?: return null
    val moreLines = suggestion != null && suggestionHasMore(draft, suggestion, step)
    if (widthPx <= 0) return Ghost(step, moreLines)
    val whole = draft + step
    val layout = measurer.measure(AnnotatedString(whole), style, constraints = Constraints(maxWidth = widthPx))
    // A step that opens with a line break starts on the line after it.
    val start = draft.length + if (step.startsWith("\n")) 1 else 0
    // A draft that fills its line to the edge would have the suggestion wrap onto a line of its
    // own. The end of that line would then no longer be the end of the text, and a tap or a drag
    // to it could only reach the place before its last character. No suggestion is shown then.
    if (draft.isNotEmpty() && !step.startsWith("\n") &&
        layout.getLineForOffset(draft.length) > layout.getLineForOffset(draft.length - 1)
    ) {
        return null
    }
    val line = layout.getLineForOffset(start.coerceAtMost(whole.length - 1))
    val end = layout.getLineEnd(line).coerceIn(draft.length + 1, whole.length)
    return Ghost(whole.substring(draft.length, end), moreLines || end < whole.length)
}

/**
 * Shows [ghost] after the end of the text, in [colour], as if it were part of it: laid out with
 * it, so it starts right after its last character. An ellipsis says more follows; Tab still takes
 * all of it. The cursor and the selection never enter it.
 */
private fun ghostTail(ghost: Ghost?, colour: Color): VisualTransformation {
    if (ghost == null) return VisualTransformation.None
    val tail = if (ghost.more) ghost.text + GHOST_MORE else ghost.text
    return VisualTransformation { text ->
        val shown = buildAnnotatedString {
            append(text)
            withStyle(SpanStyle(color = colour)) { append(tail) }
        }
        TransformedText(
            shown,
            object : OffsetMapping {
                override fun originalToTransformed(offset: Int) = offset
                override fun transformedToOriginal(offset: Int) = offset.coerceAtMost(text.length)
            },
        )
    }
}

/** The caret drawn at a line's end: as wide as the field's own, blinking at its pace. */
private val CARET_WIDTH = 2.dp
private const val CARET_BLINK_MS = 500
/** How soon after a tap the field's own answer to it may still come. */
private const val SAME_TAP_MS = 400L

/** Marks a suggestion that goes on past the line shown. */
private const val GHOST_MORE = "\u2026"

/** How long the composer takes to grow or shrink to a new height. */
private const val COMPOSER_RESIZE_MS = 240
