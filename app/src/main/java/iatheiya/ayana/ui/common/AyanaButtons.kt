package iatheiya.ayana.ui.common

import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.tween
import androidx.compose.foundation.clickable
import androidx.compose.foundation.interaction.InteractionSource
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.interaction.PressInteraction
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.RowScope
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.semantics.Role
import iatheiya.ayana.ui.liquid.LocalLiquidBackdrop
import iatheiya.ayana.ui.liquid.liquidGlass
import iatheiya.ayana.ui.theme.Ui
import kotlinx.coroutines.Job
import kotlinx.coroutines.launch

/** Half the control height: the lens hugs a fully round outline. */
private val ROUND_RADIUS = Ui.topButtonSize * 0.5f

/**
 * The one floating round button (TopBar drawer toggle, scaffold back, ...):
 * a circle of [Ui.topButtonSize] that refracts whatever is behind it.
 */
@Composable
fun AyanaRoundButton(
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
    content: @Composable () -> Unit,
) {
    val source = remember { MutableInteractionSource() }
    Surface(
        shape = CircleShape,
        color = Color.Transparent,
        contentColor = MaterialTheme.colorScheme.onSurface,
        modifier = modifier.liquidGlass(LocalLiquidBackdrop.current, CircleShape, ROUND_RADIUS),
    ) {
        Box(
            Modifier
                .size(Ui.topButtonSize)
                .clip(CircleShape)
                .pressWash(source)
                .clickable(interactionSource = source, indication = null, role = Role.Button, onClick = onClick),
            contentAlignment = Alignment.Center,
        ) {
            content()
        }
    }
}

/**
 * The one merged pill hosting a row of icon buttons (TopBar right,
 * drawer bottom). Callers only place [AyanaPillIcon]s inside.
 */
@Composable
fun AyanaPill(
    modifier: Modifier = Modifier,
    content: @Composable RowScope.() -> Unit,
) {
    Surface(
        shape = Ui.pillShape,
        color = Color.Transparent,
        contentColor = MaterialTheme.colorScheme.onSurface,
        modifier = modifier.liquidGlass(LocalLiquidBackdrop.current, Ui.pillShape, ROUND_RADIUS),
    ) {
        Row(verticalAlignment = Alignment.CenterVertically, content = content)
    }
}

/**
 * The one icon button for pills. Its only press feedback is the wash, on the same circle every
 * time: no material ripple is drawn on top of it, so the press looks the same everywhere.
 */
@Composable
fun AyanaPillIcon(
    icon: ImageVector,
    contentDescription: String?,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
    /** Off while something covers the button (an open menu), so a tap there is never its. */
    enabled: Boolean = true,
) {
    val source = remember { MutableInteractionSource() }
    Box(
        modifier
            .size(Ui.topButtonSize)
            .clip(CircleShape)
            .pressWash(source)
            .clickable(
                interactionSource = source,
                indication = null,
                role = Role.Button,
                enabled = enabled,
                onClick = onClick,
            ),
        contentAlignment = Alignment.Center,
    ) {
        Icon(
            icon,
            contentDescription = contentDescription,
            tint = MaterialTheme.colorScheme.onSurface,
        )
    }
}

/**
 * Press feedback for the glass controls: a soft wash that comes in as the control is touched and
 * goes out on release. It always comes in whole first: a quick tap is over within a frame or two,
 * and a wash that followed the finger exactly was never seen for one. A press that turns into a
 * scroll goes out from where it is.
 */
@Composable
fun Modifier.pressWash(source: InteractionSource): Modifier {
    val alpha = remember { Animatable(0f) }
    LaunchedEffect(source) {
        var rising: Job? = null
        var held = 0
        source.interactions.collect { interaction ->
            when (interaction) {
                is PressInteraction.Press -> {
                    held++
                    rising = launch { alpha.animateTo(Ui.pressWashAlpha, tween(PRESS_WASH_IN_MS)) }
                }
                is PressInteraction.Release, is PressInteraction.Cancel -> {
                    held--
                    val up = rising
                    launch {
                        if (interaction is PressInteraction.Release) up?.join()
                        // Pressed again meanwhile: the wash stays for that press.
                        if (held <= 0) alpha.animateTo(0f, tween(PRESS_WASH_OUT_MS))
                    }
                }
            }
        }
    }
    val ink = MaterialTheme.colorScheme.onSurface
    // Read while drawing, so the wash repaints the control without composing it again.
    return drawBehind { if (alpha.value > 0f) drawRect(ink, alpha = alpha.value) }
}

private const val PRESS_WASH_IN_MS = 90
private const val PRESS_WASH_OUT_MS = 180
