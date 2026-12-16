package iatheiya.ayana.ui.main

import kotlin.math.roundToInt

import iatheiya.ayana.ui.common.DoneFlashIcon
import iatheiya.ayana.ui.common.rememberDoneFlash
import androidx.compose.material.icons.outlined.Description
import androidx.compose.foundation.layout.offset
import androidx.compose.material.icons.filled.ContentCopy
import androidx.compose.material.icons.filled.Delete
import androidx.compose.material3.IconButton
import androidx.compose.foundation.layout.Row
import androidx.compose.ui.layout.layout
import android.os.Build
import androidx.compose.foundation.clickable
import iatheiya.ayana.ui.common.AyanaPage
import iatheiya.ayana.ui.common.ScreenSwap
import androidx.compose.foundation.layout.Box
import androidx.compose.material.icons.filled.Code
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.material.icons.automirrored.filled.OpenInNew
import androidx.compose.material.icons.outlined.Info
import androidx.compose.material.icons.filled.RestartAlt
import iatheiya.ayana.ui.common.AyanaLight
import iatheiya.ayana.BuildConfig
import androidx.compose.foundation.layout.size
import androidx.compose.ui.platform.LocalUriHandler
import androidx.compose.ui.platform.LocalWindowInfo
import androidx.compose.runtime.LaunchedEffect
import iatheiya.ayana.ui.common.warmLight
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import iatheiya.ayana.util.toast
import android.Manifest
import android.app.Activity
import android.content.Context
import android.content.ContextWrapper
import android.content.Intent
import android.provider.Settings
import androidx.core.app.ActivityCompat
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.ScrollState
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.KeyboardCommandKey
import androidx.compose.material.icons.filled.Palette
import androidx.compose.material.icons.filled.Terminal
import androidx.compose.material.icons.filled.BlurOn
import androidx.compose.material.icons.filled.TextFields
import androidx.compose.material.icons.outlined.Notifications
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.Composable
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import iatheiya.ayana.ui.common.AyanaConfirmDialog
import iatheiya.ayana.ui.theme.Ui
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import iatheiya.ayana.R
import iatheiya.ayana.data.AyanaSettings
import iatheiya.ayana.ui.common.AyanaScaffold
import iatheiya.ayana.util.AyanaLog
import iatheiya.ayana.util.notificationsAllowed
import iatheiya.ayana.util.copyToClipboard
import java.io.File

/** What the settings rooms change, apart from Appearance, which has its own. */
internal class SettingsActions(
    val onEnterSendsChange: (Boolean) -> Unit,
    val onAutocompleteEnabledChange: (Boolean) -> Unit,
    val onDownSetsDraftAsideChange: (Boolean) -> Unit,
    val onAttachSendsNowChange: (Boolean) -> Unit,
    val onFavoritesEnabledChange: (Boolean) -> Unit,
    val onAutoScrollOnSendChange: (Boolean) -> Unit,
    val onScrollHidesKeyboardChange: (Boolean) -> Unit,
    val onSearchWholeChatChange: (Boolean) -> Unit,
    val onSignalLongCommandsChange: (Boolean) -> Unit,
    val onNotificationsAsked: () -> Unit,
    val onWaitForNotificationSettings: () -> Unit,
    val onLongCommandSecChange: (Int) -> Unit,
    val onRawStreamChange: (Boolean) -> Unit,
    val onVirtualizeLargeOutputChange: (Boolean) -> Unit,
    val onPreviewLinesChange: (Int) -> Unit,
    val onOpenKeys: () -> Unit,
)

/** Which room of the settings is on screen: the entry list or one of its sub-rooms. */
internal enum class SettingsPane { ROOT, CHAT, NOTIFICATIONS, APPEARANCE, FONT, ABOUT }

@Composable
internal fun SettingsScreen(
    settings: AyanaSettings,
    actions: SettingsActions,
    /**
     * The open room, owned by the caller: a screen opened from a room (Glass, Glow) replaces the
     * settings on screen, and on its way back the settings must still be in that same room.
     */
    pane: SettingsPane,
    onPaneChange: (SettingsPane) -> Unit,
    appearanceScroll: ScrollState,
    appearance: AppearanceState,
    appearanceActions: AppearanceActions,
    scrollState: ScrollState,
    /** The glow's card, for the Notifications room. */
    glowCard: @Composable () -> Unit,
    /** Everything back to how Ayana ships: every room's settings, the keys, the glass. */
    onResetAll: () -> Unit,
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val context = LocalContext.current

    // Inside settings, back steps out of a sub-room first (the swap below follows the gesture);
    // at the root the outer swap (in MainScreen) closes settings. The back arrow follows the same rule.
    val handleBack: () -> Unit = {
        if (pane != SettingsPane.ROOT) onPaneChange(SettingsPane.ROOT) else onBack()
    }

    // The light About shows is painted now, away from the main thread, so About opens with it
    // already shimmering instead of stopping on its first frame to paint it.
    val windowWidth = LocalWindowInfo.current.containerSize.width
    val lightHeight = with(LocalDensity.current) { ABOUT_LIGHT_HEIGHT.roundToPx() }
    LaunchedEffect(windowWidth, lightHeight) {
        withContext(Dispatchers.Default) { warmLight(windowWidth, lightHeight) }
    }

    AyanaScaffold(onBack = handleBack, modifier = modifier) {
        ScreenSwap(
            target = pane,
            depth = { if (it == SettingsPane.ROOT) 0 else 1 },
            back = if (pane != SettingsPane.ROOT) SettingsPane.ROOT else null,
            onBack = { onPaneChange(SettingsPane.ROOT) },
        ) { shown ->
            when (shown) {
                SettingsPane.ROOT -> AyanaPage(stringResource(R.string.settings), scrollState) {
                    SettingsCard {
                        SettingsEntryRow(
                            icon = Icons.Default.Terminal,
                            title = stringResource(R.string.settings_section_chat),
                            onClick = { onPaneChange(SettingsPane.CHAT) },
                        )

                        SettingsDivider()
                        SettingsEntryRow(
                            icon = Icons.Outlined.Notifications,
                            title = stringResource(R.string.settings_section_notifications),
                            onClick = { onPaneChange(SettingsPane.NOTIFICATIONS) },
                        )
                    }
                    SettingsCard {
                        SettingsEntryRow(
                            icon = Icons.Default.Palette,
                            title = stringResource(R.string.settings_section_appearance),
                            onClick = { onPaneChange(SettingsPane.APPEARANCE) },
                        )
                        SettingsDivider()
                        SettingsEntryRow(
                            icon = Icons.Default.BlurOn,
                            title = stringResource(R.string.glass_title),
                            onClick = appearanceActions.onOpenGlassTuning,
                        )
                        SettingsDivider()
                        SettingsEntryRow(
                            icon = Icons.Default.TextFields,
                            title = stringResource(R.string.appearance_font),
                            onClick = { onPaneChange(SettingsPane.FONT) },
                        )
                        SettingsDivider()
                        SettingsEntryRow(
                            icon = Icons.Default.KeyboardCommandKey,
                            title = stringResource(R.string.keys_title),
                            onClick = actions.onOpenKeys,
                        )
                    }
                    SettingsCard {
                        SettingsEntryRow(
                            icon = Icons.Outlined.Info,
                            title = stringResource(R.string.settings_about),
                            onClick = { onPaneChange(SettingsPane.ABOUT) },
                        )
                    }
                }

                // Everything about the conversation, in one room, in the order things happen: what
                // you write, how it is sent (and the commands kept for sending again), what comes back.
                SettingsPane.CHAT -> AyanaPage(stringResource(R.string.settings_section_chat)) {
                    SettingsCard {
                        SwitchRow(
                            title = stringResource(R.string.settings_enter_sends),
                            subtitle = stringResource(R.string.settings_enter_sends_desc),
                            checked = settings.enterSends,
                            onChange = actions.onEnterSendsChange,
                        )
                        SettingsDivider()
                        SwitchRow(
                            title = stringResource(R.string.settings_autocomplete),
                            subtitle = stringResource(R.string.settings_autocomplete_desc),
                            checked = settings.autocompleteEnabled,
                            onChange = actions.onAutocompleteEnabledChange,
                        )
                        SettingsDivider()
                        SwitchRow(
                            title = stringResource(R.string.settings_down_aside),
                            subtitle = stringResource(R.string.settings_down_aside_desc),
                            checked = settings.downSetsDraftAside,
                            onChange = actions.onDownSetsDraftAsideChange,
                        )
                    }
                    // The commands made for you to send: by the + menu, and the favorites.
                    SettingsCard {
                        SwitchRow(
                            title = stringResource(R.string.settings_attach_sends_now),
                            subtitle = stringResource(R.string.settings_attach_sends_now_desc),
                            checked = settings.attachSendsNow,
                            onChange = actions.onAttachSendsNowChange,
                        )
                        SettingsDivider()
                        SwitchRow(
                            title = stringResource(R.string.favorites),
                            subtitle = stringResource(R.string.settings_favorites_desc),
                            checked = settings.favoritesEnabled,
                            onChange = actions.onFavoritesEnabledChange,
                        )
                    }
                    SettingsCard {
                        SwitchRow(
                            title = stringResource(R.string.settings_auto_scroll),
                            subtitle = stringResource(R.string.settings_auto_scroll_desc),
                            checked = settings.autoScrollOnSend,
                            onChange = actions.onAutoScrollOnSendChange,
                        )
                        SettingsDivider()
                        SwitchRow(
                            title = stringResource(R.string.settings_scroll_hides_keyboard),
                            subtitle = stringResource(R.string.settings_scroll_hides_keyboard_desc),
                            checked = settings.scrollHidesKeyboard,
                            onChange = actions.onScrollHidesKeyboardChange,
                        )
                    }
                    SettingsCard {
                        SwitchRow(
                            title = stringResource(R.string.settings_search_whole),
                            subtitle = stringResource(R.string.settings_search_whole_desc),
                            checked = settings.searchWholeChat,
                            onChange = actions.onSearchWholeChatChange,
                        )
                    }
                }

                // How a command tells you about itself: its end, felt or in the notifications, and the
                // light at the top edge while it runs.
                SettingsPane.NOTIFICATIONS -> AyanaPage(stringResource(R.string.settings_section_notifications)) {
                    // A long command's end: felt, or seen in the notifications while Ayana is away. The
                    // switch turns on only once notifications are allowed: asked for in a dialog, or,
                    // when Android no longer shows one, in the app's notification settings.
                    val askNotifications = rememberLauncherForActivityResult(
                        ActivityResultContracts.RequestPermission(),
                    ) { granted -> if (granted) actions.onSignalLongCommandsChange(true) }
                    SettingsCard {
                        SwitchRow(
                            title = stringResource(R.string.settings_long_signal),
                            subtitle = stringResource(R.string.settings_long_signal_desc),
                            checked = settings.signalLongCommands,
                            onChange = { on ->
                                when {
                                    !on -> actions.onSignalLongCommandsChange(false)
                                    context.notificationsAllowed() -> actions.onSignalLongCommandsChange(true)
                                    settings.notificationsAsked && !mayAskAgain(context) -> {
                                        actions.onWaitForNotificationSettings()
                                        openNotificationSettings(context)
                                    }
                                    else -> {
                                        actions.onNotificationsAsked()
                                        askNotifications.launch(Manifest.permission.POST_NOTIFICATIONS)
                                    }
                                }
                            },
                        )
                        SettingsDivider()
                        // Seconds beside the number, as for the pulse.
                        SliderRow(
                            title = stringResource(R.string.settings_long_after),
                            value = settings.longCommandSec.toFloat(),
                            valueText = stringResource(R.string.settings_seconds, "${settings.longCommandSec}"),
                            range = 3f..120f,
                            onChange = { actions.onLongCommandSecChange(it.roundToInt()) },
                            enabled = settings.signalLongCommands,
                        )
                    }
                    // The light at the top edge while a command runs: how a running command shows.
                    glowCard()
                }

                SettingsPane.APPEARANCE -> AppearancePane(
                    state = appearance,
                    actions = appearanceActions,
                    scrollState = appearanceScroll,
                    // How the answers look: as a raw stream or in blocks, how a large one is held, how
                    // much of a folded one shows.
                    outputCard = {
                        SettingsCard {
                            SwitchRow(
                                title = stringResource(R.string.settings_raw_stream),
                                subtitle = stringResource(R.string.settings_raw_stream_desc),
                                checked = settings.rawStream,
                                onChange = actions.onRawStreamChange,
                            )
                            SettingsDivider()
                            SwitchRow(
                                title = stringResource(R.string.settings_virtualize),
                                subtitle = stringResource(R.string.settings_virtualize_desc),
                                checked = settings.virtualizeLargeOutput,
                                onChange = actions.onVirtualizeLargeOutputChange,
                                // The raw stream is one continuous text, with no blocks to scroll inside.
                                enabled = !settings.rawStream,
                            )
                            SettingsDivider()
                            SliderRow(
                                title = stringResource(R.string.settings_preview_lines),
                                value = settings.previewLines,
                                range = 1f..10f,
                                onChange = actions.onPreviewLinesChange,
                            )
                        }
                    },
                )

                SettingsPane.FONT -> FontPane(state = appearance, actions = appearanceActions)

                SettingsPane.ABOUT -> AyanaPage(stringResource(R.string.settings_about)) {
                    // The icon's light as the room's emblem, across the whole width.
                    AyanaLight(
                        Modifier
                            .fillMaxWidth()
                            .height(ABOUT_LIGHT_HEIGHT),
                    )
                    val uriHandler = LocalUriHandler.current
                    val sourceUrl = stringResource(R.string.about_source_url)
                    // Everything About offers, in one card, like the other rooms.
                    var confirmReset by remember { mutableStateOf(false) }
                    SettingsCard {
                        SettingsEntryRow(
                            icon = Icons.Default.Code,
                            title = stringResource(R.string.about_source),
                            onClick = { uriHandler.openUri(sourceUrl) },
                            trailing = { OpenOutside() },
                        )
                        SettingsDivider()
                        // Actions, not rooms: their words say what they do, so they need no chevron.
                        // The record of what happened, for when something went wrong: copied to send
                        // along, or cleared to start a fresh one before trying again.
                        val copied = rememberDoneFlash()
                        val cleared = rememberDoneFlash()
                        SettingsEntryRow(
                            icon = Icons.Outlined.Description,
                            title = stringResource(R.string.settings_diag),
                            onClick = {
                                copyDiagnostics(context)
                                copied.fire()
                            },
                            trailing = {
                                // Moved out by a button's inner margin, so the last icon ends where the
                                // other rows' icons end, not a margin short of them.
                                Row(
                                    Modifier.inlineInRow().offset(x = ICON_BUTTON_INSET),
                                    verticalAlignment = Alignment.CenterVertically,
                                ) {
                                    IconButton(onClick = {
                                        copyDiagnostics(context)
                                        copied.fire()
                                    }) {
                                        DoneFlashIcon(
                                            Icons.Default.ContentCopy,
                                            flash = copied,
                                            contentDescription = stringResource(R.string.settings_diag_copy),
                                            tint = MaterialTheme.colorScheme.onSurfaceVariant,
                                        )
                                    }
                                    IconButton(onClick = {
                                        clearDiagnostics(context)
                                        cleared.fire()
                                    }) {
                                        DoneFlashIcon(
                                            // Filled, as the copy icon is: the outlined bin looked smaller.
                                            Icons.Default.Delete,
                                            flash = cleared,
                                            contentDescription = stringResource(R.string.settings_diag_clear),
                                            tint = MaterialTheme.colorScheme.onSurfaceVariant,
                                            wobble = true,
                                        )
                                    }
                                }
                            },
                        )
                        SettingsDivider()
                        // The one way back to the defaults, for every room at once. It asks first, as
                        // it undoes a lot.
                        SettingsEntryRow(
                            icon = Icons.Default.RestartAlt,
                            title = stringResource(R.string.glass_reset),
                            onClick = { confirmReset = true },
                            trailing = {},
                        )
                    }
                    if (confirmReset) {
                        AyanaConfirmDialog(
                            title = stringResource(R.string.reset_all_title),
                            text = stringResource(R.string.reset_all_text),
                            onConfirm = {
                                confirmReset = false
                                onResetAll()
                            },
                            onDismiss = { confirmReset = false },
                            confirmLabel = stringResource(R.string.reset_all_confirm),
                            confirmTinted = true,
                        )
                    }
                    // The version, quiet, at the very end.
                    Text(
                        stringResource(R.string.about_version, BuildConfig.VERSION_NAME),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier
                            .align(Alignment.CenterHorizontally)
                            .padding(top = Ui.spaceL),
                    )
                }
            }
        }
    }
}

/**
 * Copies a short header (the app and Android versions), the last crash if there is one, and the
 * journal of this run to the clipboard, then toasts.
 */
private fun copyDiagnostics(context: Context) {
    val crash = crashFile(context).takeIf { it.exists() }?.readText()?.trim()
    val logs = AyanaLog.dump().ifBlank { "(nothing recorded yet)" }
    val text = buildString {
        appendLine("Ayana ${BuildConfig.VERSION_NAME} (${BuildConfig.VERSION_CODE}), Android ${Build.VERSION.RELEASE} (API ${Build.VERSION.SDK_INT})")
        if (crash != null) {
            appendLine()
            appendLine("--- Last crash ---")
            appendLine(crash)
        }
        appendLine()
        appendLine("--- This run ---")
        append(logs)
    }
    context.copyToClipboard(text, "ayana-logs")
    context.toast(R.string.settings_diag_copied)
}

/** Forgets the journal and the last crash, so the next copy holds only what happens from now on. */
private fun clearDiagnostics(context: Context) {
    AyanaLog.clear()
    crashFile(context).delete()
    context.toast(R.string.settings_diag_cleared)
}

private fun crashFile(context: Context) = File(context.filesDir, "crash.log")

/**
 * Buttons sit in a settings row without making it taller: they keep their full touch area, but
 * the row is told they are only as tall as an icon.
 */
private fun Modifier.inlineInRow(): Modifier = layout { measurable, constraints ->
    val placeable = measurable.measure(constraints)
    val height = INLINE_ICON.roundToPx()
    layout(placeable.width, height) { placeable.place(0, (height - placeable.height) / 2) }
}

private val INLINE_ICON = 24.dp

/** The margin an icon button keeps around its icon. */
private val ICON_BUTTON_INSET = 12.dp

/** False once the user has refused for good: Android then answers at once, without a dialog. */
private fun mayAskAgain(context: Context): Boolean {
    val activity = context.findActivity() ?: return true
    return ActivityCompat.shouldShowRequestPermissionRationale(activity, Manifest.permission.POST_NOTIFICATIONS)
}

private fun Context.findActivity(): Activity? = when (this) {
    is Activity -> this
    is ContextWrapper -> baseContext.findActivity()
    else -> null
}

private fun openNotificationSettings(context: Context) {
    context.startActivity(
        Intent(Settings.ACTION_APP_NOTIFICATION_SETTINGS)
            .putExtra(Settings.EXTRA_APP_PACKAGE, context.packageName)
            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK),
    )
}

@Composable
private fun OpenOutside() {
    Icon(
        Icons.AutoMirrored.Filled.OpenInNew,
        contentDescription = null,
        tint = MaterialTheme.colorScheme.onSurfaceVariant,
    )
}


private val ABOUT_LIGHT_HEIGHT = 300.dp
