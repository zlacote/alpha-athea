package iatheiya.ayana.ui.main

import androidx.compose.runtime.Composable
import androidx.compose.ui.res.stringResource
import iatheiya.ayana.R
import kotlin.math.roundToInt

/**
 * The glow of a running command, as one card for the Notifications room: the switch on top, and
 * under it what the glow is like, greyed out while it is off.
 */
@Composable
internal fun GlowCard(
    glowEnabled: Boolean,
    glowStrengthPct: Int,
    glowHeightDp: Int,
    glowWidthPct: Int,
    glowPeriodMs: Int,
    onGlowEnabledChange: (Boolean) -> Unit,
    onGlowStrengthChange: (Int) -> Unit,
    onGlowHeightChange: (Int) -> Unit,
    onGlowWidthChange: (Int) -> Unit,
    onGlowPeriodChange: (Int) -> Unit,
) {
    SettingsCard {
        SwitchRow(
            title = stringResource(R.string.settings_glow),
            subtitle = stringResource(R.string.settings_glow_desc),
            checked = glowEnabled,
            onChange = onGlowEnabledChange,
        )
        SettingsDivider()
        SliderRow(
            title = stringResource(R.string.settings_glow_strength),
            value = glowStrengthPct,
            range = 10f..100f,
            onChange = onGlowStrengthChange,
            enabled = glowEnabled,
        )
        SettingsDivider()
        SliderRow(
            title = stringResource(R.string.settings_glow_height),
            value = glowHeightDp,
            range = 12f..56f,
            onChange = onGlowHeightChange,
            enabled = glowEnabled,
        )
        SettingsDivider()
        SliderRow(
            title = stringResource(R.string.settings_glow_width),
            value = glowWidthPct,
            range = 40f..100f,
            onChange = onGlowWidthChange,
            enabled = glowEnabled,
        )
        SettingsDivider()
        // In seconds, to a tenth: a millisecond is finer than anyone can see.
        SliderRow(
            title = stringResource(R.string.settings_glow_period),
            value = glowPeriodMs / 1000f,
            valueText = stringResource(R.string.settings_seconds, "%.1f".format(glowPeriodMs / 1000f)),
            range = 1f..5f,
            onChange = { onGlowPeriodChange((it * 10).roundToInt() * 100) },
            enabled = glowEnabled,
        )
    }
}
