package iatheiya.ayana.ui.main

import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.ui.zIndex
import iatheiya.ayana.session.Attachments
import iatheiya.ayana.ui.common.AyanaDrawer
import iatheiya.ayana.ui.common.ScreenSwap
import iatheiya.ayana.ui.common.rememberAyanaDrawerState
import iatheiya.ayana.util.toast
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.input.pointer.positionChange
import androidx.compose.ui.input.nestedscroll.NestedScrollConnection
import androidx.compose.ui.input.nestedscroll.NestedScrollSource
import androidx.compose.ui.input.nestedscroll.nestedScroll
import kotlin.math.abs
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.scaleIn
import androidx.compose.animation.scaleOut
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.material.icons.filled.KeyboardArrowDown
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.positionInRoot
import androidx.compose.ui.unit.IntOffset
import iatheiya.ayana.ui.common.pressWash
import kotlin.math.roundToInt
import android.graphics.Typeface
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.rememberUpdatedState
import kotlinx.coroutines.delay
import iatheiya.ayana.ui.common.SCREEN_SWAP_MS
import iatheiya.ayana.ui.common.LocalScreenInFront
import androidx.compose.runtime.SideEffect
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.text.font.FontFamily
import iatheiya.ayana.data.AWAKE_ALWAYS
import iatheiya.ayana.data.AWAKE_RUNNING
import iatheiya.ayana.data.FONT_CUSTOM
import iatheiya.ayana.ui.theme.withFamily
import iatheiya.ayana.data.FONT_MONO
import iatheiya.ayana.data.FONT_SERIF
import iatheiya.ayana.ui.liquid.GlassTuning
import iatheiya.ayana.ui.theme.AccentColor
import iatheiya.ayana.ui.theme.SearchHighlight
import iatheiya.ayana.ui.theme.LocalTranscriptFont
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.asPaddingValues
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.ime
import androidx.compose.foundation.layout.imePadding
import androidx.compose.foundation.layout.navigationBars
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBars
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ContentCopy
import androidx.compose.material.icons.filled.InsertLink
import androidx.compose.material.icons.filled.TextFields
import androidx.compose.material3.Icon
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.LocalRippleConfiguration
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.RippleConfiguration
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.key
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.runtime.snapshotFlow
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.layout.layout
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.platform.LocalFocusManager
import androidx.compose.ui.platform.LocalSoftwareKeyboardController
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import iatheiya.ayana.R
import iatheiya.ayana.ui.MainViewModel
import iatheiya.ayana.session.WorkspaceEvent
import iatheiya.ayana.ui.UiState
import iatheiya.ayana.ui.common.AyanaDialogContainer
import iatheiya.ayana.ui.common.ContextMenuLayer
import iatheiya.ayana.ui.common.ContextMenuState
import iatheiya.ayana.ui.common.LocalContextMenu
import iatheiya.ayana.ui.common.LocalImmersive
import iatheiya.ayana.ui.common.setStatusBarHidden
import iatheiya.ayana.ui.liquid.LiquidBackdrop
import iatheiya.ayana.ui.liquid.LocalLiquidBackdrop
import iatheiya.ayana.ui.liquid.liquidBackdrop
import iatheiya.ayana.ui.liquid.Edge
import iatheiya.ayana.ui.liquid.edgeBlur
import iatheiya.ayana.ui.liquid.edgeDim
import iatheiya.ayana.ui.liquid.backdropGap
import iatheiya.ayana.ui.liquid.liquidGlass
import iatheiya.ayana.ui.liquid.rememberLiquidBackdrop
import iatheiya.ayana.ui.theme.LocalMessageFontSize
import iatheiya.ayana.ui.theme.LocalOutputFontSize
import iatheiya.ayana.ui.theme.Ui
import iatheiya.ayana.util.copyToClipboard
import kotlinx.coroutines.launch

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun MainScreen(viewModel: MainViewModel) {
    val state by viewModel.state.collectAsStateWithLifecycle()
    val settings = state.workspace.settings
    // The chosen font is the app's font, on every screen, not only in the transcript.
    val font = remember(settings.font, settings.customFontVersion) {
        when (settings.font) {
            FONT_MONO -> FontFamily.Monospace
            FONT_SERIF -> FontFamily.Serif
            FONT_CUSTOM -> runCatching { FontFamily(Typeface.createFromFile(viewModel.customFontFile())) }.getOrNull()
            else -> null
        }
    }
    val baseTypography = MaterialTheme.typography
    MaterialTheme(
        colorScheme = MaterialTheme.colorScheme,
        typography = remember(font, baseTypography) { baseTypography.withFamily(font) },
    ) {
        // A press lights up in the accent colour, when one is chosen.
        val ripple = AccentColor.shown?.let { RippleConfiguration(color = it) } ?: LocalRippleConfiguration.current
        CompositionLocalProvider(
            LocalTranscriptFont provides font,
            LocalRippleConfiguration provides ripple,
            LocalImmersive provides settings.immersiveMode,
        ) {
            MainScreenRoutes(viewModel, state)
        }
    }
}

/** Which screen is up (settings, its sub-screens, favourites, or the chat), and the app-wide effects. */
@Composable
private fun MainScreenRoutes(viewModel: MainViewModel, state: UiState) {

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

/**
 * The screens [MainScreenRoutes] swaps between, by how deep each lies under the chat: each deeper
 * than any it can be opened over (settings over favourites, the glass tuning over the keys).
 */
private enum class Screen(val depth: Int) { CHAT(0), FAVORITES(1), SETTINGS(2), KEYS(3), GLASS(4) }

@Composable
private fun MainScreenContent(viewModel: MainViewModel, state: UiState) {
    val composerBackdrop = rememberLiquidBackdrop()
    val contextMenu = remember { ContextMenuState() }
    val flight = remember { MessageFlight() }
    val composerFocus = remember { FocusRequester() }
    // Every glass surface on this screen refracts the same transcript backdrop.
    CompositionLocalProvider(
        LocalLiquidBackdrop provides composerBackdrop,
        LocalContextMenu provides contextMenu,
        LocalMessageFlight provides flight,
        LocalComposerFocus provides composerFocus,
    ) {
        MainScreenBody(viewModel, state, composerBackdrop)
    }
}

@Composable
private fun MainScreenBody(viewModel: MainViewModel, state: UiState, composerBackdrop: LiquidBackdrop) {
    val context = LocalContext.current
    val drawerState = rememberAyanaDrawerState()
    val scope = rememberCoroutineScope()
    val density = LocalDensity.current
    // Measured height of the composer and key row: the transcript keeps its last line above them.
    var bottomBarHeight by remember { mutableStateOf(0.dp) }
    // The same height in pixels, read by the transcript while it is laid out (see BottomBar).
    val barHeightPx = remember { mutableIntStateOf(0) }
    // The bottom bar as drawn, which the + panel's glass bends along with the chat behind it.
    val barBackdrop = rememberLiquidBackdrop()
    // The chat as it is, before its soft edges: what they blur.
    val contentBackdrop = rememberLiquidBackdrop()
    // The transcript is scrolled up from its end: the composer offers a jump back down.
    var jumpAvailable by remember { mutableStateOf(false) }
    // Where the send circle is, and where this screen's box is, both in window coordinates.
    var sendBounds by remember { mutableStateOf(Rect.Zero) }
    var panelBounds by remember { mutableStateOf(Rect.Zero) }
    var screenOrigin by remember { mutableStateOf(Offset.Zero) }
    // The + panel, and the system picker it opens (several files can be picked at once).
    var attachOpen by remember { mutableStateOf(false) }
    var attachAction by remember { mutableStateOf<String?>(null) }
    val filePicker = rememberLauncherForActivityResult(ActivityResultContracts.OpenMultipleDocuments()) { uris ->
        val action = attachAction
        attachAction = null
        if (uris.isNotEmpty() && action != null) viewModel.importAttachments(uris, action, context)
    }
    fun pickFiles(action: String) {
        attachAction = action
        filePicker.launch(arrayOf("*/*"))
    }

    // Native toasts: the system renders them, no custom surfaces needed.
    LaunchedEffect(viewModel) {
        // Several shells ended together (the system stopping them all while Ayana was away) say
        // so once, not once each.
        var lastExitToast = 0L
        viewModel.events.collect { event ->
            val message = when (event) {
                WorkspaceEvent.ShellStartFailed ->
                    context.getString(R.string.shell_start_failed)

                is WorkspaceEvent.ShellExited -> {
                    val now = android.os.SystemClock.uptimeMillis()
                    if (now - lastExitToast < EXIT_TOAST_QUIET_MS) return@collect
                    lastExitToast = now
                    if (event.restarted) {
                        context.getString(R.string.shell_restarted, event.exitCode)
                    } else {
                        context.getString(R.string.shell_exited, event.exitCode)
                    }
                }
            }
            context.toast(message)
        }
    }

    val current = state.workspace.sessions.firstOrNull { it.id == state.workspace.currentSessionId }

    // The composer's caret handle lives in its own popup window, above the drawer. As soon as the
    // drawer starts to open, the composer lets go of focus, so the handle (and the keyboard) go away
    // instead of floating over the sessions list.
    val focusManager = LocalFocusManager.current
    LaunchedEffect(drawerState) {
        snapshotFlow { drawerState.isVisible }.collect { opening -> if (opening) focusManager.clearFocus() }
    }
    // Kept built under another screen, the chat lets go of the keyboard and the caret.
    val inFront = LocalScreenInFront.current
    LaunchedEffect(inFront) {
        if (!inFront) focusManager.clearFocus()
    }

    // A screen opened from the drawer covers the chat; the drawer is put away behind it once it is
    // covered, as messengers do, so going back shows the chat itself. Left open, it showed, cut and
    // shifted, behind the screen being swiped away, and looked like a stray copy of the menu.
    val drawerScope = rememberCoroutineScope()
    fun shutDrawerBehind() {
        drawerScope.launch {
            delay(SCREEN_SWAP_MS.toLong())
            drawerState.shut()
        }
    }

    // One beat for every running command shown (the glow, the drawer's dots), while any runs.
    val anyRunning = state.workspace.sessions.any { it.running }
    val beat = if (anyRunning) rememberCommandPulse(state.workspace.settings.glowPeriodMs) else null
    CompositionLocalProvider(LocalCommandPulse provides beat) {
    AyanaDrawer(
        state = drawerState,
        // Drawer swipes must not fight with fullscreen overlays.
        enabled = !state.editorExpanded && state.selectTextPayload == null,
        drawerContent = {
            SessionsDrawerContent(
                sessions = state.workspace.sessions,
                currentSessionId = state.workspace.currentSessionId,
                onSelectSession = { id ->
                    viewModel.selectSession(id)
                    drawerState.close()
                },
                onRenameSession = viewModel::requestRename,
                onTogglePin = viewModel::togglePin,
                onDeleteSession = viewModel::requestDelete,
                onOpenFavorites = if (state.workspace.settings.favoritesEnabled) {
                    {
                        viewModel.setShowFavorites(true)
                        shutDrawerBehind()
                    }
                } else {
                    null
                },
                onSettings = {
                    viewModel.setShowSettings(true)
                    shutDrawerBehind()
                },
            )
        },
    ) {
        Scaffold(
            containerColor = MaterialTheme.colorScheme.background,
            // Full-bleed: the scrim and floating top buttons must reach
            // the status bar; insets are handled per-component instead.
            contentWindowInsets = WindowInsets(0, 0, 0, 0),
        ) { padding ->
            val statusBarTop = WindowInsets.statusBars.asPaddingValues().calculateTopPadding()
            // The soft edges at the top and the bottom: the same reach past each system bar.
            val topScrimHeight = statusBarTop + Ui.edgeFadeExtent
            val keyRowDocked = state.workspace.settings.keyRowVisible && state.workspace.search == null
            val bottomEdgeHeight = WindowInsets.navigationBars.asPaddingValues().calculateBottomPadding() + Ui.edgeFadeExtent
            // Outer Box overlays TopBar/scrim above the Column so the menu
            // scrim covers the whole screen (transcript + composer + key row),
            // not just the transcript area — dismiss works from any tap.
            Box(
                Modifier
                    .fillMaxSize()
                    .padding(padding)
                    .imePadding()
                    .background(MaterialTheme.colorScheme.background)
                    .onGloballyPositioned { screenOrigin = it.positionInRoot() },
            ) {
                // The bottom bar is measured first, so the transcript's room under it is known in
                // the same layout that changes it: a send that shrinks the composer moves the
                // newest message down with it at once, not a frame later.
                BottomBar(
                    viewModel = viewModel,
                    state = state,
                    draft = if (current != null) current.draft.orEmpty() else "",
                    suggestion = if (state.workspace.search == null) state.workspace.suggestion else null,
                    composerBackdrop = composerBackdrop,
                    onSendBounds = { sendBounds = it },
                    onPanelBounds = { panelBounds = it },
                    onAttach = { attachOpen = true },
                    // The caret and its handle (which lives above everything) step aside while the
                    // + panel is open; the keyboard stays.
                    caretHidden = attachOpen,
                    modifier = Modifier
                        .align(Alignment.BottomStart)
                        .fillMaxWidth()
                        // Drawn over the transcript, though measured before it.
                        .zIndex(1f)
                        // Recorded as drawn (its glass and its words), for the + panel over it.
                        .liquidBackdrop(barBackdrop)
                        .onSizeChanged {
                            barHeightPx.intValue = it.height
                            bottomBarHeight = with(density) { it.height.toDp() }
                        },
                )

                // Transcript fills the available area; the bottom bar
                // (InputBar + key row) floats above it for both the
                // session and the empty state, wired in exactly one place.
                if (current != null) {
                    Box(
                        Modifier
                            .fillMaxSize()
                            .liquidBackdrop(composerBackdrop, MaterialTheme.colorScheme.background),
                    ) {
                    // The chat and its wallpaper, recorded on their own for the soft edges to blur;
                    // the edges then lie over them inside what the glass sees, so the composer's
                    // glass shows them blurred and dark as they are on screen.
                    Box(
                        Modifier
                            .fillMaxSize()
                            .liquidBackdrop(contentBackdrop, MaterialTheme.colorScheme.background),
                    ) {
                        // Inside the backdrop, so the glass refracts the wallpaper like any content.
                        Wallpaper(
                            file = viewModel.wallpaperFile(),
                            version = state.workspace.settings.wallpaperVersion,
                            dimPct = state.workspace.settings.wallpaperDimPct,
                            blurDp = state.workspace.settings.wallpaperBlurDp,
                        )
                        val overlayBottom = bottomBarHeight + Ui.contentPaddingV
                        val fullScreen = current.fullScreen
                        if (fullScreen != null) {
                            FullScreenView(
                                screen = fullScreen,
                                contentTopPadding = statusBarTop + Ui.topBarContentTop,
                                contentBottomPadding = overlayBottom,
                                onAreaResized = viewModel::onTranscriptAreaResized,
                                modifier = Modifier.fillMaxSize(),
                            )
                        } else key(current.id) {
                            // Each chat its own list: nothing of one (its items, its scroll) shows in another.
                            TranscriptView(
                                session = current,
                                search = state.workspace.search,
                                scrollRequests = viewModel.scrollRequests,
                                jumpToBottom = viewModel.jumpToBottom,
                                pageScroll = viewModel.pageScroll,
                                previewLines = state.workspace.settings.previewLines,
                                contentTopPadding = statusBarTop + Ui.topBarContentTop,
                                contentBottomPadding = overlayBottom,
                                contentBottomPaddingNow = { with(density) { barHeightPx.intValue.toDp() } + Ui.contentPaddingV },
                                onJumpAvailableChange = { jumpAvailable = it },
                                pinchZoomEnabled = state.workspace.settings.pinchZoomEnabled,
                                greetingAnimated = state.workspace.settings.greetingAnimated || current.id == state.workspace.settings.introSessionId,
                                virtualizeLargeOutput = state.workspace.settings.virtualizeLargeOutput,
                                onTranscriptFontZoom = viewModel::onTranscriptFontZoom,
                                onToggleBlock = viewModel::toggleBlockCollapsed,
                                onRevealBlock = viewModel::revealBlock,
                                onLocateBlock = { blockId ->
                                    current.blocks.indexOfFirst { it.block.id == blockId }
                                },
                                onCopyCommand = { text ->
                                    context.copyToClipboard(text, "ayana-command")
                                },
                                onCopyOutput = { text ->
                                    context.copyToClipboard(text, "ayana-output")
                                },
                                onSelectCommandText = viewModel::showSelectText,
                                onAddToFavorites = if (state.workspace.settings.favoritesEnabled) viewModel::addFavorite else null,
                                onAreaResized = viewModel::onTranscriptAreaResized,
                                onLoadEarlier = viewModel::loadEarlier,
                                modifier = Modifier
                                    .fillMaxSize()
                                    .hidesKeyboardOnScroll(state.workspace.settings.scrollHidesKeyboard),
                            )
                        }
                    }
                        // The soft edges and the glow of a running command are part of what the glass
                        // sees, so a panel over them (the drawer, the composer) shows them through it;
                        // they stay under the top buttons.
                        Box(
                            Modifier
                                .fillMaxWidth()
                                .height(topScrimHeight)
                                .align(Alignment.TopStart)
                                .edgeBlur(Edge.Top, contentBackdrop)
                                .edgeDim(Edge.Top),
                        )
                        // The same at the bottom, from the very bottom, under the composer. Left out
                        // where nothing of it could be seen: solid panels (glass off) docked on the key
                        // row cover all of it.
                        if (GlassTuning.enabled || !keyRowDocked) {
                            Box(
                                Modifier
                                    .fillMaxWidth()
                                    .height(bottomEdgeHeight)
                                    .align(Alignment.BottomStart)
                                    .edgeBlur(Edge.Bottom, contentBackdrop)
                                    .edgeDim(Edge.Bottom),
                            )
                        }

                        // The light of a running command comes down from the top edge, over the scrim and
                        // under the top buttons.
                        RunningGlow(
                            running = current.running,
                            settings = state.workspace.settings,
                            modifier = Modifier.align(Alignment.TopCenter),
                        )
                    }
                }

                // Back to the newest output: in the send button's column, centred on it and the
                // same size, a fixed distance above the top of the panel (composer or search),
                // so a tall draft pushes it up rather than covering it. Placed from measured
                // positions, not by hand.
                // A message just sent flies out of the composer above it, to its place in the chat.
                LocalMessageFlight.current?.let { MessageFlightLayer(it, Modifier.zIndex(1.5f)) }

                Box(Modifier.zIndex(2f)) {
                    JumpDownButton(
                        visible = jumpAvailable && sendBounds != Rect.Zero && panelBounds != Rect.Zero,
                        centreX = sendBounds.center.x,
                        panelTop = panelBounds.top,
                        origin = screenOrigin,
                        onClick = viewModel::requestJumpToBottom,
                    )
                }

                // TopBar overlay — its internal menu scrim is now full-screen
                // (covers transcript + composer + key row) because TopBar
                // fills the outer Box, not just the transcript Box.
                TopBar(
                    modifier = Modifier.align(Alignment.TopCenter).zIndex(2f),
                    hasMessages = current?.blocks?.isNotEmpty() == true,
                    pinned = current?.pinned ?: false,
                    onOpenDrawer = { drawerState.open() },
                    onNewSession = viewModel::newSession,
                    onSearch = viewModel::enterSearch,
                    onRename = { current?.let { viewModel.requestRename(it.id) } },
                    onTogglePin = { current?.let { viewModel.togglePin(it.id) } },
                    onDelete = { current?.let { viewModel.requestDelete(it.id) } },
                )

                // A chat's history being read: everything dimmed under a circle until it is there.
                HistoryLoading(
                    visible = current != null && (!current.loaded || current.loadingWhole),
                    modifier = Modifier.fillMaxSize().zIndex(3f),
                )

                // Context menus (a long-pressed message) open in the screen, above everything.
                LocalContextMenu.current?.let { Box(Modifier.fillMaxSize().zIndex(2f)) { ContextMenuLayer(it) } }

                // The + panel grows out of the composer's lower left corner, over it.
                Box(Modifier.fillMaxSize().zIndex(2f)) {
                    AttachPanel(
                        open = attachOpen,
                        anchor = panelBounds,
                        origin = screenOrigin,
                        choices = listOf(
                            AttachChoice(Icons.Filled.ContentCopy, stringResource(R.string.attach_copy)) { pickFiles(Attachments.COPY) },
                            AttachChoice(Icons.Filled.InsertLink, stringResource(R.string.attach_link)) { pickFiles(Attachments.LINK) },
                            AttachChoice(Icons.Filled.TextFields, stringResource(R.string.attach_path)) { pickFiles(Attachments.PATH) },
                        ),
                        onDismiss = { attachOpen = false },
                        over = barBackdrop,
                    )
                }
            }
        }
    }
    }

    // ---- Fullscreen overlays -------------------------------------------

    if (state.editorExpanded && current != null) {
        val composerFocus = LocalComposerFocus.current
        EditorOverlay(
            draft = current.draft,
            onDraftChange = viewModel::onComposerTextChange,
            selection = state.composerSelection,
            onSelectionChange = viewModel::setComposerSelection,
            onSend = viewModel::sendFromExpandedEditor,
            onClose = {
                // Writing goes on in the composer: it takes the focus before the editor goes, so the
                // keyboard stays up instead of dropping and coming back.
                runCatching { composerFocus?.requestFocus() }
                viewModel.setEditorExpanded(false)
            },
        )
    }

    state.selectTextPayload?.let { payload ->
        SelectTextScreen(text = payload, onClose = viewModel::dismissSelectText)
    }

    // ---- Dialogs ---------------------------------------------------------

    // Back while the whole chat is read for the search asks first: stop, and search what is there?
    var askStopLoading by remember { mutableStateOf(false) }
    val loadingWhole = current?.loadingWhole == true
    BackHandler(enabled = loadingWhole && inFront) { askStopLoading = true }
    if (askStopLoading && loadingWhole) {
        iatheiya.ayana.ui.common.AyanaConfirmDialog(
            title = stringResource(R.string.history_stop_title),
            text = stringResource(R.string.history_stop_text),
            onConfirm = {
                askStopLoading = false
                viewModel.stopLoading()
            },
            onDismiss = { askStopLoading = false },
            confirmLabel = stringResource(R.string.history_stop_confirm),
        )
    }

    // A command was refused on the shared storage: Ayana offers to ask for it right then, once a
    // run. Android 11 and later grant it on their own settings page; Android 10 in a dialog.
    val askStorage = rememberLauncherForActivityResult(ActivityResultContracts.RequestPermission()) {}
    if (state.askStorage) {
        val context = LocalContext.current
        iatheiya.ayana.ui.common.AyanaConfirmDialog(
            title = stringResource(R.string.storage_ask_title),
            text = stringResource(R.string.storage_ask_text),
            onConfirm = {
                viewModel.dismissStorageAsk()
                if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.R) {
                    val own = android.content.Intent(
                        android.provider.Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                        android.net.Uri.fromParts("package", context.packageName, null),
                    )
                    runCatching { context.startActivity(own) }.onFailure {
                        runCatching {
                            context.startActivity(android.content.Intent(android.provider.Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION))
                        }
                    }
                } else {
                    askStorage.launch(android.Manifest.permission.WRITE_EXTERNAL_STORAGE)
                }
            },
            onDismiss = viewModel::dismissStorageAsk,
            confirmLabel = stringResource(R.string.storage_ask_confirm),
        )
    }

    state.renameTargetId?.let { id ->
        val target = state.workspace.sessions.firstOrNull { it.id == id }
        if (target != null) {
            RenameDialog(
                initialName = target.name,
                onDismiss = viewModel::cancelRename,
                onSave = { name -> viewModel.renameSession(id, name) },
            )
        }
    }

    state.deleteTargetId?.let { id ->
        val target = state.workspace.sessions.firstOrNull { it.id == id }
        if (target != null) {
            DeleteConfirmDialog(
                sessionName = target.name,
                onDismiss = viewModel::cancelDelete,
                onConfirm = viewModel::confirmDelete,
            )
        }
    }
}

/**
 * The single wiring for the bottom panel (InputBar + key row). Used by both
 * the active-session and the empty states — there is exactly one place that
 * binds the composer to the ViewModel here, instead of the old copy-paste
 * of the whole block.
 */
@Composable
private fun BottomBar(
    viewModel: MainViewModel,
    state: UiState,
    draft: String,
    suggestion: String?,
    composerBackdrop: LiquidBackdrop?,
    onSendBounds: (Rect) -> Unit,
    onPanelBounds: (Rect) -> Unit,
    onAttach: () -> Unit,
    caretHidden: Boolean,
    modifier: Modifier = Modifier,
) {
    // One column aligned to the bottom edge: the composer sits directly above
    // the key row. Without this modifier both children fell to the top-start
    // corner of the screen.
    val keyRowShown = state.workspace.settings.keyRowVisible && state.workspace.search == null
    val current = state.workspace.sessions.firstOrNull { it.id == state.workspace.currentSessionId }
    // With the key row shown, the panel and the keys are one glass container:
    // rounded on top, flat at the bottom, one lens over both, so they refract as one surface.
    // The search has no key row under it: it floats on its own, like the composer without keys.
    val docked = keyRowShown
    val flight = LocalMessageFlight.current
    // It spills just past the left, right and bottom screen edges, so its rim lies off screen there
    // and only the rounded top edge shows one. Only just: the further out, the less of the bend at
    // its ends is on screen.
    val container = if (docked) {
        Modifier
            .padding(top = 10.dp)
            .bleedPastEdges(DOCK_BLEED)
            .liquidGlass(composerBackdrop, DockedPanelShape, Ui.panelRadius, bottomCornerRadius = 0.dp)
            .padding(start = DOCK_BLEED, end = DOCK_BLEED, bottom = DOCK_BLEED)
    } else {
        Modifier
    }
    Column(modifier = modifier.then(container)) {
        InputBar(
            draft = draft,
            suggestion = suggestion,
            onDraftChange = viewModel::onComposerTextChange,
            onSend = {
                // Where the words stood, for the message to fly out from.
                if (draft.isNotBlank()) flight?.takeOff()
                viewModel.sendDraft()
            },
            onExpandEditor = { viewModel.setEditorExpanded(true) },
            onAddClick = { onAttach() },
            // The field shows the words as typed; the search follows once typing pauses.
            search = state.workspace.search?.let { s -> state.searchTyped?.let { s.copy(query = it) } ?: s },
            onSearchQueryChange = viewModel::updateSearchQuery,
            onSearchNext = viewModel::nextSearchMatch,
            onSearchPrevious = viewModel::previousSearchMatch,
            onExitSearch = viewModel::exitSearch,
            enterSends = state.workspace.settings.enterSends,
            selection = state.composerSelection,
            onSelectionChange = viewModel::setComposerSelection,
            composerBackdrop = composerBackdrop,
            directory = current?.directory,
            running = current?.running == true,
            docked = keyRowShown,
            caretHidden = caretHidden,
            onSendBounds = onSendBounds,
            onPanelBounds = onPanelBounds,
        )
        if (keyRowShown) {
            // The line between the composer and the keys, like the dividers in the settings cards,
            // made of strong blur rather than a cut, so nothing behind it can be read.
            Box(
                Modifier
                    .fillMaxWidth()
                    .height(DOCK_GAP)
                    .backdropGap(composerBackdrop),
            )
            val keys = remember(state.workspace.customKeys) {
                effectiveKeyRow(state.workspace.customKeys).map { it.toTerminalKey() }
            }
            KeyRow(
                keys = keys,
                stickyCtrl = state.stickyCtrl,
                stickyAlt = state.stickyAlt,
                stickyPrefix = state.stickyPrefix,
                suggestionActive = suggestion != null,
                onInsert = viewModel::insertIntoDraft,
                onSendBytes = viewModel::sendDirectText,
                onCursor = viewModel::pressCursorKey,
                onAcceptSuggestion = viewModel::acceptSuggestion,
                onToggleStickyCtrl = viewModel::toggleStickyCtrl,
                onConsumeStickyCtrl = viewModel::consumeStickyCtrl,
                onToggleStickyAlt = viewModel::toggleStickyAlt,
                onConsumeStickyAlt = viewModel::consumeStickyAlt,
                onToggleStickyPrefix = viewModel::toggleStickyPrefix,
                onConsumeStickyPrefix = viewModel::consumeStickyPrefix,
                // The navigation bar's room is part of the row, so its separators reach the edge.
                // While the keyboard is up it covers the bar, and the screen already moved up.
                bottomTail = navigationBarTail(),
                rows = state.workspace.settings.keyRows,
                cols = state.workspace.settings.keyCols,
                glass = false,
            )
        }
    }
}

/** How long after one shell's end the ends of others go unannounced. */
private const val EXIT_TOAST_QUIET_MS = 5_000L

private val DOCK_BLEED = 2.dp
private val DOCK_GAP = 3.dp

/** Widens the element by [bleed] on the left, right and bottom without moving its content area in the layout. */
private fun Modifier.bleedPastEdges(bleed: Dp): Modifier = layout { measurable, constraints ->
    val extra = bleed.roundToPx()
    val placeable = measurable.measure(
        constraints.copy(
            minWidth = constraints.minWidth + extra * 2,
            maxWidth = if (constraints.hasBoundedWidth) constraints.maxWidth + extra * 2 else constraints.maxWidth,
        ),
    )
    layout(placeable.width - extra * 2, (placeable.height - extra).coerceAtLeast(0)) {
        placeable.place(-extra, 0)
    }
}

/**
 * A drag through the chat while the keyboard is up puts the keyboard away and lets go of the
 * composer, as messengers do. Only the finger counts: a fling already under way or a scroll the
 * app makes itself leaves the keyboard where it is.
 */
@Composable
private fun Modifier.hidesKeyboardOnScroll(enabled: Boolean): Modifier {
    if (!enabled) return this
    val focusManager = LocalFocusManager.current
    val keyboard = LocalSoftwareKeyboardController.current
    val density = LocalDensity.current
    val ime = WindowInsets.ime
    // Only a finger on the list hides it: the list moving by itself (a search bringing a match
    // into view) is reported the same way as a drag, and must leave the keyboard where it is.
    val touch = remember { BooleanArray(1) }
    val connection = remember(focusManager, keyboard, density, ime) {
        object : NestedScrollConnection {
            override fun onPreScroll(available: Offset, source: NestedScrollSource): Offset {
                if (touch[0] && source == NestedScrollSource.UserInput && available.y != 0f && ime.getBottom(density) > 0) {
                    keyboard?.hide()
                    focusManager.clearFocus()
                }
                return Offset.Zero
            }
        }
    }
    return pointerInput(Unit) {
        awaitPointerEventScope {
            while (true) {
                val event = awaitPointerEvent(PointerEventPass.Initial)
                touch[0] = event.changes.any { it.pressed }
            }
        }
    }.nestedScroll(connection)
}

/** The navigation bar's height not already taken by the keyboard's inset. */
@Composable
private fun navigationBarTail(): Dp {
    val density = LocalDensity.current
    val bar = WindowInsets.navigationBars.getBottom(density)
    val keyboard = WindowInsets.ime.getBottom(density)
    return with(density) { (bar - keyboard).coerceAtLeast(0).toDp() }
}

/** Room between the jump-down button and the top of the panel below it. */
private val JUMP_GAP = 12.dp

@Composable
private fun JumpDownButton(visible: Boolean, centreX: Float, panelTop: Float, origin: Offset, onClick: () -> Unit) {
    AnimatedVisibility(
        visible = visible,
        enter = fadeIn(tween(160)) + scaleIn(tween(200), initialScale = 0.7f),
        exit = fadeOut(tween(120)) + scaleOut(tween(160), targetScale = 0.7f),
        modifier = Modifier.offset {
            val size = Ui.sendCircleSize.roundToPx()
            IntOffset(
                (centreX - origin.x - size / 2f).roundToInt(),
                (panelTop - origin.y - JUMP_GAP.toPx() - size).roundToInt(),
            )
        },
    ) {
        val source = remember { MutableInteractionSource() }
        Box(
            Modifier
                .size(Ui.sendCircleSize)
                .clip(CircleShape)
                .liquidGlass(LocalLiquidBackdrop.current, CircleShape, Ui.sendCircleSize / 2)
                .background(pressWash(source))
                .clickable(interactionSource = source, indication = null, onClick = onClick),
            contentAlignment = Alignment.Center,
        ) {
            Icon(
                Icons.Default.KeyboardArrowDown,
                contentDescription = stringResource(R.string.cd_scroll_down),
                tint = MaterialTheme.colorScheme.onSurface,
            )
        }
    }
}

