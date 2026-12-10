package iatheiya.ayana.ui.common

import androidx.activity.BackEventCompat
import androidx.activity.compose.PredictiveBackHandler
import androidx.compose.animation.AnimatedContent
import androidx.compose.animation.EnterExitState
import androidx.compose.animation.ExperimentalAnimationApi
import androidx.compose.animation.core.animateDp
import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.SeekableTransitionState
import androidx.compose.animation.core.rememberTransition
import androidx.compose.animation.scaleOut
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.graphics.TransformOrigin
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.unit.dp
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
 * screen shrinks into a rounded card that moves with the finger, the one under it already in
 * view. Let go, the card goes and [onBack] makes the step; taken back, the screen returns whole.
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
            if (held != null) backCard(held) else sidewaysSwap(forward = depth(targetState) >= depth(initialState))
        },
    ) { shown ->
        // The card's corners round as it shrinks.
        val card = gesture != null
        val corner by transition.animateDp(label = "card") { if (it == EnterExitState.PostExit && card) CARD_RADIUS else 0.dp }
        Box(
            Modifier
                .fillMaxSize()
                .graphicsLayer {
                    if (corner > 0.dp) {
                        shape = RoundedCornerShape(corner)
                        clip = true
                    }
                },
        ) { content(shown) }
    }
}

/** A back gesture in progress: [fromLeft] when the finger came in from the left edge. */
private class BackGesture(val fromLeft: Boolean)

/**
 * The screen being left shrinks toward the side the finger moves to and drifts after it, fading
 * only at the very end; the screen back comes out from under it, a little dim at first. Linear, so
 * the card stays with the finger.
 */
private fun backCard(gesture: BackGesture): ContentTransform {
    val side = if (gesture.fromLeft) 1 else -1
    val follow = tween<Float>(SCREEN_SWAP_MS, easing = LinearEasing)
    val exit = scaleOut(follow, targetScale = CARD_SCALE, transformOrigin = TransformOrigin(if (gesture.fromLeft) 1f else 0f, 0.5f)) +
        slideOutHorizontally(tween(SCREEN_SWAP_MS, easing = LinearEasing)) { width -> side * width / CARD_SHIFT_SHARE } +
        fadeOut(tween(CARD_FADE_MS, delayMillis = SCREEN_SWAP_MS - CARD_FADE_MS, easing = LinearEasing))
    val enter = fadeIn(follow, initialAlpha = UNDER_CARD_ALPHA)
    // The card stays above the screen coming out from under it.
    return ContentTransform(enter, exit, targetContentZIndex = -1f, sizeTransform = SizeTransform(clip = false))
}

/** How small the card gets at the end of the gesture. */
private const val CARD_SCALE = 0.62f
/** How far the card drifts toward the finger's side, as a share of the width. */
private const val CARD_SHIFT_SHARE = 6
private const val CARD_FADE_MS = 90
private const val UNDER_CARD_ALPHA = 0.55f
private val CARD_RADIUS = 28.dp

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
