package iatheiya.ayana.ui.main

import iatheiya.ayana.ui.liquid.rememberLiquidBackdrop

import iatheiya.ayana.ui.liquid.liquidBackdrop

import androidx.compose.material3.MaterialTheme

import androidx.compose.runtime.collectAsState

import androidx.compose.ui.Modifier

import androidx.compose.ui.Alignment

import androidx.compose.foundation.layout.fillMaxSize

import androidx.compose.foundation.layout.Box

import iatheiya.ayana.ui.common.ScreenSwap
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.rememberUpdatedState
import kotlinx.coroutines.delay
import iatheiya.ayana.ui.common.SCREEN_SWAP_MS
import androidx.compose.runtime.SideEffect
import androidx.compose.ui.platform.LocalView
import iatheiya.ayana.data.AWAKE_ALWAYS
import iatheiya.ayana.data.AWAKE_RUNNING
import iatheiya.ayana.ui.liquid.GlassTuning
import iatheiya.ayana.ui.theme.AccentColor
import iatheiya.ayana.ui.theme.SearchHighlight
import androidx.compose.foundation.background
import androidx.compose.foundation.rememberScrollState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.runtime.snapshotFlow
import androidx.compose.ui.platform.LocalContext
import iatheiya.ayana.ui.MainViewModel
import iatheiya.ayana.ui.UiState
import iatheiya.ayana.ui.common.setStatusBarHidden
import iatheiya.ayana.ui.theme.LocalMessageFontSize
import iatheiya.ayana.ui.theme.LocalOutputFontSize
import iatheiya.ayana.util.copyToClipboard
import kotlinx.coroutines.launch

/** Which screen is up (settings, its sub-screens, favourites, or the chat), and the app-wide effects. */
@Composable
internal fun MainScreenRoutes(viewModel: MainViewModel, state: UiState) {

    // Settings keep their scroll position while a sub-page is open, and start at the top again
    // once Settings is left.
    val settingsScroll = rememberScrollState()
    // The open settings room and its scroll live here too: Glass and Glow replace the settings on
    // screen, and going back from them must land in the room they were opened from.
    var settingsPane by rememberSaveable { mutableStateOf(SettingsPane.ROOT) }
    // The chat leaves the screen while settings or the favorites are open; where it was scrolled
    // waits here for it.
    val transcriptMemory = remember { TranscriptMemory() }
    val appearanceScroll = rememberScrollState()
    val scope = rememberCoroutineScope()

    val settings = state.workspace.settings
    val appContext = LocalContext.current.applicationContext

    // Appearance, applied here above the early returns so it holds on whichever screen is open.
    val view = LocalView.current
    val anyRunning = state.workspace.sessions.any { it.running }
    val awake = when (settings.screenAwake) {
        AWAKE_ALWAYS -> true
        AWAKE_RUNNING -> anyRunning
        else -> false
    }
    DisposableEffect(view, awake) {
        view.keepScreenOn = awake
        onDispose { view.keepScreenOn = false }
    }
    // The glass switch lives in GlassTuning (the tuning screen flips it too); it is stored in the
    // settings so it survives a restart: the stored value is applied, and every change is stored.
    LaunchedEffect(settings.glassEnabled) { GlassTuning.enabled = settings.glassEnabled }
    LaunchedEffect(Unit) { snapshotFlow { GlassTuning.enabled }.collect { viewModel.setGlassEnabled(it) } }
    // The same for tinting the glass with the accent (a switch on the Glass screen).
    LaunchedEffect(settings.glassTinted) { AccentColor.tintsGlass = settings.glassTinted }
    LaunchedEffect(Unit) { snapshotFlow { AccentColor.tintsGlass }.collect { viewModel.setGlassTinted(it) } }
    val systemTint = systemAccent()
    SideEffect {
        systemTint?.let { SearchHighlight.background = it }
        AccentColor.softened = settings.tintSoft
        AccentColor.color = resolveTint(settings.tintMode, settings.tintArgb, systemTint)
    }

    // Full screen hides the status bar on every screen; a swipe from the top brings it back for
    // a moment.
    val activity = LocalContext.current as? android.app.Activity
    val immersive = settings.immersiveMode
    LaunchedEffect(activity, immersive) {
        val window = activity?.window ?: return@LaunchedEffect
        setStatusBarHidden(window, window.decorView, hidden = immersive)
    }
    // Settings start over (root room, scrolled to the top) once they are left for the chat; the
    // reset waits until they have faded out, so the leaving screen does not jump while it fades.
    fun closeSettings() = viewModel.setShowSettings(false)

    fun screenOf(glass: Boolean, keys: Boolean, settings: Boolean, favorites: Boolean) = when {
        glass -> Screen.GLASS
        keys -> Screen.KEYS
        settings -> Screen.SETTINGS
        favorites -> Screen.FAVORITES
        else -> Screen.CHAT
    }
    val glass = state.showGlassTuning
    val keys = state.showKeys
    val inSettings = state.showSettings
    val favorites = state.showFavorites
    val screen = screenOf(glass, keys, inSettings, favorites)
    // Back steps out of the screen in front, to the one it was opened over; the gesture shows
    // that screen coming out from under it as it is made.
    val back = when (screen) {
        Screen.GLASS -> screenOf(false, keys, inSettings, favorites)
        Screen.KEYS -> screenOf(false, false, inSettings, favorites)
        Screen.SETTINGS -> screenOf(false, false, false, favorites)
        Screen.FAVORITES -> Screen.CHAT
        Screen.CHAT -> null
    }
    // While a deletion can be taken back, the screens are recorded for the bar's glass to bend.
    val undoOffer by viewModel.undo.collectAsState()
    val screensBackdrop = rememberLiquidBackdrop()
    Box(Modifier.fillMaxSize()) {
    Box(
        Modifier
            .fillMaxSize()
            .then(if (undoOffer != null) Modifier.liquidBackdrop(screensBackdrop, MaterialTheme.colorScheme.background) else Modifier),
    ) {
    ScreenSwap(
        target = screen,
        depth = Screen::depth,
        back = back,
        // The chat stays built under every other screen: back to it is only a slide.
        keep = { it == Screen.CHAT },
        // Every screen but the chat has the back button in the same corner: between two of them it
        // stays put, one button, as it does between the settings rooms.
        pinsBack = { it != Screen.CHAT },
        onBack = {
            when (screen) {
                Screen.GLASS -> viewModel.setShowGlassTuning(false)
                Screen.KEYS -> viewModel.setShowKeys(false)
                Screen.SETTINGS -> closeSettings()
                Screen.FAVORITES -> viewModel.setShowFavorites(false)
                Screen.CHAT -> {}
            }
        },
    ) { shown ->
        when (shown) {
            Screen.GLASS -> {
                GlassTuningScreen(onBack = { viewModel.setShowGlassTuning(false) })
            }
            Screen.KEYS -> {
                KeysScreen(
                    keys = effectiveKeyRow(state.workspace.customKeys),
                    keyRowVisible = state.workspace.settings.keyRowVisible,
                    keyRows = state.workspace.settings.keyRows,
                    keyCols = state.workspace.settings.keyCols,
                    onKeyRowVisibleChange = viewModel::setKeyRowVisible,
                    onKeyRowsChange = viewModel::setKeyRows,
                    onKeyColsChange = viewModel::setKeyCols,
                    onKeysChange = viewModel::setCustomKeys,
                    onBack = { viewModel.setShowKeys(false) },
                )
            }
            Screen.SETTINGS -> {
                val leftFor by rememberUpdatedState(screen)
                DisposableEffect(Unit) {
                    onDispose {
                        if (leftFor == Screen.CHAT) {
                            settingsPane = SettingsPane.ROOT
                            scope.launch {
                                settingsScroll.scrollTo(0)
                                appearanceScroll.scrollTo(0)
                            }
                        }
                    }
                }
                val settingsActions = remember(viewModel) {
                    SettingsActions(
                        onEnterSendsChange = viewModel::setEnterSends,
                        onAutocompleteEnabledChange = viewModel::setAutocompleteEnabled,
                        onDownSetsDraftAsideChange = viewModel::setDownSetsDraftAside,
                        onAttachSendsNowChange = viewModel::setAttachSendsNow,
                        onFavoritesEnabledChange = viewModel::setFavoritesEnabled,
                        onAutoScrollOnSendChange = viewModel::setAutoScrollOnSend,
                        onScrollHidesKeyboardChange = viewModel::setScrollHidesKeyboard,
                        onSearchWholeChatChange = viewModel::setSearchWholeChat,
                        onSignalLongCommandsChange = viewModel::setSignalLongCommands,
                        onNotificationsAsked = viewModel::markNotificationsAsked,
                        onWaitForNotificationSettings = viewModel::waitForNotificationSettings,
                        onLongCommandSecChange = viewModel::setLongCommandSec,
                        onRawStreamChange = viewModel::setRawStream,
                        onVirtualizeLargeOutputChange = viewModel::setVirtualizeLargeOutput,
                        onPreviewLinesChange = viewModel::setPreviewLines,
                        onOpenKeys = { viewModel.setShowKeys(true) },
                    )
                }
                SettingsScreen(
                    scrollState = settingsScroll,
                    onResetAll = viewModel::resetAllSettings,
                    pane = settingsPane,
                    // Going back out of a room forgets where it was scrolled; going deeper (Appearance into
                    // Glass) keeps it, since this screen stays put underneath.
                    onPaneChange = { next ->
                        if (next == SettingsPane.ROOT && settingsPane == SettingsPane.APPEARANCE) {
                            scope.launch {
                                delay(SCREEN_SWAP_MS.toLong())
                                appearanceScroll.scrollTo(0)
                            }
                        }
                        settingsPane = next
                    },
                    appearanceScroll = appearanceScroll,
                    appearance = AppearanceState(
                        immersiveMode = settings.immersiveMode,
                        screenAwake = settings.screenAwake,
                        tintMode = settings.tintMode,
                        tintArgb = settings.tintArgb,
                        tintSoft = settings.tintSoft,
                        font = settings.font,
                        hasCustomFont = settings.customFontVersion != 0L,
                        hasWallpaper = settings.wallpaperVersion != 0L,
                        wallpaperDimPct = settings.wallpaperDimPct,
                        wallpaperBlurDp = settings.wallpaperBlurDp,
                        pinchZoomEnabled = settings.pinchZoomEnabled,
                        greetingAnimated = settings.greetingAnimated,
                        outputFontSizeSp = settings.outputFontSizeSp,
                        bubbleFontSizeSp = settings.bubbleFontSizeSp,
                    ),
                    appearanceActions = AppearanceActions(
                        onImmersiveModeChange = viewModel::setImmersiveMode,
                        onScreenAwakeChange = viewModel::setScreenAwake,
                        onTintChange = viewModel::setTint,
                        onTintSoftChange = viewModel::setTintSoft,
                        onFontChange = viewModel::setFont,
                        onFontPicked = { uri -> viewModel.importCustomFont(uri, appContext) },
                        onWallpaperPicked = { uri -> viewModel.importWallpaper(uri, appContext) },
                        onRemoveWallpaper = viewModel::removeWallpaper,
                        onWallpaperDimChange = viewModel::setWallpaperDim,
                        onWallpaperBlurChange = viewModel::setWallpaperBlur,
                        onPinchZoomEnabledChange = viewModel::setPinchZoomEnabled,
                        onGreetingAnimatedChange = viewModel::setGreetingAnimated,
                        onOutputFontSizeChange = viewModel::setOutputFontSize,
                        onBubbleFontSizeChange = viewModel::setBubbleFontSize,
                        onOpenGlassTuning = { viewModel.setShowGlassTuning(true) },
                    ),
                    glowCard = {
                        GlowCard(
                            glowEnabled = settings.glowEnabled,
                            glowStrengthPct = settings.glowStrengthPct,
                            glowHeightDp = settings.glowHeightDp,
                            glowWidthPct = settings.glowWidthPct,
                            glowPeriodMs = settings.glowPeriodMs,
                            onGlowEnabledChange = viewModel::setGlowEnabled,
                            onGlowStrengthChange = viewModel::setGlowStrengthPct,
                            onGlowHeightChange = viewModel::setGlowHeightDp,
                            onGlowWidthChange = viewModel::setGlowWidthPct,
                            onGlowPeriodChange = viewModel::setGlowPeriodMs,
                        )
                    },
                    settings = settings,
                    actions = settingsActions,
                    onBack = { closeSettings() },
                )
            }
            Screen.FAVORITES -> {
                FavoritesScreen(
                    favorites = state.workspace.favorites,
                    onBack = { viewModel.setShowFavorites(false) },
                    // A tap puts the command in the composer and goes back to the chat; Run sends it,
                    // Copy keeps it for elsewhere, from the long-press menu.
                    onInsert = { text ->
                        viewModel.insertFavorite(text)
                        viewModel.setShowFavorites(false)
                    },
                    onRun = viewModel::executeDirectly,
                    onCopy = { text -> appContext.copyToClipboard(text, "ayana-favorite") },
                    onAdd = viewModel::addFavorite,
                    onEdit = viewModel::updateFavorite,
                    onTogglePin = viewModel::togglePinFavorite,
                    onDelete = viewModel::deleteFavorite,
                )
            }
            Screen.CHAT -> {
                CompositionLocalProvider(
                    LocalOutputFontSize provides state.workspace.settings.outputFontSizeSp,
                    LocalMessageFontSize provides state.workspace.settings.bubbleFontSizeSp,
                    LocalTranscriptMemory provides transcriptMemory,
                ) {
                    MainScreenContent(viewModel, state)
                }
            }
        }
    }
    }
    // Over every screen: a deletion just made, to take back.
    UndoBar(viewModel, screensBackdrop, Modifier.align(Alignment.BottomCenter))
    }
}

/**
 * The screens [MainScreenRoutes] swaps between, by how deep each lies under the chat: each deeper
 * than any it can be opened over (settings over favourites, the glass tuning over the keys).
 */
internal enum class Screen(val depth: Int) { CHAT(0), FAVORITES(1), SETTINGS(2), KEYS(3), GLASS(4) }
