package iatheiya.ayana.ui.main

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInVertically
import androidx.compose.animation.slideOutVertically
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.ime
import androidx.compose.foundation.layout.navigationBars
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.union
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Close
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.withFrameMillis
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import iatheiya.ayana.R
import iatheiya.ayana.ui.MainViewModel
import iatheiya.ayana.ui.UndoOffer
import iatheiya.ayana.ui.theme.Ui
import iatheiya.ayana.ui.theme.glassInk
import iatheiya.ayana.ui.liquid.LiquidBackdrop
import iatheiya.ayana.ui.liquid.liquidGlass
import androidx.compose.material3.LocalContentColor
import androidx.compose.ui.graphics.Color

/**
 * A chat or a favourite just deleted can be taken back for a few seconds: a bar at the bottom,
 * over every screen, says what went, with a ring beside it running down the time left, Undo to
 * take it back, and a cross to let it go at once.
 */
@Composable
internal fun UndoBar(viewModel: MainViewModel, backdrop: LiquidBackdrop, modifier: Modifier = Modifier) {
    val offer by viewModel.undo.collectAsState()
    // The last offer stays on the bar while it slides away.
    var shown by remember { mutableStateOf<UndoOffer?>(null) }
    if (offer != null) shown = offer
    AnimatedVisibility(
        visible = offer != null,
        modifier = modifier,
        enter = slideInVertically(tween(UNDO_SLIDE_MS)) { it / 2 } + fadeIn(tween(UNDO_SLIDE_MS)),
        exit = slideOutVertically(tween(UNDO_SLIDE_MS)) { it / 2 } + fadeOut(tween(UNDO_SLIDE_MS)),
    ) {
        val current = shown ?: return@AnimatedVisibility
        // Glass like the composer and the menus, bending the screen under it.
        Surface(
            shape = RoundedCornerShape(UNDO_CORNER),
            color = Color.Transparent,
            contentColor = glassInk(),
            modifier = Modifier
                .windowInsetsPadding(WindowInsets.navigationBars.union(WindowInsets.ime))
                .padding(horizontal = Ui.spaceL, vertical = Ui.spaceL)
                .widthIn(max = UNDO_MAX_WIDTH)
                .fillMaxWidth()
                .liquidGlass(backdrop, RoundedCornerShape(UNDO_CORNER), UNDO_CORNER, strong = true),
        ) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                modifier = Modifier.padding(start = Ui.spaceL, end = Ui.spaceXs),
            ) {
                TimeLeftRing(current)
                Spacer(Modifier.width(Ui.spaceM))
                Text(
                    text = stringResource(
                        when (current.kind) {
                            UndoOffer.Kind.Chat -> R.string.undo_chat_deleted
                            UndoOffer.Kind.Favorite -> R.string.undo_favorite_deleted
                        },
                    ),
                    style = MaterialTheme.typography.bodyLarge,
                    modifier = Modifier.weight(1f),
                )
                TextButton(onClick = viewModel::undo) {
                    Text(
                        stringResource(R.string.undo_action),
                        style = MaterialTheme.typography.labelLarge,
                        color = LocalContentColor.current,
                    )
                }
                IconButton(onClick = viewModel::closeUndo) {
                    Icon(Icons.Default.Close, contentDescription = stringResource(R.string.cd_close))
                }
            }
        }
    }
}

/** A ring that empties as the time to take the deletion back runs out. */
@Composable
private fun TimeLeftRing(offer: UndoOffer) {
    // Read off the real clock, not run as an animation: animations follow the phone's animation
    // speed setting, and the ring ran out early, the bar staying on, empty, until the real time did.
    val left = remember(offer.serial) { mutableFloatStateOf(1f) }
    LaunchedEffect(offer.serial) {
        while (left.floatValue > 0f) {
            withFrameMillis {
                val gone = (android.os.SystemClock.uptimeMillis() - offer.madeAt).toFloat() / offer.millis
                left.floatValue = (1f - gone).coerceIn(0f, 1f)
            }
        }
    }
    val track = LocalContentColor.current.copy(alpha = 0.2f)
    val ring = MaterialTheme.colorScheme.primary
    Box(Modifier.size(UNDO_RING), contentAlignment = Alignment.Center) {
        Canvas(Modifier.size(UNDO_RING)) {
            val width = UNDO_RING_WIDTH.toPx()
            val stroke = Stroke(width = width, cap = StrokeCap.Round)
            val inset = width / 2
            val arcSize = androidx.compose.ui.geometry.Size(size.width - width, size.height - width)
            val topLeft = androidx.compose.ui.geometry.Offset(inset, inset)
            drawArc(track, 0f, 360f, false, topLeft, arcSize, style = stroke)
            // Read here, as it is drawn: the ring runs down without anything built again.
            drawArc(ring, -90f, 360f * left.floatValue, false, topLeft, arcSize, style = stroke)
        }
    }
}

private val UNDO_CORNER = 28.dp
private val UNDO_MAX_WIDTH = 560.dp
private val UNDO_RING = 22.dp
private val UNDO_RING_WIDTH = 2.5.dp
private const val UNDO_SLIDE_MS = 220
