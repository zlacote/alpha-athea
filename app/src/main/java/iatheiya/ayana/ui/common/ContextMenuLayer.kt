package iatheiya.ayana.ui.common

import androidx.activity.compose.BackHandler
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.runtime.snapshotFlow
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Rect
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.Layout
import androidx.compose.ui.layout.LayoutCoordinates
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.positionInRoot
import androidx.compose.ui.unit.dp

/**
 * A context menu to show next to [anchor] (window coordinates), with its items. With [touch], the
 * point the finger held (window coordinates too), the menu opens from that point instead.
 */
class ContextMenuRequest(
    val anchor: Rect,
    val touch: Offset? = null,
    val content: @Composable AyanaMenuScope.() -> Unit,
)

/**
 * Where the last touch on an element went down, so a long press can open its menu at the finger.
 * Attach it with [Modifier.remembersPress] next to the element's click handling.
 */
class PressPoint {
    private var local: Offset? = null
    private var coordinates: LayoutCoordinates? = null

    /** The point last pressed, in window coordinates; null before the first press. */
    val inRoot: Offset?
        get() {
            val point = local ?: return null
            val layout = coordinates?.takeIf { it.isAttached } ?: return null
            return layout.localToRoot(point)
        }

    internal fun pressed(at: Offset) {
        local = at
    }

    internal fun placed(at: LayoutCoordinates) {
        coordinates = at
    }
}

/** Notes where each touch goes down on this element, without taking the touch from anyone. */
fun Modifier.remembersPress(point: PressPoint): Modifier = this
    .onGloballyPositioned(point::placed)
    .pointerInput(point) {
        awaitEachGesture {
            point.pressed(awaitFirstDown(requireUnconsumed = false, pass = PointerEventPass.Initial).position)
        }
    }

/** The one context menu of a screen: whoever is long-pressed asks for it here. */
class ContextMenuState {
    var request by mutableStateOf<ContextMenuRequest?>(null)
        private set

    fun show(request: ContextMenuRequest) {
        this.request = request
    }

    fun dismiss() {
        request = null
    }
}

val LocalContextMenu = staticCompositionLocalOf<ContextMenuState?> { null }

private val EDGE_MARGIN = 12.dp
private val ANCHOR_GAP = 6.dp

/**
 * Draws the screen's context menu in the screen itself, not in a popup window: a popup cannot see
 * what lies under it, so it could never be glass. Here the menu is the same glass panel, with the
 * same colour, as the menu of the top bar.
 *
 * Opened by a long press, one of its corners sits under the finger and it opens away from the
 * nearest corner of the screen: held low on the right, its lower right corner is at the finger and
 * it grows up and to the left, so it stays by the finger and in view. Without a touch point it
 * opens under its anchor (above when there is no room), right-aligned with it. Either way it is
 * kept clear of the screen's edges.
 */
@Composable
fun ContextMenuLayer(state: ContextMenuState) {
    val request = state.request ?: return
    val menu = remember(request) { AyanaMenu().apply { open() } }
    // Back, as a gesture too, closes the menu, not what it is opened over.
    BackHandler(onBack = menu::close)
    LaunchedEffect(menu) { snapshotFlow { menu.expanded }.collect { open -> if (!open) state.dismiss() } }
    var origin by remember { mutableStateOf(Offset.Zero) }
    Box(
        Modifier
            .fillMaxSize()
            .onGloballyPositioned { origin = it.positionInRoot() },
    ) {
        AyanaScrim(true, menu::close)
        Layout(
            content = {
                AyanaDropdownMenu(expanded = true, onDismissRequest = menu::close, isPopup = false) {
                    with(AyanaMenuScope(menu)) { request.content(this) }
                }
            },
            modifier = Modifier.fillMaxSize(),
        ) { measurables, constraints ->
            val panel = measurables.first().measure(constraints.copy(minWidth = 0, minHeight = 0))
            layout(constraints.maxWidth, constraints.maxHeight) {
                val margin = EDGE_MARGIN.roundToPx()
                val gap = ANCHOR_GAP.roundToPx()
                val maxX = (constraints.maxWidth - panel.width - margin).coerceAtLeast(margin)
                val maxY = (constraints.maxHeight - panel.height - margin).coerceAtLeast(margin)
                val touch = request.touch?.minus(origin)
                if (touch != null) {
                    val rightHalf = touch.x > constraints.maxWidth / 2f
                    val lowerHalf = touch.y > constraints.maxHeight / 2f
                    val x = if (rightHalf) touch.x.toInt() - panel.width else touch.x.toInt()
                    val y = if (lowerHalf) touch.y.toInt() - panel.height else touch.y.toInt()
                    panel.place(x.coerceIn(margin, maxX), y.coerceIn(margin, maxY))
                    return@layout
                }
                val anchor = request.anchor.translate(-origin)
                val x = (anchor.right.toInt() - panel.width).coerceIn(margin, maxX)
                val below = anchor.bottom.toInt() + gap
                val y = if (below + panel.height <= constraints.maxHeight - margin) {
                    below
                } else {
                    (anchor.top.toInt() - gap - panel.height).coerceAtLeast(margin)
                }
                panel.place(x, y)
            }
        }
    }
}
