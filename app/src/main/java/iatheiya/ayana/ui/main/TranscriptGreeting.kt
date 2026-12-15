package iatheiya.ayana.ui.main

import iatheiya.ayana.ui.common.rememberShimmerCycle
import iatheiya.ayana.ui.common.sweptWithIconColours
import iatheiya.ayana.ui.common.COLOUR_CYCLE_NANOS
import androidx.compose.ui.graphics.Shadow
import androidx.compose.ui.text.TextStyle
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import iatheiya.ayana.R

@Composable
internal fun EmptyGreeting(animated: Boolean, modifier: Modifier = Modifier) {
    Column(
        modifier = modifier.padding(horizontal = 32.dp),
        horizontalAlignment = Alignment.CenterHorizontally,
    ) {
        ShimmeringName(stringResource(R.string.greeting_title), MaterialTheme.typography.headlineSmall, animated)
        Spacer(Modifier.height(8.dp))
        Text(
            text = stringResource(R.string.greeting_hint),
            style = MaterialTheme.typography.bodyMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
}

/**
 * The name in the icon's colours, sweeping across it from left to right in bands that lean like
 * a backslash, brightening and dimming as they go, with a faint glow around it. With [animated]
 * off it is the plain white name, nothing more.
 */
@Composable
internal fun ShimmeringName(text: String, style: TextStyle, animated: Boolean) {
    if (!animated) {
        Text(text = text, style = style, color = Color.White)
        return
    }
    val shade = rememberShimmerCycle()
    val colours = rememberShimmerCycle(cycleNanos = COLOUR_CYCLE_NANOS)
    // Two layers of the same text: the glow behind, on its own, so the colours never fill it; and
    // over it the letters, filled with the colours.
    Box(contentAlignment = Alignment.Center) {
        Text(
            text = text,
            style = style.copy(shadow = Shadow(color = NAME_GLOW, blurRadius = NAME_GLOW_BLUR)),
            color = Color.Transparent,
        )
        Text(
            text = text,
            style = style,
            color = Color.White,
            modifier = Modifier.sweptWithIconColours(colours = colours, shade = shade),
        )
    }
}

internal const val NAME_GLOW_BLUR = 20f
internal val NAME_GLOW = Color(0x66B9A0FF)
