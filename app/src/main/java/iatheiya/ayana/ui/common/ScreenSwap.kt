package iatheiya.ayana.ui.common

import androidx.activity.compose.PredictiveBackHandler
import androidx.compose.animation.core.FastOutSlowInEasing
import androidx.compose.animation.core.LinearOutSlowInEasing
import androidx.compose.animation.core.animate
import androidx.compose.animation.core.tween
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.compositionLocalOf
import androidx.compose.runtime.getValue
import androidx.compose.runtime.key
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.SideEffect
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.drawWithContent
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.graphics.drawscope.clipRect
import androidx.compose.ui.layout.Layout
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Job
import kotlinx.coroutines.launch
import kotlin.math.roundToInt

/**
 * Swaps whole screens (settings and their rooms, favourites, the chat). A step in: the screen
 * going deeper comes a short way in from the right, over the one it covers, which leaves a short
 * way to the left, both fading. A step back, by gesture or by a button: the screen slides away to
 * the right, and the one it was opened over comes out from under it, from a quarter of the width
 * to the left, darkened at first, as a phone's own settings do.
 *
 * [depth] orders the screens: a target deeper than the current one is a step in, a shallower one a
 * step back. No two screens one can be opened over the other may share a depth.
 *
 * With [back], the screen that back leads to, the back gesture is followed as it is made. Let go,
 * the slide finishes and [onBack] makes the step; taken back, the screen slides home.
 *
 * Every move, whatever starts it, is one number ([MoveState.amount]) run by one job at a time: a
 * gesture begun while a slide is still running takes the screens up where they are, so quick
 * gestures, taken back and begun again, never make the screens jump or swap places.
 *
 * Screens for which [keep] is true stay built while others are in front, out of sight: coming
 * back to them is only a slide, with nothing to build again.
 */
@Composable
internal fun <T : Any> ScreenSwap(
    target: T,
    depth: (T) -> Int,
    modifier: Modifier = Modifier,
    back: T? = null,
    onBack: () -> Unit = {},
    keep: (T) -> Boolean = { false },
    /**
     * Screens with their own back button in the same corner ([AyanaScaffold]). Between two of
     * them the button stays where it is, one button, while their content moves under it.
     */
    pinsBack: (T) -> Boolean = { false },
    content: @Composable (T) -> Unit,
) {
    val move = remember { MoveState(target) }
    val scope = rememberCoroutineScope()
    // The one job moving the screens; a new move stops it first.
    val running = remember { arrayOfNulls<Job>(1) }
    fun launchMove(block: suspend () -> Unit) {
        running[0]?.cancel()
        running[0] = scope.launch { block() }
    }

    LaunchedEffect(target) {
        val other = move.other
        when {
            move.front == target && other == null -> Unit
            // Already on its way there (a gesture let go): finish the slide.
            other == target -> launchMove {
                move.slide(to = 1f, easing = if (move.followed) LinearOutSlowInEasing else FastOutSlowInEasing)
                move.settle(target)
            }
            // Back to the screen in front, while a move away from it was under way.
            move.front == target -> launchMove {
                move.slide(to = 0f, easing = FastOutSlowInEasing)
                move.other = null
            }
            else -> launchMove {
                // A move somewhere else still running ends where it was going, at once.
                if (other != null) move.settle(other)
                move.backward = depth(target) < depth(move.front)
                move.followed = false
                move.other = target
                move.slide(to = 1f, easing = FastOutSlowInEasing)
                move.settle(target)
            }
        }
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
        // Take the screens where they are: a slide home or away still running stops here.
        running[0]?.cancel()
        // A target the screens have not caught up with yet is put in front first.
        if (move.other == null && move.front != target) move.settle(target)
        val other = move.other
        if (other != to || !move.backward) {
            if (other != null) move.settle(move.front.takeIf { it == target } ?: other)
            move.backward = true
            move.other = to
            move.amount = 0f
        }
        move.followed = true
        val start = move.amount
        try {
            events.collect { event ->
                move.amount = start + (1f - start) * event.progress.coerceIn(0f, 1f)
            }
            // Let go: the step is made, and the slide finishes as the target changes to it.
            latestOnBack()
        } catch (cancelled: CancellationException) {
            // Taken back: the screen slides home from where the finger left it.
            launchMove {
                move.slide(to = 0f, easing = LinearOutSlowInEasing)
                move.other = null
            }
            throw cancelled
        }
    }

    val background = MaterialTheme.colorScheme.background
    Box(modifier.fillMaxSize()) {
        val other = move.other
        // Drawn bottom to top: a step back has the screen coming back under the one leaving.
        val shown = when {
            other == null -> listOf(move.front)
            move.backward -> listOf(other, move.front)
            else -> listOf(move.front, other)
        }
        // Kept screens out of sight first, under everything.
        val pages = move.kept.filter { it !in shown } + shown
        // Both screens of the move have the back button: it is drawn once, by the one on top, and
        // stays still; only their content moves.
        val pinned = other != null && pinsBack(move.front) && pinsBack(other)
        val onTop = shown.last()
        pages.forEach { page ->
            key(page) {
                val visible = page in shown
                val role = when {
                    other == null -> Role.Alone
                    move.backward && page == other -> Role.Under
                    move.backward -> Role.Leaving
                    page == other -> Role.Arriving
                    else -> Role.Covered
                }
                // The screen being left covers the one coming out under it: a screen's own
                // background is see-through between its cards.
                val moves = Modifier.pageMotion(role, move)
                // A title the page pins over everything moves with it, worked out as it is drawn.
                val titleMoves = remember(page, move) { Modifier.titleMotion(page, move) }
                val motion = moves.then(if (role == Role.Leaving) Modifier.background(background) else Modifier)
                HideWhenAway(visible) {
                    Box(Modifier.fillMaxSize().then(if (pinned) Modifier else motion)) {
                        CompositionLocalProvider(
                            LocalBackNesting provides inner,
                            LocalScreenInFront provides (page == target),
                            LocalPageMoves provides titleMoves,
                            LocalPageMotion provides if (pinned) PageMotion(motion, moves, showsBack = page == onTop) else null,
                        ) {
                            content(page)
                        }
                    }
                }
            }
        }
    }
    // Screens to keep built are remembered once they have been shown.
    SideEffect {
        if (keep(target) && target !in move.kept) move.kept = move.kept + target
    }
}

/** Where the screens are: the one in front, the one moving in or out with it, and how far. */
private class MoveState<T : Any>(initial: T) {
    var front by mutableStateOf(initial)
    var other by mutableStateOf<T?>(null)
    /** The move is a step back: [other] comes out from under [front]. */
    var backward by mutableStateOf(false)
    /** The move follows (or followed) a finger: it finishes from where the finger left it. */
    var followed = false
    /** 0: [front] alone in place; 1: [other] has taken its place. */
    var amount by mutableFloatStateOf(0f)
    var kept by mutableStateOf(emptyList<T>())

    suspend fun slide(to: Float, easing: androidx.compose.animation.core.Easing) {
        val from = amount
        val ms = (SCREEN_SWAP_MS * kotlin.math.abs(to - from)).roundToInt().coerceAtLeast(1)
        animate(from, to, animationSpec = tween(ms, easing = easing)) { value, _ -> amount = value }
    }

    /** Ends any move with [page] alone in front, all in one frame. */
    fun settle(page: T) {
        front = page
        other = null
        amount = 0f
        backward = false
    }
}

private enum class Role { Alone, Under, Leaving, Covered, Arriving }

/** Each screen's place and look for how far the move has gone, read only as it is drawn. */
private fun <T : Any> Modifier.pageMotion(role: Role, move: MoveState<T>): Modifier = when (role) {
    Role.Alone -> this
    Role.Under -> graphicsLayer {
        translationX = -size.width / UNDER_SHIFT_SHARE * (1f - move.amount)
    }.drawWithContent {
        drawContent()
        // Darkened by a shade drawn over it, not faded: a whole screen of glass made see-through
        // is drawn twice over every frame.
        drawRect(Color.Black.copy(alpha = UNDER_SHADE * (1f - move.amount)))
    }
    Role.Leaving -> graphicsLayer { translationX = size.width * move.amount }
    Role.Covered -> graphicsLayer {
        translationX = -size.width / SLIDE_SHARE * move.amount
        alpha = 1f - (move.amount / OUT_SHARE).coerceIn(0f, 1f)
    }
    Role.Arriving -> graphicsLayer {
        translationX = size.width / SLIDE_SHARE * (1f - move.amount)
        alpha = ((move.amount - IN_DELAY_SHARE) / (1f - IN_DELAY_SHARE)).coerceIn(0f, 1f)
    }
}

/** The part [page] plays in the move now, or null when it is not on screen. */
private fun <T : Any> MoveState<T>.roleOf(page: T): Role? {
    val other = other
    return when {
        other == null -> if (page == front) Role.Alone else null
        backward && page == other -> Role.Under
        backward && page == front -> Role.Leaving
        page == other -> Role.Arriving
        page == front -> Role.Covered
        else -> null
    }
}

/**
 * How a page's pinned title, drawn outside the page, moves with it. Unlike [pageMotion] it reads
 * the page's part in the move as it is drawn, never as it was last composed: the frame a swap
 * ends in, the title of the page that left is not drawn back in place, and the one coming out
 * from under is not drawn where it started. Under the screen leaving, it shows only where that
 * screen has moved off.
 */
private fun <T : Any> Modifier.titleMotion(page: T, move: MoveState<T>): Modifier = drawWithContent {
    when (move.roleOf(page)) {
        null -> Unit
        Role.Under -> clipRect(right = size.width * move.amount) { this@drawWithContent.drawContent() }
        else -> drawContent()
    }
}.graphicsLayer {
    when (move.roleOf(page)) {
        Role.Under -> {
            translationX = -size.width / UNDER_SHIFT_SHARE * (1f - move.amount)
            alpha = 1f - UNDER_SHADE * (1f - move.amount)
        }
        Role.Leaving -> translationX = size.width * move.amount
        Role.Covered -> {
            translationX = -size.width / SLIDE_SHARE * move.amount
            alpha = 1f - (move.amount / OUT_SHARE).coerceIn(0f, 1f)
        }
        Role.Arriving -> {
            translationX = size.width / SLIDE_SHARE * (1f - move.amount)
            alpha = ((move.amount - IN_DELAY_SHARE) / (1f - IN_DELAY_SHARE)).coerceIn(0f, 1f)
        }
        else -> Unit
    }
}

/**
 * Lays out [content] always, but places it (so draws it, and lets it be touched) only while
 * [visible]: a kept screen out of sight costs no drawing and takes no touches.
 */
@Composable
private fun HideWhenAway(visible: Boolean, content: @Composable () -> Unit) {
    val shown by rememberUpdatedState(visible)
    Layout(content = content) { measurables, constraints ->
        val placeables = measurables.map { it.measure(constraints) }
        val width = placeables.maxOfOrNull { it.width } ?: constraints.minWidth
        val height = placeables.maxOfOrNull { it.height } ?: constraints.minHeight
        layout(width, height) {
            if (shown) placeables.forEach { it.place(0, 0) }
        }
    }
}

/**
 * How a screen with its own back button moves in a swap between two such screens: [content] goes
 * on what moves (everything but the button), [floating] on glass laid over it, which moves the
 * same way without a background of its own; the button is drawn only where [showsBack].
 */
internal class PageMotion(val content: Modifier, val floating: Modifier, val showsBack: Boolean)

internal val LocalPageMotion = compositionLocalOf<PageMotion?> { null }

/** How the page around moves in a swap, for what it draws outside itself (its pinned title). */
internal val LocalPageMoves = compositionLocalOf<Modifier> { Modifier }

/** What a swap inside a screen tells the swap around it: that back is its to take now. */
internal class BackNesting {
    var innerCanGoBack by mutableStateOf(false)
}

internal val LocalBackNesting = compositionLocalOf<BackNesting?> { null }

/**
 * Whether the screen around this content is the one in front, not one on its way out, shown only
 * under a back gesture, or kept out of sight: what is in it (an open drawer, a search) takes back
 * only while it is.
 */
val LocalScreenInFront = compositionLocalOf { true }

/** The screen behind starts this share of the width away. */
private const val UNDER_SHIFT_SHARE = 4
/** How dark the screen behind starts. */
private const val UNDER_SHADE = 0.3f

/** A step in moves each screen by this share of the width: a short step, not a full slide. */
private const val SLIDE_SHARE = 5
/** The covered screen has faded out by this share of the move. */
private const val OUT_SHARE = 0.55f
/** The arriving screen starts to show after this share of the move. */
private const val IN_DELAY_SHARE = 0.15f

/** How long a swap takes, for whatever must wait until the leaving screen is gone. */
internal const val SCREEN_SWAP_MS = 260
