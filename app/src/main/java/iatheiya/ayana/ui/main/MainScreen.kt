package iatheiya.ayana.ui.main

import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.animation.core.tween
import androidx.compose.animation.core.Animatable
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.ui.zIndex
import iatheiya.ayana.session.Attachments
import iatheiya.ayana.ui.common.AyanaDrawer
import iatheiya.ayana.ui.common.rememberAyanaDrawerState
import iatheiya.ayana.util.toast
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.positionInRoot
import android.graphics.Typeface
import kotlinx.coroutines.delay
import iatheiya.ayana.ui.common.SCREEN_SWAP_MS
import iatheiya.ayana.ui.common.LocalScreenInFront
import androidx.compose.ui.text.font.FontFamily
import iatheiya.ayana.data.FONT_CUSTOM
import iatheiya.ayana.ui.theme.withFamily
import iatheiya.ayana.data.FONT_MONO
import iatheiya.ayana.data.FONT_SERIF
import iatheiya.ayana.ui.liquid.GlassTuning
import iatheiya.ayana.ui.theme.AccentColor
import iatheiya.ayana.ui.theme.LocalTranscriptFont
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.isImeVisible
import androidx.compose.ui.platform.LocalSoftwareKeyboardController
import androidx.compose.foundation.layout.asPaddingValues
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.imePadding
import androidx.compose.foundation.layout.navigationBars
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBars
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ContentCopy
import androidx.compose.material.icons.filled.InsertLink
import androidx.compose.material.icons.filled.TextFields
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.LocalRippleConfiguration
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.RippleConfiguration
import androidx.compose.material3.Scaffold
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.key
import androidx.compose.runtime.remember
import androidx.compose.runtime.derivedStateOf
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.runtime.snapshotFlow
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.layout.layout
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.platform.LocalFocusManager
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import iatheiya.ayana.R
import iatheiya.ayana.ui.MainViewModel
import iatheiya.ayana.session.WorkspaceEvent
import iatheiya.ayana.ui.UiState
import iatheiya.ayana.ui.common.ContextMenuLayer
import iatheiya.ayana.ui.common.ContextMenuState
import iatheiya.ayana.ui.common.LocalContextMenu
import iatheiya.ayana.ui.common.LocalImmersive
import iatheiya.ayana.ui.liquid.LiquidBackdrop
import iatheiya.ayana.ui.liquid.LocalLiquidBackdrop
import iatheiya.ayana.ui.liquid.backdropLight
import iatheiya.ayana.ui.liquid.liquidBackdrop
import iatheiya.ayana.ui.liquid.Edge
import iatheiya.ayana.ui.liquid.edgeBlur
import iatheiya.ayana.ui.liquid.edgeDim
import iatheiya.ayana.ui.liquid.rememberLiquidBackdrop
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

@Composable
internal fun MainScreenContent(viewModel: MainViewModel, state: UiState) {
    val composerBackdrop = rememberLiquidBackdrop(kept = GlassTuning.enabled)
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
internal fun MainScreenBody(viewModel: MainViewModel, state: UiState, composerBackdrop: LiquidBackdrop) {
    val context = LocalContext.current
    val composerFocus = LocalComposerFocus.current
    val keyboard = LocalSoftwareKeyboardController.current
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
    val contentBackdrop = rememberLiquidBackdrop(kept = true)
    // The transcript is scrolled up from its end: the composer offers a jump back down.
    var jumpAvailable by remember { mutableStateOf(false) }
    // Where the send circle is, and where this screen's box is, both in window coordinates.
    // They change on every frame the keyboard slides by, so they are read only while laying out.
    val sendBounds = remember { mutableStateOf(Rect.Zero) }
    val panelBounds = remember { mutableStateOf(Rect.Zero) }
    val screenOrigin = remember { mutableStateOf(Offset.Zero) }
    val panelKnown by remember { derivedStateOf { sendBounds.value != Rect.Zero && panelBounds.value != Rect.Zero } }
    val cursorSpot = remember { CursorSpot() }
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
                is WorkspaceEvent.Copied -> {
                    runCatching { context.copyToClipboard(event.text) }
                    return@collect
                }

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

    // One beat for every running command shown (the glow, the drawer's dots), while any is shown:
    // it runs on every frame, so with nothing to beat for it does not run at all.
    val anyRunning = state.workspace.sessions.any { it.running }
    val drawerOut by remember(drawerState) { derivedStateOf { drawerState.isVisible } }
    val beatShown = anyRunning && (drawerOut || (state.workspace.settings.glowEnabled && current?.atWork == true))
    val beat = if (beatShown) rememberCommandPulse(state.workspace.settings.glowPeriodMs) else null
    CompositionLocalProvider(LocalCommandPulse provides beat) {
    AyanaDrawer(
        state = drawerState,
        // Drawer swipes must not fight with fullscreen overlays.
        enabled = !state.editorExpanded && state.selectTextPayload == null,
        drawerContent = {
            SessionsDrawerContent(
                isOut = { drawerState.isVisible },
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
            // The soft edges at the top and the bottom, past each system bar.
            val topScrimHeight = statusBarTop + Ui.topEdgeFadeExtent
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
                    .onGloballyPositioned { screenOrigin.value = it.positionInRoot() },
            ) {
                // The bottom bar is measured first, so the transcript's room under it is known in
                // the same layout that changes it: a send that shrinks the composer moves the
                // newest message down with it at once, not a frame later.
                BottomBar(
                    viewModel = viewModel,
                    state = state,
                    composerBackdrop = composerBackdrop,
                    onSendBounds = { sendBounds.value = it },
                    onPanelBounds = { panelBounds.value = it },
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
                        // Another chat (chosen, or brought back) comes in softly; the first is just there.
                        val shown = remember { booleanArrayOf(false) }
                        val coming = remember(current.id) { Animatable(if (shown[0]) 0f else 1f) }
                        LaunchedEffect(coming) {
                            shown[0] = true
                            coming.animateTo(1f, tween(CHAT_IN_MS))
                        }
                        val soft = Modifier.graphicsLayer { alpha = coming.value }
                        if (fullScreen != null) key(current.id) {
                            FullScreenView(
                                program = fullScreen,
                                fontSizeSp = state.workspace.settings.programFontSizeSp,
                                pinchZoomEnabled = state.workspace.settings.pinchZoomEnabled,
                                onFontSizeChange = viewModel::setProgramFontSize,
                                contentTopPadding = statusBarTop + Ui.topBarContentTop,
                                // The composer brings a gap of its own above it.
                                contentBottomPadding = (bottomBarHeight - COMPOSER_GAP + Ui.spaceXs).coerceAtLeast(0.dp),
                                onAreaResized = viewModel::onTranscriptAreaResized,
                                onTap = viewModel::tapProgram,
                                onRightButton = viewModel::rightButton,
                                onScroll = viewModel::scrollProgram,
                                modifier = Modifier.fillMaxSize().then(soft),
                            )
                        } else CompositionLocalProvider(LocalCursorSpot provides cursorSpot) { key(current.id) {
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
                                    .then(soft)
                                    .hidesKeyboardOnScroll(state.workspace.settings.scrollHidesKeyboard),
                            )
                        } }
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
                    }
                    // What moves on every frame while the chat stands still (the name shimmering on
                    // an empty chat, the cursor blinking) lies over the backdrop, not in it: inside,
                    // each of its frames had every glass on the screen drawn and blurred again.
                    if (current.loaded && current.blocks.isEmpty() && current.fullScreen == null) {
                        key(current.id) {
                            EmptyGreeting(
                                animated = state.workspace.settings.greetingAnimated || current.id == state.workspace.settings.introSessionId,
                                modifier = Modifier.align(Alignment.Center).backdropLight(composerBackdrop),
                            )
                        }
                    }
                    CursorLight(
                        spot = cursorSpot,
                        origin = { screenOrigin.value },
                        top = topScrimHeight,
                        bottom = { maxOf(barHeightPx.intValue, with(density) { bottomEdgeHeight.roundToPx() }) },
                    )
                    // The light of a running command comes down from the top edge, over the scrim and
                    // under the top buttons. Not recorded with the chat: only the glass it lies
                    // under draws it (see backdropLight).
                    RunningGlow(
                        running = current.atWork,
                        settings = state.workspace.settings,
                        backdrop = composerBackdrop,
                        modifier = Modifier.align(Alignment.TopCenter),
                    )
                }

                // Back to the newest output: in the send button's column, centred on it and the
                // same size, a fixed distance above the top of the panel (composer or search),
                // so a tall draft pushes it up rather than covering it. Placed from measured
                // positions, not by hand.
                // A message just sent flies out of the composer above it, to its place in the chat.
                LocalMessageFlight.current?.let { MessageFlightLayer(it, Modifier.zIndex(1.5f)) }

                Box(Modifier.zIndex(2f)) {
                    JumpDownButton(
                        visible = jumpAvailable && panelKnown,
                        centreX = { sendBounds.value.center.x },
                        panelTop = { panelBounds.value.top },
                        origin = { screenOrigin.value },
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
                    // The chat's search has nothing to look through under a program: its own opens
                    // instead, with the keyboard for the words, when it is known how.
                    canSearch = current?.fullScreen.let { it == null || it.search != null },
                    onSearch = {
                        if (current?.fullScreen == null) {
                            viewModel.enterSearch()
                        } else {
                            viewModel.searchInProgram()
                            runCatching { composerFocus?.requestFocus() }
                            keyboard?.show()
                        }
                    },
                    onRename = { current?.let { viewModel.requestRename(it.id) } },
                    onTogglePin = { current?.let { viewModel.togglePin(it.id) } },
                    onDelete = { current?.let { viewModel.requestDelete(it.id) } },
                )

                // A chat's history being read: everything dimmed under a circle until it is there.
                HistoryLoading(
                    visible = current != null && (!current.loaded || current.searchingBack),
                    modifier = Modifier.fillMaxSize().zIndex(3f),
                )

                // Context menus (a long-pressed message) open in the screen, above everything.
                LocalContextMenu.current?.let { Box(Modifier.fillMaxSize().zIndex(2f)) { ContextMenuLayer(it) } }

                // The + panel grows out of the composer's lower left corner, over it.
                Box(Modifier.fillMaxSize().zIndex(2f)) {
                    AttachPanel(
                        open = attachOpen,
                        anchor = { panelBounds.value },
                        origin = { screenOrigin.value },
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

    if (state.editorExpanded && current != null) ExpandedEditor(viewModel)

    state.selectTextPayload?.let { payload ->
        SelectTextScreen(text = payload, onClose = viewModel::dismissSelectText)
    }

    // ---- Dialogs ---------------------------------------------------------

    // Back while the search reads back through the history asks first: stop there?
    var askStopLoading by remember { mutableStateOf(false) }
    val searchingBack = current?.searchingBack == true
    BackHandler(enabled = searchingBack && inFront) { askStopLoading = true }
    if (askStopLoading && searchingBack) {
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


/** How long another chat takes to come in. */
private const val CHAT_IN_MS = 220

/** The editor opened over the screen: it reads the words itself, so typing in it is its own affair. */
@OptIn(androidx.compose.foundation.layout.ExperimentalLayoutApi::class)
@Composable
private fun ExpandedEditor(viewModel: MainViewModel) {
    val composer by viewModel.composer.collectAsState()
    val selection by viewModel.composerSelection.collectAsState()
    val composerFocus = LocalComposerFocus.current
    val close = {
        // Writing goes on in the composer: it takes the focus before the editor goes, so the
        // keyboard stays up instead of dropping and coming back.
        runCatching { composerFocus?.requestFocus() }
        viewModel.setEditorExpanded(false)
    }
    // Back, as a gesture too: first the keyboard goes away, as in any text editor, and the next
    // back closes the editor (nothing under it took it, so it closed the app).
    val keyboard = LocalSoftwareKeyboardController.current
    val keyboardUp = WindowInsets.isImeVisible
    BackHandler {
        if (keyboardUp && keyboard != null) keyboard.hide() else close()
    }
    EditorOverlay(
        draft = composer.draft,
        onDraftChange = viewModel::onComposerTextChange,
        selection = selection,
        onSelectionChange = viewModel::setComposerSelection,
        onSend = viewModel::sendFromExpandedEditor,
        onClose = close,
    )
}
