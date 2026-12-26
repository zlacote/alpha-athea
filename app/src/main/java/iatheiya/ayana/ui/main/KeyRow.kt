package iatheiya.ayana.ui.main

import androidx.compose.foundation.interaction.InteractionSource
import androidx.compose.foundation.interaction.PressInteraction
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.MutableState
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.rememberUpdatedState
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.collectLatest
import iatheiya.ayana.ui.liquid.sharedGap

import iatheiya.ayana.ui.liquid.GapBlur


import androidx.compose.foundation.layout.size
import androidx.compose.material3.Icon
import androidx.compose.material.icons.filled.ArrowDropDown
import androidx.compose.material.icons.filled.ArrowDropUp
import androidx.compose.material.icons.automirrored.filled.ArrowRight
import androidx.compose.material.icons.automirrored.filled.ArrowLeft
import androidx.compose.material.icons.Icons
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.tween
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.RectangleShape
import androidx.compose.ui.hapticfeedback.HapticFeedbackType
import androidx.compose.ui.platform.LocalHapticFeedback
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import iatheiya.ayana.data.CustomKey
import iatheiya.ayana.data.KeyKind
import iatheiya.ayana.ui.common.EqualCellGrid
import iatheiya.ayana.ui.common.pressWash
import iatheiya.ayana.ui.liquid.LocalLiquidBackdrop
import iatheiya.ayana.ui.liquid.liquidGlass
import iatheiya.ayana.ui.theme.AccentColor
import iatheiya.ayana.ui.theme.Ui
import iatheiya.ayana.ui.theme.contentOn
import iatheiya.ayana.util.isCtrlCombinable
import iatheiya.ayana.util.toControlChar

enum class KeyActionKind {
    /** Plain text appended to the editor draft. */
    INSERT_INTO_DRAFT,

    /** Bytes sent straight to the terminal, bypassing the editor entirely. */
    SEND_TO_TERMINAL,

    /** Arms the sticky Ctrl modifier for the next combinable key. */
    TOGGLE_STICKY_CTRL,

    /** Arms the sticky Alt modifier (ESC prefix) for the next key. */
    TOGGLE_STICKY_ALT,
}

/**
 * The navigation keys. A running program gets their bytes. An idle prompt uses them itself: up and
 * down walk the sent commands, left, right, home and end move the caret in the composer, and the
 * page keys scroll the transcript.
 */
enum class CursorKey(val sequence: String) {
    UP("\u001B[A"),
    DOWN("\u001B[B"),
    RIGHT("\u001B[C"),
    LEFT("\u001B[D"),
    HOME("\u001B[H"),
    END("\u001B[F"),
    PAGE_UP("\u001B[5~"),
    PAGE_DOWN("\u001B[6~");

    /** Held, it goes on; Home and End have nowhere further to go. */
    val repeats: Boolean get() = this != HOME && this != END

    companion object {
        /** The cursor key whose bytes are [payload], or null for any other key. */
        fun of(payload: String): CursorKey? = entries.firstOrNull { it.sequence == payload }
    }
}

/**
 * Ctrl+L. While no command runs it clears the screen; a running program gets it as its redraw key.
 */
const val FORM_FEED = "\u000C"

data class TerminalKey(
    val label: String,
    val kind: KeyActionKind,
    val payload: String = "",
    /** A sticky key latches when pressed and prefixes its payload onto the next key. */
    val sticky: Boolean = false,
    /** A locked sticky key stays armed for every following key until it is pressed again. */
    val lock: Boolean = false,
)

object DefaultKeys {
    val CTRL = TerminalKey("CTRL", KeyActionKind.TOGGLE_STICKY_CTRL)
    val ALT = TerminalKey("ALT", KeyActionKind.TOGGLE_STICKY_ALT)
    val ESC = TerminalKey("ESC", KeyActionKind.SEND_TO_TERMINAL, "\u001B")
    val TAB = TerminalKey("TAB", KeyActionKind.SEND_TO_TERMINAL, "\t")
    val UP = TerminalKey("↑", KeyActionKind.SEND_TO_TERMINAL, CursorKey.UP.sequence)
    val DOWN = TerminalKey("↓", KeyActionKind.SEND_TO_TERMINAL, CursorKey.DOWN.sequence)
    val LEFT = TerminalKey("←", KeyActionKind.SEND_TO_TERMINAL, CursorKey.LEFT.sequence)
    val RIGHT = TerminalKey("→", KeyActionKind.SEND_TO_TERMINAL, CursorKey.RIGHT.sequence)
    val HOME = TerminalKey("HOME", KeyActionKind.SEND_TO_TERMINAL, CursorKey.HOME.sequence)
    val END = TerminalKey("END", KeyActionKind.SEND_TO_TERMINAL, CursorKey.END.sequence)
    val PAGE_UP = TerminalKey("PGUP", KeyActionKind.SEND_TO_TERMINAL, CursorKey.PAGE_UP.sequence)
    val PAGE_DOWN = TerminalKey("PGDN", KeyActionKind.SEND_TO_TERMINAL, CursorKey.PAGE_DOWN.sequence)
    val SLASH = TerminalKey("/", KeyActionKind.INSERT_INTO_DRAFT, "/")
    val DASH = TerminalKey("-", KeyActionKind.INSERT_INTO_DRAFT, "-")
    val PIPE = TerminalKey("|", KeyActionKind.INSERT_INTO_DRAFT, "|")
    val TILDE = TerminalKey("~", KeyActionKind.INSERT_INTO_DRAFT, "~")

    private fun function(n: Int, sequence: String) = TerminalKey("F$n", KeyActionKind.SEND_TO_TERMINAL, sequence)

    // Two rows of seven on the screen: what a shell asks for most and a phone keyboard hides.
    // The keys it has no key for at all (Esc, Tab, Ctrl, Alt, the arrows, Home, End), and the
    // symbols it keeps a page or two away: | for pipes, ~ for home, / for paths, - for every flag.
    // A swipe to the left brings the second screen of the row: the function keys that programs
    // like htop and mc use, six to a row, and paging at the end.
    //   ESC  |     ~    HOME  ↑  END  /    F1  F2  F3  F4  F5   F6   PGUP
    //   TAB  CTRL  ALT  ←     ↓  →    -    F7  F8  F9  F10 F11  F12  PGDN
    // The grid is column-major, so the list runs down each column in turn. Ctrl and Alt are
    // modifiers: press one, then the next key, from the row or the keyboard, combines with it.
    val row = listOf(
        ESC, TAB,
        PIPE, CTRL,
        TILDE, ALT,
        HOME, LEFT,
        UP, DOWN,
        END, RIGHT,
        SLASH, DASH,
        function(1, "\u001BOP"), function(7, "\u001B[18~"),
        function(2, "\u001BOQ"), function(8, "\u001B[19~"),
        function(3, "\u001BOR"), function(9, "\u001B[20~"),
        function(4, "\u001BOS"), function(10, "\u001B[21~"),
        function(5, "\u001B[15~"), function(11, "\u001B[23~"),
        function(6, "\u001B[17~"), function(12, "\u001B[24~"),
        PAGE_UP, PAGE_DOWN,
    )
}

/** The key row as the user sees it: their stored keys, or the built-in row until they change it. */
fun effectiveKeyRow(stored: List<CustomKey>): List<CustomKey> =
    stored.ifEmpty { DefaultKeys.row.map { it.toCustomKey() } }

fun CustomKey.toTerminalKey(): TerminalKey = TerminalKey(
    // FN, from rows kept before it went (the function keys moved to the row's second screen),
    // is Alt now, which took its place.
    label = if (kind == KeyKind.FN) DefaultKeys.ALT.label else label,
    kind = when (kind) {
        KeyKind.INSERT -> KeyActionKind.INSERT_INTO_DRAFT
        KeyKind.SEND -> KeyActionKind.SEND_TO_TERMINAL
        KeyKind.CTRL -> KeyActionKind.TOGGLE_STICKY_CTRL
        KeyKind.ALT, KeyKind.FN -> KeyActionKind.TOGGLE_STICKY_ALT
    },
    payload = payload,
    sticky = sticky,
    lock = lock,
)

private fun TerminalKey.toCustomKey(): CustomKey = CustomKey(
    label = label,
    payload = payload,
    kind = when (kind) {
        KeyActionKind.INSERT_INTO_DRAFT -> KeyKind.INSERT
        KeyActionKind.SEND_TO_TERMINAL -> KeyKind.SEND
        KeyActionKind.TOGGLE_STICKY_CTRL -> KeyKind.CTRL
        KeyActionKind.TOGGLE_STICKY_ALT -> KeyKind.ALT
    },
)

@Composable
fun KeyRow(
    keys: List<TerminalKey>,
    stickyCtrl: Boolean,
    stickyAlt: Boolean,
    stickyPrefix: String?,
    suggestionActive: Boolean,
    onInsert: (String) -> Unit,
    onSendBytes: (String) -> Unit,
    onCursor: (CursorKey) -> Unit,
    onAcceptSuggestion: () -> Unit,
    onToggleStickyCtrl: () -> Unit,
    onConsumeStickyCtrl: () -> Unit,
    onToggleStickyAlt: () -> Unit,
    onConsumeStickyAlt: () -> Unit,
    onToggleStickyPrefix: (payload: String, lock: Boolean) -> Unit,
    onConsumeStickyPrefix: () -> Unit,
    modifier: Modifier = Modifier,
    /** The blur its lines show, made around it. */
    gaps: GapBlur,
    rows: Int = 1,
    cols: Int = Ui.keyVisibleCount,
    /** False when the row sits inside a container that already draws the glass. */
    glass: Boolean = true,
    /** Room under the keys for the navigation bar; the separators run on through it. */
    bottomTail: () -> Dp = { 0.dp },
) {
    // Fixed bar with thin equal-width cells — not floating chips. The cell
    // width is owned by EqualCellGrid, so KeyRow carries no viewport logic
    // itself. One grid, one scroll state, one place to reason about.
    val backdrop = LocalLiquidBackdrop.current
    Surface(
        color = Color.Transparent,
        contentColor = MaterialTheme.colorScheme.onSurface,
        modifier = modifier
            .fillMaxWidth()
            .then(
                if (glass) {
                    Modifier.liquidGlass(LocalLiquidBackdrop.current, RectangleShape, 0.dp, lit = false, flat = true)
                } else {
                    Modifier
                },
            ),
    ) {
        EqualCellGrid(
            items = keys,
            rows = rows,
            columnsVisible = cols,
            cellHeight = Ui.keyMinHeight,
            separatorWidth = Ui.keySeparatorWidth,
            contentPaddingH = Ui.keyRowPaddingH,
            // No room above or below the keys: the separators meet the line over the row and run
            // down to the screen's edge.
            contentPaddingV = 0.dp,
            tail = bottomTail,
            modifier = Modifier.fillMaxWidth(),
            // Between keys, thin lines of strong blur: the row reads as separate keys of one
            // panel. Only between keys, none along the outer edges.
            separator = { Box(Modifier.fillMaxSize().sharedGap(backdrop, gaps)) },
            rowSeparator = { Box(Modifier.fillMaxSize().sharedGap(backdrop, gaps)) },
            cell = { key ->
                val selected = (key.kind == KeyActionKind.TOGGLE_STICKY_CTRL && stickyCtrl) ||
                    (key.kind == KeyActionKind.TOGGLE_STICKY_ALT && stickyAlt) ||
                    (key.sticky && stickyPrefix == key.payload)
                KeyCell(key = key, selected = selected, repeats = !key.sticky && CursorKey.of(key.payload)?.repeats == true) {
                    // A sticky key does not fire itself: it latches its payload as the prefix the
                    // next key will carry (a user-made modifier). Pressing it again unlatches.
                    if (key.sticky) {
                        onToggleStickyPrefix(key.payload, key.lock)
                        return@KeyCell
                    }
                    when (key.kind) {
                        KeyActionKind.INSERT_INTO_DRAFT -> {
                            onInsert(key.payload)
                            if (stickyPrefix != null) onConsumeStickyPrefix()
                        }

                        KeyActionKind.SEND_TO_TERMINAL -> {
                            if (key == DefaultKeys.TAB && suggestionActive) {
                                onAcceptSuggestion()
                                return@KeyCell
                            }
                            val cursor = CursorKey.of(key.payload)
                            if (cursor != null) {
                                onCursor(cursor)
                                return@KeyCell
                            }
                            // Ctrl folds a letter to its control char; Alt prefixes ESC; a sticky
                            // prefix leads. Each modifier is consumed once it has combined here.
                            val ch = key.payload.singleOrNull()
                            val combinable = ch?.isCtrlCombinable() == true
                            val base = if (stickyCtrl && combinable && ch != null) {
                                ch.toControlChar().toString()
                            } else {
                                key.payload
                            }
                            val withAlt = if (stickyAlt) "\u001B" + base else base
                            onSendBytes(if (stickyPrefix != null) stickyPrefix + withAlt else withAlt)
                            if (stickyCtrl && combinable && ch != null) onConsumeStickyCtrl()
                            if (stickyAlt) onConsumeStickyAlt()
                            if (stickyPrefix != null) onConsumeStickyPrefix()
                        }

                        KeyActionKind.TOGGLE_STICKY_CTRL -> onToggleStickyCtrl()

                        KeyActionKind.TOGGLE_STICKY_ALT -> onToggleStickyAlt()
                    }
                }
            },
        )
    }
}

/**
 * One off-canvas key cell (rendered inside [EqualCellGrid]): autoshrinks to
 * fit 4-5 chars on a line, never wraps.
 */
@Composable
private fun KeyCell(
    key: TerminalKey,
    selected: Boolean,
    /** Held down, it is pressed again and again, faster and faster, as on a keyboard. */
    repeats: Boolean,
    onClick: () -> Unit,
) {
    // Two layers, one per state: the armed wash fades with the sticky Ctrl state, the press wash
    // with the finger. No material ripple, so a press never replays on top of the armed state.
    val source = remember { MutableInteractionSource() }
    val haptic = LocalHapticFeedback.current
    val held = remember { mutableStateOf(false) }
    if (repeats) RepeatWhileHeld(source, held, onClick)
    val armed by animateFloatAsState(
        targetValue = if (selected) 1f else 0f,
        animationSpec = tween(durationMillis = 160),
        label = "armed",
    )
    Box(
        Modifier
            .fillMaxSize()
            // The armed fill is the bright accent, not the container tone: the container tone is
            // the same grey the solid key row uses with glass off, so it would vanish there.
            .background(keyArmedFill().copy(alpha = armed))
            .pressWash(source)
            .clickable(
                interactionSource = source,
                indication = null,
                onClick = {
                    // Held, it has done its work by the time the finger leaves.
                    if (!held.value) {
                        haptic.performHapticFeedback(HapticFeedbackType.TextHandleMove)
                        onClick()
                    }
                },
            )
            .padding(horizontal = Ui.keyPaddingH),
        contentAlignment = Alignment.Center,
    ) {
        KeyFaceText(key.label, selected)
    }
}

/** Presses a key (or a button) on while the finger stays on it, faster and faster. [held] tells that it did, until the next press. */
@Composable
internal fun RepeatWhileHeld(source: InteractionSource, held: MutableState<Boolean>, press: () -> Unit) {
    val current by rememberUpdatedState(press)
    val haptic = LocalHapticFeedback.current
    LaunchedEffect(source) {
        source.interactions.collectLatest { interaction ->
            if (interaction !is PressInteraction.Press) return@collectLatest
            held.value = false
            delay(HOLD_DELAY_MS)
            held.value = true
            haptic.performHapticFeedback(HapticFeedbackType.TextHandleMove)
            var pause = REPEAT_FIRST_MS
            while (true) {
                current()
                delay(pause.toLong())
                pause = (pause * REPEAT_SPEED_UP).coerceAtLeast(REPEAT_LAST_MS)
            }
        }
    }
}

private const val HOLD_DELAY_MS = 380L
private const val REPEAT_FIRST_MS = 110f
private const val REPEAT_LAST_MS = 28f
private const val REPEAT_SPEED_UP = 0.93f

/**
 * A key's label exactly as the key row draws it. The key editor on the Keys page draws its keys
 * with this too, so the preview is the row itself rather than a look-alike.
 */
@Composable
internal fun KeyFaceText(label: String, selected: Boolean) {
    val ink = if (selected) contentOn(keyArmedFill()) else MaterialTheme.colorScheme.onSurface
    // The arrows are drawn as icons of one size: as characters, each font draws them at its own
    // size and weight, and → came out far larger than ←.
    val arrow = ARROW_ICONS[label]
    if (arrow != null) {
        Icon(arrow, contentDescription = label, tint = ink, modifier = Modifier.size(ARROW_SIZE))
        return
    }
    val fontSize = when (label.length) {
        0, 1, 2 -> 17.sp
        3 -> 15.sp
        4 -> 14.sp
        else -> 12.sp
    }
    Text(
        text = label,
        style = MaterialTheme.typography.labelLarge.copy(
            fontFamily = FontFamily.Monospace,
            fontSize = fontSize,
            lineHeight = 18.sp,
        ),
        color = ink,
        textAlign = TextAlign.Center,
        maxLines = 1,
        softWrap = false,
        overflow = androidx.compose.ui.text.style.TextOverflow.Clip,
    )
}

// Plain triangles, one set, so the four read alike.
private val ARROW_ICONS = mapOf(
    "←" to Icons.AutoMirrored.Filled.ArrowLeft,
    "→" to Icons.AutoMirrored.Filled.ArrowRight,
    "↑" to Icons.Filled.ArrowDropUp,
    "↓" to Icons.Filled.ArrowDropDown,
)
private val ARROW_SIZE = 30.dp

/** The fill of an armed (or carried) key: the chosen accent, or white without one. */
@Composable
internal fun keyArmedFill(): Color = AccentColor.shown ?: MaterialTheme.colorScheme.primary
