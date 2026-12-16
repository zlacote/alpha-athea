package iatheiya.ayana.ui.main

import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.tween
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.State
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.withFrameMillis
import androidx.compose.runtime.staticCompositionLocalOf
import kotlin.math.PI
import kotlin.math.cos
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.drawWithCache
import androidx.compose.ui.graphics.BlendMode
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.CompositingStrategy
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.unit.dp
import iatheiya.ayana.data.AyanaSettings
import iatheiya.ayana.ui.liquid.LiquidBackdrop
import iatheiya.ayana.ui.liquid.backdropLight
import iatheiya.ayana.ui.theme.Ui

/**
 * A soft light that glows down from the top edge while a command runs. Its strength, height, width
 * and pulse come from the settings. It is not drawn at all when the glow is switched off.
 */
@Composable
fun RunningGlow(running: Boolean, settings: AyanaSettings, backdrop: LiquidBackdrop? = null, modifier: Modifier = Modifier) {
    val presence by animateFloatAsState(
        targetValue = if (running && settings.glowEnabled) 1f else 0f,
        animationSpec = tween(durationMillis = Ui.glowFadeMs),
        label = "glowPresence",
    )
    if (presence > 0f) GlowPulse(presence = presence, settings = settings, backdrop = backdrop, modifier = modifier)
}

@Composable
private fun GlowPulse(presence: Float, settings: AyanaSettings, backdrop: LiquidBackdrop?, modifier: Modifier) {
    val pulse by (LocalCommandPulse.current ?: rememberCommandPulse(settings.glowPeriodMs))
    val glow = MaterialTheme.colorScheme.primary
    val peak = settings.glowStrengthPct / 100f
    Box(
        modifier
            .fillMaxWidth(settings.glowWidthPct / 100f)
            .height(settings.glowHeightDp.dp)
            // Seen through the glass it lies under, and only that glass; the beat below is in a
            // layer of its own, so the light is recorded once and only that layer changes.
            .backdropLight(backdrop)
            .graphicsLayer {
                compositingStrategy = CompositingStrategy.Offscreen
                alpha = presence * pulse * peak
            }
            // Fades the ends out sideways, so the light has no hard edges.
            .drawWithCache {
                val ends = Brush.horizontalGradient(
                    0f to Color.Transparent,
                    0.25f to Color.Black,
                    0.75f to Color.Black,
                    1f to Color.Transparent,
                )
                onDrawWithContent {
                    drawContent()
                    drawRect(brush = ends, blendMode = BlendMode.DstIn)
                }
            }
            .background(Brush.verticalGradient(0f to glow, 1f to Color.Transparent)),
    )
}

/**
 * The beat of a running command, 0 to 1: a slow, even breath, rising and falling over the whole
 * [periodMs], with no flash and no dark pause between. Read from the frame clock.
 */
@Composable
fun rememberCommandPulse(periodMs: Int): State<Float> {
    val pulse = remember { mutableFloatStateOf(0f) }
    LaunchedEffect(periodMs) {
        val period = periodMs.coerceAtLeast(1).toLong()
        while (true) {
            withFrameMillis { now ->
                val phase = (now % period).toFloat() / period
                pulse.floatValue = 0.5f - 0.5f * cos(2f * PI.toFloat() * phase)
            }
        }
    }
    return pulse
}

/**
 * The one beat everything showing a running command follows (the glow at the top, the dots in the
 * drawer), so they rise and fall together. Null while nothing runs.
 */
val LocalCommandPulse = staticCompositionLocalOf<State<Float>?> { null }
