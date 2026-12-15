package iatheiya.ayana.ui.common

import androidx.compose.animation.AnimatedContent
import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.Spring
import androidx.compose.animation.core.spring
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.scaleIn
import androidx.compose.animation.scaleOut
import androidx.compose.animation.togetherWith
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Check
import androidx.compose.material3.Icon
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.graphics.vector.ImageVector
import kotlinx.coroutines.delay

/**
 * A short "done" after a button did its thing (copied, cleared): its icon gives way to a check
 * mark that pops in, and comes back a moment later. Call [fire] when the button is pressed.
 */
class DoneFlash internal constructor() {
    internal var done by mutableStateOf(false)
    internal var ticket by mutableIntStateOf(0)

    fun fire() {
        ticket++
    }
}

@Composable
fun rememberDoneFlash(): DoneFlash {
    val flash = remember { DoneFlash() }
    LaunchedEffect(flash.ticket) {
        if (flash.ticket == 0) return@LaunchedEffect
        flash.done = true
        delay(DONE_SHOWN_MS)
        flash.done = false
    }
    return flash
}

/** Whether [flash] is showing its check mark: for words that change with it ("Copied"). */
val DoneFlash.showing: Boolean get() = done

/**
 * [icon], or the check mark while [flash] shows it. With [wobble] (a bin), the icon first tips
 * from side to side, as if emptied, before the check comes.
 */
@Composable
fun DoneFlashIcon(
    icon: ImageVector,
    flash: DoneFlash,
    contentDescription: String?,
    tint: Color,
    modifier: Modifier = Modifier,
    wobble: Boolean = false,
) {
    val tilt = remember { Animatable(0f) }
    LaunchedEffect(flash.ticket) {
        if (!wobble || flash.ticket == 0) return@LaunchedEffect
        for (angle in WOBBLE_ANGLES) tilt.animateTo(angle, tween(WOBBLE_STEP_MS))
    }
    AnimatedContent(
        targetState = flash.done,
        transitionSpec = {
            (
                scaleIn(spring(dampingRatio = Spring.DampingRatioMediumBouncy, stiffness = Spring.StiffnessMedium), initialScale = POP_FROM) +
                    fadeIn(tween(FADE_MS))
                ) togetherWith (scaleOut(tween(FADE_MS), targetScale = POP_FROM) + fadeOut(tween(FADE_MS)))
        },
        label = "doneFlash",
        modifier = modifier,
    ) { done ->
        Icon(
            if (done) Icons.Default.Check else icon,
            contentDescription = contentDescription,
            tint = tint,
            modifier = Modifier.graphicsLayer { rotationZ = if (done) 0f else tilt.value },
        )
    }
}

private const val DONE_SHOWN_MS = 1300L
private const val FADE_MS = 140
private const val POP_FROM = 0.5f
private val WOBBLE_ANGLES = floatArrayOf(-14f, 12f, -8f, 0f)
private const val WOBBLE_STEP_MS = 60
