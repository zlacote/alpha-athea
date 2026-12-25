package iatheiya.ayana.ui.main

import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.RepeatMode
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.infiniteRepeatable
import androidx.compose.animation.core.rememberInfiniteTransition
import androidx.compose.animation.core.tween
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.State
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.runtime.snapshotFlow
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.layout.positionInRoot
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.toSize
import iatheiya.ayana.ui.theme.Ui
import iatheiya.ayana.ui.theme.codeStyle
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.collectLatest

/**
 * The blinking cursor of a running answer, shared by its place in the chat ([BlinkingCursor]) and
 * the screen ([CursorLight]). The chat lies in the backdrop that every glass on the screen bends
 * and blurs, and a change anywhere in it has all of that glass drawn anew; a cursor blinking there
 * kept the whole screen drawing on every frame for as long as a command ran, with nothing moving
 * but the cursor. So while it stands still, in the open, it is lifted out: the same cursor, in the
 * same place, drawn over the chat. Moving with the text, or under a panel or a soft edge, it is
 * drawn in the chat, where it belongs.
 */
internal class CursorSpot {
    /** Where the cursor stands, in the root, once it has stood there a moment; else null. */
    var at: Rect? by mutableStateOf(null)

    /** How bright the blink is now. */
    var blink: State<Float>? by mutableStateOf(null)

    /** Whether nothing but the chat is at a place on the screen. */
    var inTheOpen: (Rect) -> Boolean = { false }

    /** Drawn over the chat now, and so not in it. */
    val lifted: Boolean get() = blink != null && at?.let(inTheOpen) == true
}

internal val LocalCursorSpot = staticCompositionLocalOf<CursorSpot?> { null }

/** The cursor after the text of a running answer. */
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
    val spot = LocalCursorSpot.current
    val place = remember { mutableStateOf<Rect?>(null) }
    if (spot != null) {
        LaunchedEffect(spot) {
            snapshotFlow { place.value }.collectLatest {
                delay(STANDS_STILL_MS)
                spot.at = it
            }
        }
        DisposableEffect(spot, alpha) {
            spot.blink = alpha
            onDispose {
                if (spot.blink === alpha) {
                    spot.blink = null
                    spot.at = null
                }
            }
        }
    }
    CursorGlyph(
        Modifier
            .onGloballyPositioned {
                val now = Rect(it.positionInRoot(), it.size.toSize())
                if (now != place.value) {
                    place.value = now
                    spot?.at = null
                }
            }
            // Read while drawing, so the blink repaints without recomposing.
            .graphicsLayer { this.alpha = if (spot?.lifted == true) 0f else alpha.value },
    )
}

/**
 * Draws the cursor of [spot] over the chat while it stands in the open: below [top] and above
 * [bottom] of this screen, which is at [origin] in the root. Put it over the backdrop, not in it.
 */
@Composable
internal fun CursorLight(spot: CursorSpot, origin: () -> Offset, top: Dp, bottom: () -> Int) {
    val topPx = with(LocalDensity.current) { top.toPx() }
    val size = remember { mutableStateOf(Size.Zero) }
    spot.inTheOpen = { at ->
        val from = origin().y
        at.top >= from + topPx && at.bottom <= from + size.value.height - bottom()
    }
    Box(Modifier.fillMaxSize().onSizeChanged { size.value = it.toSize() }) {
        val blink = spot.blink
        if (blink != null) {
            CursorGlyph(
                Modifier.graphicsLayer {
                    val at = spot.at
                    if (at == null || !spot.lifted) {
                        alpha = 0f
                    } else {
                        val from = origin()
                        translationX = at.left - from.x
                        translationY = at.top - from.y
                        alpha = blink.value
                    }
                },
            )
        }
    }
}

@Composable
private fun CursorGlyph(modifier: Modifier) {
    Text(
        text = "\u258A",
        style = codeStyle(),
        color = MaterialTheme.colorScheme.primary,
        modifier = modifier.padding(top = Ui.keyRowPaddingV),
    )
}

/** How long the cursor must stand still before it is lifted out of the chat. */
private const val STANDS_STILL_MS = 200L
