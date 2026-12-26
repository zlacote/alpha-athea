package iatheiya.ayana.ui.common

import androidx.compose.ui.graphics.graphicsLayer


import androidx.compose.runtime.derivedStateOf

import androidx.compose.ui.geometry.Rect
import androidx.compose.runtime.compositionLocalOf
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.mutableStateMapOf
import androidx.activity.compose.PredictiveBackHandler
import androidx.compose.ui.draw.drawWithContent
import kotlinx.coroutines.CancellationException
import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.Spring
import androidx.compose.animation.core.spring
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.offset
import androidx.compose.runtime.Composable
import androidx.compose.runtime.Stable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.BlurEffect
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.input.pointer.positionChange
import androidx.compose.ui.input.pointer.util.VelocityTracker
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.unit.IntOffset
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.launch
import kotlin.math.abs
import androidx.compose.ui.unit.dp
import kotlin.math.roundToInt

/**
 * How far the drawer is out, from 0 (shut) to 1 (open). It follows the finger while a swipe
 * carries it, and settles to an end when the finger lets go.
 */
@Stable
class AyanaDrawerState internal constructor(private val scope: CoroutineScope) {
    internal val progress = Animatable(0f)
    internal var widthPx by mutableFloatStateOf(1f)

    /**
     * Places where a swipe to the right belongs to what is there, not to the drawer: a strip
     * scrolled away from its start (the key row on its second screen) swipes back itself. In
     * window coordinates, by whoever holds them.
     */
    val swipeOwners = mutableStateMapOf<Any, Rect>()

    /** Out at all: opening, open or closing. */
    val isVisible: Boolean get() = progress.value > 0f || progress.isRunning
    val isOpen: Boolean get() = progress.value >= 1f && !progress.isRunning

    fun open() = slideTo(1f)
    fun close() = slideTo(0f)

    /** Put where a back gesture has it, at once. */
    internal fun follow(to: Float) {
        scope.launch { progress.snapTo(to.coerceIn(0f, 1f)) }
    }

    /** Shut at once, with no glide: for when it is out of sight anyway. */
    fun shut() {
        scope.launch { progress.snapTo(0f) }
    }

    /**
     * Glides to an end, carrying on at the speed the finger left it with ([velocity], in drawer
     * widths per second) and easing out with no overshoot, so letting go never jerks it.
     */
    private fun slideTo(target: Float, velocity: Float = 0f) {
        scope.launch { progress.animateTo(target, GLIDE, initialVelocity = velocity) }
    }

    // Where the finger has the drawer, kept here so quick moves add up before each snap lands.
    private var dragAt = 0f

    internal fun startDrag() { dragAt = progress.value }

    internal fun dragBy(dx: Float) {
        dragAt = (dragAt + dx / widthPx).coerceIn(0f, 1f)
        val to = dragAt
        scope.launch { progress.snapTo(to) }
    }

    /**
     * Where a swipe lands when the finger lets go, the same both ways. It goes through once the
     * swipe has carried the drawer a good part of the way ([THROUGH]), or once a clear flick has
     * carried it some way ([FLICK_MIN_TRAVEL]) in the direction of the swipe. A short twitch,
     * however fast, falls back.
     */
    internal fun settle(velocityPx: Float, opening: Boolean) {
        val flick = FLICK_DP_PER_S * densityScale
        val moved = if (opening) progress.value else 1f - progress.value
        val towards = if (opening) velocityPx else -velocityPx
        val through = moved >= THROUGH || (moved >= FLICK_MIN_TRAVEL && towards > flick)
        val target = if (through == opening) 1f else 0f
        slideTo(target, velocityPx / widthPx)
    }

    internal var densityScale = 1f

    private companion object {
        /** How much of the way a slow swipe must carry the drawer to go through. */
        const val THROUGH = 0.4f
        const val FLICK_DP_PER_S = 700f
        /** How far a flick must have carried the drawer before its speed decides. */
        const val FLICK_MIN_TRAVEL = 0.12f
        val GLIDE = spring<Float>(dampingRatio = Spring.DampingRatioNoBouncy, stiffness = 380f)
    }
}

@Composable
fun rememberAyanaDrawerState(): AyanaDrawerState {
    val scope = rememberCoroutineScope()
    val density = LocalDensity.current.density
    return remember { AyanaDrawerState(scope) }.also { it.densityScale = density }
}

/**
 * A side drawer that a swipe to the right pulls out from anywhere on the content, and a swipe to
 * the left (or a tap on the dimmed content, or back) puts away. The swipe is watched on the
 * initial pass, so a message or an output under the finger cannot keep it; it lets go of vertical
 * scrolls, a second finger and a press held into a long press.
 */
@Composable
fun AyanaDrawer(
    state: AyanaDrawerState,
    enabled: Boolean,
    drawerContent: @Composable () -> Unit,
    content: @Composable () -> Unit,
) {
    // Back closes it under the finger, as a screen is swiped away: it follows the gesture, goes on
    // closing when let go, and comes back out when the gesture is taken back. Only while the
    // screen it is on is the one in front.
    val inFront = LocalScreenInFront.current
    PredictiveBackHandler(enabled = state.isVisible && inFront) { events ->
        val from = state.progress.value
        try {
            // Never quite shut while the finger is still on it, so the gesture stays its own to the end.
            events.collect { event -> state.follow(maxOf(FOLLOW_FLOOR, from * (1f - event.progress.coerceIn(0f, 1f)))) }
            state.close()
        } catch (cancelled: CancellationException) {
            state.open()
            throw cancelled
        }
    }
    val density = LocalDensity.current
    val blurs = remember(density) {
        List(BLUR_STEPS) { step ->
            val radius = with(density) { BLUR.toPx() } * (step + 1) / BLUR_STEPS
            BlurEffect(radius, radius)
        }
    }
    CompositionLocalProvider(LocalAyanaDrawer provides state) {
        Box(
            Modifier
                .fillMaxSize()
                .then(if (enabled) Modifier.drawerSwipes(state) else Modifier),
        ) {
            // Each on a layer of its own: the drawer sliding and the shade deepening change only
            // their layers, so the screen under them (its glass, its soft edges, everything they
            // record) is not drawn again on every frame of a swipe.
            Box(
                Modifier.fillMaxSize().graphicsLayer {
                    // Out of focus as the drawer comes over it. In steps: each is a picture to be
                    // blurred anew, and between two neighbours no eye sees a difference.
                    val step = (state.progress.value * BLUR_STEPS).roundToInt()
                    renderEffect = if (step == 0) null else blurs[step - 1]
                },
            ) { content() }
            // Only whether it is out at all is read while composing; how far, only while drawing and
            // placing, so a swipe moves it frame by frame without building anything again.
            val out by remember(state) { derivedStateOf { state.progress.value > 0f } }
            if (out) {
                Box(
                    Modifier
                        .fillMaxSize()
                        .graphicsLayer { alpha = state.progress.value }
                        .background(Color.Black.copy(alpha = SCRIM_ALPHA))
                        .pointerInput(state) {
                            awaitEachGesture {
                                awaitFirstDown()
                                val up = awaitPointerEventUp()
                                if (up) state.close()
                            }
                        },
                )
            }
            Box(
                Modifier
                    .onSizeChanged { state.widthPx = it.width.toFloat().coerceAtLeast(1f) }
                    .graphicsLayer { translationX = (state.progress.value - 1f) * state.widthPx },
            ) {
                // Kept composed while hidden, so pulling it out does not stall on its first frame,
                // but not drawn: out of sight it costs no drawing at all.
                Box(Modifier.drawWithContent { if (out) drawContent() }) {
                    drawerContent()
                }
            }
        }
    }
}

/** The drawer around this content, for what must keep its swipes from it ([AyanaDrawerState.swipeOwners]). */
val LocalAyanaDrawer = compositionLocalOf<AyanaDrawerState?> { null }

/** Deep enough to be seen on a screen that is mostly black, with the blur still showing through it. */
private const val SCRIM_ALPHA = 0.55f

/** How far out of focus the screen goes beside the open drawer: a little. */
private val BLUR = 5.dp
private const val BLUR_STEPS = 12

/** The least a back gesture closes the drawer to while it lasts. */
private const val FOLLOW_FLOOR = 0.001f

/** Waits for the finger to lift; true when it lifted without being taken by a drag. */
private suspend fun androidx.compose.ui.input.pointer.AwaitPointerEventScope.awaitPointerEventUp(): Boolean {
    while (true) {
        val event = awaitPointerEvent()
        val change = event.changes.firstOrNull() ?: return false
        if (change.isConsumed) return false
        if (!change.pressed) return true
    }
}

private fun Modifier.drawerSwipes(state: AyanaDrawerState): Modifier = pointerInput(state) {
    val slop = viewConfiguration.touchSlop
    val longPress = viewConfiguration.longPressTimeoutMillis
    awaitEachGesture {
        val down = awaitFirstDown(requireUnconsumed = false, pass = PointerEventPass.Initial)
        val opening = state.progress.value < 0.5f
        // A swipe that starts on something that swipes back by itself is left to it.
        if (opening && state.swipeOwners.values.any { it.contains(down.position) }) return@awaitEachGesture
        var travel = Offset.Zero
        var dragging = false
        val tracker = VelocityTracker()
        tracker.addPosition(down.uptimeMillis, down.position)
        while (true) {
            val event = awaitPointerEvent(PointerEventPass.Initial)
            if (event.changes.size > 1 && !dragging) break
            val change = event.changes.firstOrNull { it.id == down.id } ?: break
            tracker.addPosition(change.uptimeMillis, change.position)
            if (!change.pressed) {
                if (dragging) state.settle(tracker.calculateVelocity().x, opening)
                break
            }
            val delta = change.positionChange()
            if (!dragging) {
                if (change.uptimeMillis - down.uptimeMillis > longPress) break
                travel += delta
                val horizontal = abs(travel.x) > slop && abs(travel.x) > abs(travel.y) * 2
                // Shut, only a swipe to the right starts it; open, only one to the left.
                if (horizontal && (if (opening) travel.x > 0 else travel.x < 0)) {
                    dragging = true
                    state.startDrag()
                    state.dragBy(travel.x - (if (travel.x > 0) slop else -slop))
                } else if (abs(travel.y) > slop || (opening && travel.x < -slop) || (!opening && travel.x > slop)) {
                    break
                }
            } else {
                state.dragBy(delta.x)
            }
            // Once it is the drawer's swipe, nothing under the finger sees it.
            if (dragging) event.changes.forEach { it.consume() }
        }
    }
}
