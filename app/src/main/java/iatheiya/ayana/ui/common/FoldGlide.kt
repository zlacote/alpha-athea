package iatheiya.ayana.ui.common

import androidx.compose.animation.core.AnimationSpec
import androidx.compose.animation.core.Spring
import androidx.compose.animation.core.animate
import androidx.compose.animation.core.spring
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clipToBounds
import androidx.compose.ui.layout.layout
import androidx.compose.ui.unit.Constraints
import kotlin.math.roundToInt

/**
 * A list whose items grow from their bottom (one laid out from the bottom up, as the chat is)
 * tells [foldGlide] how to keep an item's top in place instead: it scrolls the list by what the
 * item grows, in the same frame. That holds wherever the item is, at the top of the screen too.
 */
class FoldFollow(val scrollBy: (Float) -> Unit)

val LocalFoldFollow = staticCompositionLocalOf<FoldFollow?> { null }

/**
 * Folding and opening glide instead of snapping: whenever [folded] changes, the height glides from
 * what it was to what it is now. Any other change of height (a wider screen, a bigger font) is
 * taken at once. Folded or opened by hand ([byHand]), it glides as a hand would move it, and in
 * a list that provides [LocalFoldFollow] the top stays where it is and the bottom moves; folded by
 * Ayana (the previous answer, as a new command goes out), it glides with the send, so it moves as
 * one piece with the message flying in. A folded item first shown is not played. [onSettled] runs
 * when a glide is done, to put [byHand] back.
 */
@Composable
fun Modifier.foldGlide(
    folded: Boolean,
    byHand: Boolean,
    /** A height to glide from on first sight: what the same content took just before, shown another way. */
    startHeight: Int? = null,
    onSettled: () -> Unit,
): Modifier {
    val follow = LocalFoldFollow.current
    val glide = remember { FoldGlideState() }
    val settled by rememberUpdatedState(onSettled)
    val job = glide.job
    if (job != null) {
        LaunchedEffect(job) {
            val keepTop = job.byHand && follow != null
            animate(
                initialValue = glide.shown.toFloat(),
                targetValue = job.to.toFloat(),
                animationSpec = if (job.byHand) HAND_GLIDE else SEND_GLIDE,
            ) { value, _ ->
                val before = glide.shown
                glide.shown = value.roundToInt()
                if (keepTop) follow?.scrollBy((glide.shown - before).toFloat())
            }
            glide.job = null
            settled()
        }
    }
    return this
        .clipToBounds()
        .layout { measurable, constraints ->
            val placeable = measurable.measure(constraints.copy(minHeight = 0, maxHeight = Constraints.Infinity))
            val full = placeable.height
            when {
                // First sight: as it is, nothing played; unless it stands in for content that
                // was taller a moment ago, which it then glides down from.
                glide.measured < 0 -> if (startHeight != null && startHeight > full) {
                    glide.shown = startHeight
                    glide.job = Glide(full, byHand)
                } else {
                    glide.shown = full
                }
                full != glide.measured && folded != glide.folded -> {
                    // Folded or opened: glide from the height last shown.
                    glide.shown = glide.displayed
                    glide.job = Glide(full, byHand)
                }
                full != glide.measured && glide.job != null -> {
                    // Something else changed mid-glide: glide on to the new height.
                    glide.job = Glide(full, glide.job!!.byHand)
                }
            }
            glide.measured = full
            glide.folded = folded
            val height = (if (glide.job != null) glide.shown else full).coerceIn(constraints.minHeight, constraints.maxHeight)
            glide.displayed = height
            layout(placeable.width, height) { placeable.place(0, 0) }
        }
}

private class Glide(val to: Int, val byHand: Boolean)

private class FoldGlideState {
    var job by mutableStateOf<Glide?>(null)
    var shown by mutableIntStateOf(0)
    var measured = -1
    var folded = false
    var displayed = 0
}

/** A fold by hand: unhurried, without a bounce. */
private val HAND_GLIDE: AnimationSpec<Float> = spring(
    dampingRatio = Spring.DampingRatioNoBouncy,
    stiffness = Spring.StiffnessMediumLow,
)

/** A fold Ayana makes as a command goes out: the same motion as the message flying in. */
private val SEND_GLIDE: AnimationSpec<Float> = spring(
    dampingRatio = Spring.DampingRatioNoBouncy,
    stiffness = SEND_STIFFNESS,
)

/** How stiff the spring of a send is: the message's flight, the chat rising, the answer folding. */
const val SEND_STIFFNESS = 700f
