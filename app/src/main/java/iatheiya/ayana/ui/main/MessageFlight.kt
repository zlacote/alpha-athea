package iatheiya.ayana.ui.main

import iatheiya.ayana.ui.common.SEND_STIFFNESS
import androidx.compose.ui.focus.FocusRequester
import android.os.SystemClock
import androidx.compose.animation.core.Spring
import androidx.compose.animation.core.animate
import androidx.compose.animation.core.spring
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.draw.drawWithContent
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.drawscope.translate
import androidx.compose.ui.graphics.layer.GraphicsLayer
import androidx.compose.ui.graphics.layer.drawLayer
import androidx.compose.ui.graphics.rememberGraphicsLayer
import androidx.compose.ui.layout.LayoutCoordinates
import androidx.compose.ui.layout.boundsInRoot
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.positionInRoot
import androidx.compose.ui.unit.IntSize
import iatheiya.ayana.ui.liquid.drawContentInto
import kotlin.math.roundToInt

/**
 * A sent message flying out of the composer, as in a messenger: the words just written become the
 * message where they stand in the field, its bubble filling in around them, and it rises from there
 * to its place in the chat, over the composer, while the chat makes room by scrolling up.
 *
 * The message itself is the real item of the list, laid out in its place; while it flies it is not
 * drawn there but recorded into [layer], which [MessageFlightLayer] draws above the composer, moved
 * from where the words stood in the field to where the item is. Positions are read from layout
 * coordinates at draw time, so the flying message and the scrolling chat move in the same frame.
 */
internal class MessageFlight {
    /** Where the composer's words start, in the window; kept by the composer. */
    internal var composerText: LayoutCoordinates? = null

    /** The words' start at the moment of sending, and when that was. */
    private var takeoff: Offset? = null
    private var takeoffAt = 0L

    /**
     * From sending until the message lands. The composer keeps its height until the message is in
     * the chat, then shrinks by [progress], the same beat the message flies and the chat rises on:
     * one beat for all three, started in the same frame, so nothing moves before or apart from the
     * rest (the chat no longer sank after the shrinking composer first and rose a moment later).
     */
    var launching by mutableStateOf(false)
        private set

    /** Sendings so far: each gives the message a short while to come into the chat. */
    var takeoffs by mutableIntStateOf(0)
        private set

    /** The list item that flies, while it does. */
    var key: Any? by mutableStateOf(null)
        private set

    /** 0 at the composer, 1 in place. */
    var progress by mutableFloatStateOf(1f)
        internal set

    /** How opaque the bubble is: it fills in over the first part of the flight. */
    val bubbleAlpha: Float get() = (progress / BUBBLE_FILL_SHARE).coerceIn(0f, 1f)

    internal var layer: GraphicsLayer? = null
    internal var item: LayoutCoordinates? = null
    internal var bubble: LayoutCoordinates? = null
    internal var textInset: Offset = Offset.Zero

    /**
     * How far, down the screen, the flying item lies from where it comes to rest: the chat glides
     * it up into place, so this is negative while it is below. Given by the chat.
     */
    internal var restOffset: () -> Float = { 0f }

    /**
     * Called on each frame of the flight with its progress, in the frame's animation callback, so
     * whatever it moves (the chat rising) moves in the same frame and by the same value as the
     * message and the composer.
     */
    internal var beat: ((Float) -> Unit)? = null

    /** Flights so far; each one is animated once. */
    var count by mutableIntStateOf(0)
        private set

    /** The composer sends: remember where its words stood. */
    fun takeOff() {
        // A long draft is scrolled in the field: its first words may be far above the field, out of
        // sight. The message starts from where the field shows the words, never from above it;
        // starting from the hidden first line, it showed for a frame at the top of the screen and
        // then fell down to its place.
        takeoff = composerText?.takeIf { it.isAttached }?.let { text ->
            val at = text.positionInRoot()
            val shown = text.boundsInRoot()
            Offset(at.x, at.y.coerceAtLeast(shown.top))
        }
        takeoffAt = SystemClock.uptimeMillis()
        if (takeoff != null) {
            progress = 0f
            launching = true
            takeoffs++
        }
    }

    /** A sent message has come into the list as [itemKey]: it flies, if it was just sent from the composer. */
    fun board(itemKey: Any) {
        val from = takeoff ?: return
        takeoff = null
        if (SystemClock.uptimeMillis() - takeoffAt > BOARDING_WINDOW_MS) {
            count++
            return
        }
        start = from
        item = null
        bubble = null
        progress = 0f
        key = itemKey
        count++
    }

    /**
     * No flight for what comes in next (a message sent by other means, or not followed). A composer
     * waiting for its message still shrinks, on the same beat, with nothing flying.
     */
    fun cancelTakeoff() {
        if (takeoff == null) return
        takeoff = null
        if (launching && key == null) count++
    }

    internal fun land() {
        key = null
        // A message sent again meanwhile keeps the composer waiting for it.
        if (takeoff != null) return
        progress = 1f
        launching = false
    }

    /** Where the words stood in the composer at the moment of sending. */
    internal var start: Offset = Offset.Zero
        private set

    /** The words' place in the bubble now, when the bubble is laid out. */
    internal fun textNow(): Offset? = bubble?.takeIf { it.isAttached }?.positionInRoot()?.plus(textInset)
}

/** The flight the screen's composer and chat share; null where nothing flies. */
internal val LocalMessageFlight = staticCompositionLocalOf<MessageFlight?> { null }

/** The composer's field, so whatever closes over it (the full-screen editor) can hand the focus back. */
internal val LocalComposerFocus = staticCompositionLocalOf<FocusRequester?> { null }

/**
 * For the list item [key]: while it flies, it is recorded for [MessageFlightLayer] instead of being
 * drawn in place; it still takes its place in the layout, so the chat scrolls as if it were there.
 */
internal fun Modifier.flyingItem(flight: MessageFlight?, key: Any): Modifier {
    if (flight == null) return this
    return this
        .onGloballyPositioned { if (flight.key == key) flight.item = it }
        .drawWithContent {
            val layer = flight.layer
            // Drawn in place unless the flight can draw it: it needs the bubble's place for that.
            if (flight.key != key || layer == null || flight.bubble == null) {
                drawContent()
                return@drawWithContent
            }
            val pixels = IntSize(size.width.roundToInt(), size.height.roundToInt())
            layer.record(this, layoutDirection, pixels) { drawContentInto(this@drawWithContent) }
        }
}

/** The bubble of the flying item reports where it is and where its words start inside it. */
internal fun Modifier.flyingBubble(flight: MessageFlight?, key: Any, textInset: Offset): Modifier {
    if (flight == null) return this
    return onGloballyPositioned {
        if (flight.key == key) {
            flight.bubble = it
            flight.textInset = textInset
        }
    }
}

/**
 * Draws the flying message above the composer and runs the flight. Put it over the composer, in
 * the same window as the chat.
 */
@Composable
internal fun MessageFlightLayer(flight: MessageFlight, modifier: Modifier = Modifier) {
    val layer = rememberGraphicsLayer()
    flight.layer = layer
    // A message that does not come into the chat soon after sending does not fly; the composer
    // does not wait for it any longer.
    LaunchedEffect(flight.takeoffs) {
        if (flight.takeoffs == 0) return@LaunchedEffect
        kotlinx.coroutines.delay(BOARDING_WINDOW_MS)
        flight.cancelTakeoff()
    }
    LaunchedEffect(flight.count) {
        if (flight.count == 0) return@LaunchedEffect
        val mine = flight.key
        try {
            animate(0f, 1f, animationSpec = FLIGHT_SPRING) { value, _ ->
                flight.progress = value
                flight.beat?.invoke(value)
            }
        } finally {
            // A newer flight may have taken over; it lands on its own.
            if (flight.key == mine) flight.land()
        }
    }
    val origin = remember { arrayOfNulls<LayoutCoordinates>(1) }
    Box(
        modifier
            .fillMaxSize()
            .onGloballyPositioned { origin[0] = it }
            .drawBehind {
                if (flight.key == null) return@drawBehind
                val p = flight.progress
                val item = flight.item?.takeIf { it.isAttached } ?: return@drawBehind
                val text = flight.textNow() ?: return@drawBehind
                val here = origin[0]?.takeIf { it.isAttached }?.positionInRoot() ?: Offset.Zero
                // Straight from where the words stood to where they come to rest: not to where the
                // item is now. The new item is laid out below its place, under the composer, and
                // glided up; aimed at it as it was, the message first sank toward it, over the
                // composer, and then rose back.
                val start = flight.start
                val rest = text + Offset(0f, flight.restOffset())
                // Across faster than up, as in a messenger: the bubble reaches its side early and
                // settles into its place on the way up.
                val across = 1f - (1f - p) * (1f - p) * (1f - p)
                val want = Offset(start.x + (rest.x - start.x) * across, start.y + (rest.y - start.y) * p)
                val at = item.positionInRoot() + (want - text) - here
                translate(at.x, at.y) { drawLayer(layer) }
            },
    )
}

/**
 * One spring for the message's flight, for the chat making room and for the composer shrinking
 * after it, so they move as one: mostly there in about a sixth of a second, a little slower than
 * a messenger's, so the eye can follow the message up.
 */
internal val FLIGHT_SPRING = spring<Float>(
    dampingRatio = Spring.DampingRatioNoBouncy,
    stiffness = SEND_STIFFNESS,
)

/** The share of the flight over which the bubble fills in around the words. */
private const val BUBBLE_FILL_SHARE = 0.35f

/** A message that comes into the list later than this after sending does not fly. */
private const val BOARDING_WINDOW_MS = 300L
