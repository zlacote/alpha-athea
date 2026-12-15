package iatheiya.ayana.ui.common

import androidx.activity.compose.PredictiveBackHandler
import androidx.compose.animation.AnimatedContent
import androidx.compose.animation.ExperimentalAnimationApi
import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.SeekableTransitionState
import androidx.compose.animation.core.rememberTransition
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.compositionLocalOf
import androidx.compose.ui.draw.drawWithContent
import androidx.compose.ui.graphics.Color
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
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.material3.MaterialTheme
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
    // Set while the screen follows a back gesture.
    var gesture by remember { mutableStateOf<BackGesture?>(null) }
    LaunchedEffect(target) {
        if (state.currentState != target || state.targetState != target) state.animateTo(target)
        gesture = null
    }
    val latestOnBack by rememberUpdatedState(onBack)
    // Back belongs to the innermost screen that has somewhere to go back to: a settings room steps
    // back to the settings, never past them to the chat, however a gesture before it ended.
    val outer = LocalBackNesting.current
    val inner = remember { BackNesting() }
    val canGoBack = back != null && back != target
    DisposableEffect(outer, canGoBack) {
        outer?.innerCanGoBack = canGoBack
        onDispose { outer?.innerCanGoBack = false }
    }
    PredictiveBackHandler(enabled = canGoBack && !inner.innerCanGoBack) { events ->
        val to = back ?: return@PredictiveBackHandler
        val mine = BackGesture()
        try {
            events.collect { event ->
                gesture = mine
                state.seekTo(event.progress.coerceIn(0f, 1f), to)
            }
            latestOnBack()
        } catch (cancelled: CancellationException) {
            // Taken back: the screen grows whole again where it was. A new gesture begun meanwhile
            // keeps its own state: only this one's is cleared.
            scope.launch {
                state.animateTo(state.currentState)
                if (gesture === mine) gesture = null
            }
            throw cancelled
        }
    }
    rememberTransition(state, label = "screen").AnimatedContent(
        modifier = modifier.fillMaxSize(),
        transitionSpec = {
            if (gesture != null) backSlide() else sidewaysSwap(forward = depth(targetState) >= depth(initialState))
        },
    ) { shown ->
        // The screen being left covers the one coming in behind it: a screen's own background is
        // see-through between its cards, and without this the screen behind showed through the
        // gaps while the one in front kept only its buttons.
        val following = gesture != null
        val leaving = following && shown != back
        // The screen coming out from under is darkened by a shade drawn over it, not faded: a
        // whole screen of glass made see-through is drawn twice over every frame, and the chat
        // coming back stuttered for it.
        val under = following && shown == back
        Box(
            Modifier
                .fillMaxSize()
                .then(if (leaving) Modifier.background(MaterialTheme.colorScheme.background) else Modifier)
                .then(
                    if (under) {
                        Modifier.drawWithContent {
                            drawContent()
                            drawRect(Color.Black.copy(alpha = UNDER_SHADE * (1f - state.fraction)))
                        }
                    } else {
                        Modifier
                    },
                ),
        ) {
            CompositionLocalProvider(
                LocalBackNesting provides inner,
                LocalScreenInFront provides (shown == target),
            ) { content(shown) }
        }
    }
}

/** What a swap inside a screen tells the swap around it: that back is its to take now. */
internal class BackNesting {
    var innerCanGoBack by mutableStateOf(false)
}

internal val LocalBackNesting = compositionLocalOf<BackNesting?> { null }

/**
 * Whether the screen around this content is the one in front, not one on its way out or shown
 * only under a back gesture: what is in it (an open drawer) takes back only while it is.
 */
val LocalScreenInFront = compositionLocalOf { true }

/** A back gesture in progress. Which edge it came from does not matter: back always goes the same way. */
private class BackGesture

/**
 * The screen being left slides the whole width to the right, from whichever edge the gesture
 * starts, as a phone's own settings do; the screen back comes in behind it from the left, from a
 * quarter of the width away, so the two move as layers rather than as one strip. Linear, so the
 * screen follows the gesture's progress.
 */
private fun backSlide(): ContentTransform {
    val exit = slideOutHorizontally(tween(SCREEN_SWAP_MS, easing = LinearEasing)) { width -> width }
    val enter = slideInHorizontally(tween(SCREEN_SWAP_MS, easing = LinearEasing)) { width -> -width / UNDER_SHIFT_SHARE }
    // The screen being left stays above the one coming in behind it.
    return ContentTransform(enter, exit, targetContentZIndex = -1f, sizeTransform = SizeTransform(clip = false))
}

/** The screen behind starts this share of the width away. */
private const val UNDER_SHIFT_SHARE = 4
/** How dark the screen behind starts. */
private const val UNDER_SHADE = 0.3f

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
