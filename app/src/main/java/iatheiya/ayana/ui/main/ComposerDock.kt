package iatheiya.ayana.ui.main

import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.input.nestedscroll.NestedScrollConnection
import androidx.compose.ui.input.nestedscroll.NestedScrollSource
import androidx.compose.ui.input.nestedscroll.nestedScroll
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.scaleIn
import androidx.compose.animation.scaleOut
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.material.icons.filled.KeyboardArrowDown
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.unit.IntOffset
import iatheiya.ayana.ui.common.pressWash
import kotlin.math.roundToInt
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.ime
import androidx.compose.foundation.layout.navigationBars
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.material.icons.Icons
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.key
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.layout.layout
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalFocusManager
import androidx.compose.ui.platform.LocalSoftwareKeyboardController
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import iatheiya.ayana.R
import iatheiya.ayana.ui.MainViewModel
import iatheiya.ayana.ui.UiState
import iatheiya.ayana.ui.liquid.LiquidBackdrop
import iatheiya.ayana.ui.liquid.LocalLiquidBackdrop
import iatheiya.ayana.ui.liquid.gapBlurSource
import iatheiya.ayana.ui.liquid.rememberGapBlur
import iatheiya.ayana.ui.liquid.sharedGap
import iatheiya.ayana.ui.liquid.liquidGlass
import iatheiya.ayana.ui.theme.Ui

/**
 * The single wiring for the bottom panel (InputBar + key row). Used by both
 * the active-session and the empty states — there is exactly one place that
 * binds the composer to the ViewModel here, instead of the old copy-paste
 * of the whole block.
 */
@Composable
internal fun BottomBar(
    viewModel: MainViewModel,
    state: UiState,
    composerBackdrop: LiquidBackdrop?,
    onSendBounds: (Rect) -> Unit,
    onPanelBounds: (Rect) -> Unit,
    onAttach: () -> Unit,
    caretHidden: Boolean,
    modifier: Modifier = Modifier,
) {
    // One column aligned to the bottom edge: the composer sits directly above
    // the key row. Without this modifier both children fell to the top-start
    // corner of the screen.
    val keyRowShown = state.workspace.settings.keyRowVisible && state.workspace.search == null
    // The words, read here and not by the screen around: a typed letter is the composer's alone.
    val composer by viewModel.composer.collectAsState()
    val selection by viewModel.composerSelection.collectAsState()
    val draft = if (composer.sessionId == state.workspace.currentSessionId) composer.draft else ""
    val suggestion = if (state.workspace.search == null) composer.suggestion else null
    val current = state.workspace.sessions.firstOrNull { it.id == state.workspace.currentSessionId }
    // With the key row shown, the panel and the keys are one glass container:
    // rounded on top, flat at the bottom, one lens over both, so they refract as one surface.
    // The search has no key row under it: it floats on its own, like the composer without keys.
    val docked = keyRowShown
    val flight = LocalMessageFlight.current
    // It spills just past the left, right and bottom screen edges, so its rim lies off screen there
    // and only the rounded top edge shows one. Only just: the further out, the less of the bend at
    // its ends is on screen.
    val container = if (docked) {
        Modifier
            .padding(top = COMPOSER_GAP)
            .bleedPastEdges(DOCK_BLEED)
            .liquidGlass(composerBackdrop, DockedPanelShape, Ui.panelRadius, bottomCornerRadius = 0.dp)
            .padding(start = DOCK_BLEED, end = DOCK_BLEED, bottom = DOCK_BLEED)
    } else {
        Modifier
    }
    Column(modifier = modifier.then(container)) {
        InputBar(
            draft = draft,
            suggestion = suggestion,
            onDraftChange = viewModel::onComposerTextChange,
            onSend = {
                // Where the words stood, for the message to fly out from.
                if (draft.isNotBlank()) flight?.takeOff()
                viewModel.sendDraft()
            },
            onExpandEditor = { viewModel.setEditorExpanded(true) },
            onAddClick = { onAttach() },
            // The field shows the words as typed; the search follows once typing pauses.
            search = state.workspace.search?.let { s -> state.searchTyped?.let { s.copy(query = it) } ?: s },
            onSearchQueryChange = viewModel::updateSearchQuery,
            onSearchNext = viewModel::nextSearchMatch,
            onSearchPrevious = viewModel::previousSearchMatch,
            onExitSearch = viewModel::exitSearch,
            searchHasMore = current?.hasEarlier == true,
            enterSends = state.workspace.settings.enterSends,
            selection = selection,
            onSelectionChange = viewModel::setComposerSelection,
            composerBackdrop = composerBackdrop,
            directory = current?.directory,
            running = current?.running == true,
            bareKeys = current?.takesBareKeys == true,
            onBareBackspace = { viewModel.sendDirectText(BACKSPACE) },
            docked = keyRowShown,
            caretHidden = caretHidden,
            onSendBounds = onSendBounds,
            onPanelBounds = onPanelBounds,
        )
        if (keyRowShown) {
            // This line and those between the keys share one blur, made once under all of them.
            val gaps = rememberGapBlur()
            Column(Modifier.gapBlurSource(composerBackdrop, gaps)) {
                // The line between the composer and the keys, like the dividers in the settings cards,
                // made of strong blur rather than a cut, so nothing behind it can be read.
                Box(
                    Modifier
                        .fillMaxWidth()
                        .height(DOCK_GAP)
                        .sharedGap(composerBackdrop, gaps),
                )
                val keys = remember(state.workspace.customKeys) {
                    effectiveKeyRow(state.workspace.customKeys).map { it.toTerminalKey() }
                }
                KeyRow(
                    keys = keys,
                    gaps = gaps,
                    stickyCtrl = state.stickyCtrl,
                    stickyAlt = state.stickyAlt,
                    stickyPrefix = state.stickyPrefix,
                    suggestionActive = suggestion != null,
                    onInsert = viewModel::insertIntoDraft,
                    onSendBytes = viewModel::sendDirectText,
                    onCursor = viewModel::pressCursorKey,
                    onAcceptSuggestion = viewModel::acceptSuggestion,
                    onToggleStickyCtrl = viewModel::toggleStickyCtrl,
                    onConsumeStickyCtrl = viewModel::consumeStickyCtrl,
                    onToggleStickyAlt = viewModel::toggleStickyAlt,
                    onConsumeStickyAlt = viewModel::consumeStickyAlt,
                    onToggleStickyPrefix = viewModel::toggleStickyPrefix,
                    onConsumeStickyPrefix = viewModel::consumeStickyPrefix,
                    // The navigation bar's room is part of the row, so its separators reach the edge.
                    // While the keyboard is up it covers the bar, and the screen already moved up.
                    bottomTail = navigationBarTail(),
                    rows = state.workspace.settings.keyRows,
                    cols = state.workspace.settings.keyCols,
                    glass = false,
                )
            }
        }
    }
}

/** How long after one shell's end the ends of others go unannounced. */
internal const val EXIT_TOAST_QUIET_MS = 5_000L

internal val DOCK_BLEED = 2.dp
internal val DOCK_GAP = 3.dp

/** Widens the element by [bleed] on the left, right and bottom without moving its content area in the layout. */
internal fun Modifier.bleedPastEdges(bleed: Dp): Modifier = layout { measurable, constraints ->
    val extra = bleed.roundToPx()
    val placeable = measurable.measure(
        constraints.copy(
            minWidth = constraints.minWidth + extra * 2,
            maxWidth = if (constraints.hasBoundedWidth) constraints.maxWidth + extra * 2 else constraints.maxWidth,
        ),
    )
    layout(placeable.width - extra * 2, (placeable.height - extra).coerceAtLeast(0)) {
        placeable.place(-extra, 0)
    }
}

/**
 * A drag through the chat while the keyboard is up puts the keyboard away and lets go of the
 * composer, as messengers do. Only the finger counts: a fling already under way or a scroll the
 * app makes itself leaves the keyboard where it is.
 */
@Composable
internal fun Modifier.hidesKeyboardOnScroll(enabled: Boolean): Modifier {
    if (!enabled) return this
    val focusManager = LocalFocusManager.current
    val keyboard = LocalSoftwareKeyboardController.current
    val density = LocalDensity.current
    val ime = WindowInsets.ime
    // Only a finger on the list hides it: the list moving by itself (a search bringing a match
    // into view) is reported the same way as a drag, and must leave the keyboard where it is.
    val touch = remember { BooleanArray(1) }
    val connection = remember(focusManager, keyboard, density, ime) {
        object : NestedScrollConnection {
            override fun onPreScroll(available: Offset, source: NestedScrollSource): Offset {
                if (touch[0] && source == NestedScrollSource.UserInput && available.y != 0f && ime.getBottom(density) > 0) {
                    keyboard?.hide()
                    focusManager.clearFocus()
                }
                return Offset.Zero
            }
        }
    }
    return pointerInput(Unit) {
        awaitPointerEventScope {
            while (true) {
                val event = awaitPointerEvent(PointerEventPass.Initial)
                touch[0] = event.changes.any { it.pressed }
            }
        }
    }.nestedScroll(connection)
}

/**
 * The navigation bar's height not already taken by the keyboard's inset, read when asked (while
 * laid out): the keyboard changes it on every frame it slides by.
 */
@Composable
internal fun navigationBarTail(): () -> Dp {
    val density = LocalDensity.current
    val bars = WindowInsets.navigationBars
    val ime = WindowInsets.ime
    return remember(density, bars, ime) {
        { with(density) { (bars.getBottom(density) - ime.getBottom(density)).coerceAtLeast(0).toDp() } }
    }
}

/** Room between the jump-down button and the top of the panel below it. */
internal val JUMP_GAP = 12.dp

@Composable
internal fun JumpDownButton(
    visible: Boolean,
    /** Where it goes, read as it is placed. */
    centreX: () -> Float,
    panelTop: () -> Float,
    origin: () -> Offset,
    onClick: () -> Unit,
) {
    AnimatedVisibility(
        visible = visible,
        enter = fadeIn(tween(160)) + scaleIn(tween(200), initialScale = 0.7f),
        exit = fadeOut(tween(120)) + scaleOut(tween(160), targetScale = 0.7f),
        modifier = Modifier.offset {
            val size = Ui.sendCircleSize.roundToPx()
            IntOffset(
                (centreX() - origin().x - size / 2f).roundToInt(),
                (panelTop() - origin().y - JUMP_GAP.toPx() - size).roundToInt(),
            )
        },
    ) {
        val source = remember { MutableInteractionSource() }
        Box(
            Modifier
                .size(Ui.sendCircleSize)
                .clip(CircleShape)
                .liquidGlass(LocalLiquidBackdrop.current, CircleShape, Ui.sendCircleSize / 2)
                .pressWash(source)
                .clickable(interactionSource = source, indication = null, onClick = onClick),
            contentAlignment = Alignment.Center,
        ) {
            Icon(
                Icons.Default.KeyboardArrowDown,
                contentDescription = stringResource(R.string.cd_scroll_down),
                tint = MaterialTheme.colorScheme.onSurface,
            )
        }
    }
}
