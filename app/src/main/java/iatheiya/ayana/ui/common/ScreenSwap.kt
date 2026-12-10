package iatheiya.ayana.ui.common

import androidx.activity.BackEventCompat
import androidx.activity.compose.PredictiveBackHandler
import androidx.compose.animation.AnimatedContent
import androidx.compose.animation.ExperimentalAnimationApi
import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.SeekableTransitionState
import androidx.compose.animation.core.rememberTransition
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.launch
import androidx.compose.animation.ContentTransform
import androidx.compose.animation.SizeTransform
import androidx.compose.animation.core.FastOutSlowInEasing
import androidx.compose.animation.core.LinearOutSlowInEasing
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInHorizontally
import androidx.compose.animation.slideOutHorizontally
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier

/**
 * Swaps whole screens (settings and their rooms, favourites, the chat) with a short move from the
 * right, as the arrows on the rows that open them point: the screen going deeper comes in a short
 * way from the right while the one it covers leaves a short way to the left, both fading; back runs
 * the other way. A short step, not a slide across the whole width.
 *
 * [depth] orders the screens: a target deeper than the current one is a step in.
 *
 * With [back], the screen that back leads to, the back gesture is followed as it is made: the
 * screen slides away under the finger and the one it was opened over comes in behind it from the
 * other side, a shorter way, as a phone's own settings do. Let go, the slide finishes and [onBack]
 * makes the step; taken back, the screen slides home.
 */
@OptIn(ExperimentalAnimationApi::class)
@Composable
internal fun <T> ScreenSwap(
    target: T,
    depth: (T) -> Int,
    modifier: Modifier = Modifier,
    back: T? = null,
    onBack: () -> Unit = {},
    content: @Composable (T) -> Unit,
) {
    val state = remember { SeekableTransitionState(target) }
    val scope = rememberCoroutineScope()
    // Set while the screen follows a back gesture: from which edge it came.
    var gesture by remember { mutableStateOf<BackGesture?>(null) }
    LaunchedEffect(target) {
        if (state.currentState != target || state.targetState != target) state.animateTo(target)
        gesture = null
    }
    val latestOnBack by rememberUpdatedState(onBack)
    PredictiveBackHandler(enabled = back != null && back != target) { events ->
        val to = back ?: return@PredictiveBackHandler
        try {
            events.collect { event ->
                if (gesture == null) gesture = BackGesture(fromLeft = event.swipeEdge == BackEventCompat.EDGE_LEFT)
                state.seekTo(event.progress.coerceIn(0f, 1f), to)
            }
            latestOnBack()
        } catch (cancelled: CancellationException) {
            // Taken back: the screen grows whole again where it was.
            scope.launch {
                state.animateTo(state.currentState)
                gesture = null
            }
            throw cancelled
        }
    }
    rememberTransition(state, label = "screen").AnimatedContent(
        modifier = modifier.fillMaxSize(),
        transitionSpec = {
            val held = gesture
            if (held != null) backSlide(held) else sidewaysSwap(forward = depth(targetState) >= depth(initialState))
        },
    ) { shown -> content(shown) }
}

/** A back gesture in progress: [fromLeft] when the finger came in from the left edge. */
private class BackGesture(val fromLeft: Boolean)

/**
 * The screen being left slides the whole width the way the finger moves, staying with it; the
 * screen back comes in behind it from the other side, from a quarter of the width away, so the two
 * move as layers rather than as one strip. Linear, so the screen stays under the finger.
 */
private fun backSlide(gesture: BackGesture): ContentTransform {
    val side = if (gesture.fromLeft) 1 else -1
    val exit = slideOutHorizontally(tween(SCREEN_SWAP_MS, easing = LinearEasing)) { width -> side * width }
    val enter = slideInHorizontally(tween(SCREEN_SWAP_MS, easing = LinearEasing)) { width -> -side * width / UNDER_SHIFT_SHARE } +
        fadeIn(tween(SCREEN_SWAP_MS, easing = LinearEasing), initialAlpha = UNDER_ALPHA)
    // The screen being left stays above the one coming in behind it.
    return ContentTransform(enter, exit, targetContentZIndex = -1f, sizeTransform = SizeTransform(clip = false))
}

/** The screen behind starts this share of the width away. */
private const val UNDER_SHIFT_SHARE = 4
/** How dim the screen behind starts. */
private const val UNDER_ALPHA = 0.7f

private fun sidewaysSwap(forward: Boolean): ContentTransform {
    val side = if (forward) 1 else -1
    val enter = fadeIn(tween(SWAP_IN_MS, delayMillis = SWAP_IN_DELAY_MS, easing = LinearOutSlowInEasing)) +
        slideInHorizontally(tween(SCREEN_SWAP_MS, easing = FastOutSlowInEasing)) { width -> side * width / SLIDE_SHARE }
    val exit = fadeOut(tween(SWAP_OUT_MS, easing = FastOutSlowInEasing)) +
        slideOutHorizontally(tween(SCREEN_SWAP_MS, easing = FastOutSlowInEasing)) { width -> -side * width / SLIDE_SHARE }
    // The screen coming in is drawn above the one leaving, either way.
    return ContentTransform(enter, exit, targetContentZIndex = 1f, sizeTransform = SizeTransform(clip = false))
}

/** How long a swap takes, for whatever must wait until the leaving screen is gone. */
internal const val SCREEN_SWAP_MS = 260
private const val SWAP_IN_MS = 200
private const val SWAP_IN_DELAY_MS = 40
private const val SWAP_OUT_MS = 140
/** Each screen moves by this share of the width: a short step, not a full slide. */
private const val SLIDE_SHARE = 5
