package iatheiya.ayana.ui

import iatheiya.ayana.screen.MouseButton
import iatheiya.ayana.screen.PointerMove
import iatheiya.ayana.session.SearchHit
import iatheiya.ayana.ui.main.WallpaperCache
import iatheiya.ayana.ui.main.shrinkWallpaper
import iatheiya.ayana.util.toast
import android.app.Application
import android.content.Context
import android.net.Uri
import androidx.compose.ui.graphics.asImageBitmap
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.compose.ui.text.TextRange
import iatheiya.ayana.R
import iatheiya.ayana.core.terminal.TerminalEngine
import iatheiya.ayana.data.AyanaStorage
import iatheiya.ayana.data.AyanaSettings
import iatheiya.ayana.data.CustomKey
import iatheiya.ayana.data.FONT_CUSTOM
import iatheiya.ayana.data.INTRO_UNSET
import iatheiya.ayana.engine.AyanaContainerRuntime
import iatheiya.ayana.engine.AyanaShellEngine
import iatheiya.ayana.session.Attachments
import iatheiya.ayana.session.CommandRecall
import iatheiya.ayana.session.ComposerText
import iatheiya.ayana.session.EngineFactory
import iatheiya.ayana.session.Workspace
import iatheiya.ayana.session.WorkspaceEvent
import iatheiya.ayana.util.isCtrlCombinable
import iatheiya.ayana.util.toControlChar
import iatheiya.ayana.session.WorkspaceState
import iatheiya.ayana.ui.main.CursorKey
import iatheiya.ayana.ui.main.FORM_FEED
import iatheiya.ayana.util.AyanaLog
import iatheiya.ayana.util.notificationsAllowed
import iatheiya.ayana.util.dropOldestSharedFlow
import iatheiya.ayana.util.shellQuote
import java.io.File
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/** How long typing in search must pause before the search runs. */
private const val SEARCH_SETTLE_MS = 300L

/**
 * Everything the main screen renders: the workspace projection plus the
 * presentation-only flags that never leave the view model.
 */
data class UiState(
    val workspace: WorkspaceState = WorkspaceState(),
    val editorExpanded: Boolean = false,
    val stickyCtrl: Boolean = false,
    val stickyAlt: Boolean = false,
    /** Payload latched by a sticky key, to prefix the next key; null when none is armed. */
    val stickyPrefix: String? = null,
    /** True when the armed [stickyPrefix] came from a locked key, so it survives each key until pressed again. */
    val stickyLock: Boolean = false,
    val showSettings: Boolean = false,
    val showFavorites: Boolean = false,
    val showKeys: Boolean = false,
    val showGlassTuning: Boolean = false,
    val renameTargetId: Long? = null,
    val deleteTargetId: Long? = null,
    val selectTextPayload: String? = null,
    /** A command was refused on the shared storage, and Ayana may ask for access to it. */
    val askStorage: Boolean = false,
    /** The search words as typed, ahead of the search itself, which waits until typing pauses; null when they are the same. */
    val searchTyped: String? = null,
)

/**
 * Android face of [Workspace]. Forwards user intents to the core, owns the
 * presentation-only flags (dialogs, overlays, sticky modifier) and mirrors
 * the workspace into [state] for Compose.
 */
class MainViewModel(application: Application) : AndroidViewModel(application) {

    private val storage = AyanaStorage(application.filesDir)
    private val containerRuntime = AyanaContainerRuntime(application)

    private val workspace = Workspace(
        storage = storage,
        scope = viewModelScope,
        engines = EngineFactory { shellPath -> AyanaShellEngine(containerRuntime, shellPath) },
        defaultSessionName = { number -> application.getString(R.string.default_session_name, number) },
        virtualHome = CONTAINER_HOME,
        sessionEngines = { id, shellPath, initialDir, goOn ->
            AyanaShellEngine(containerRuntime, shellPath, initialDir, tab = id, goOn = goOn)
        },
        snapshots = containerRuntime,
    )

    private val _state = MutableStateFlow(UiState())

    /**
     * The composer's text and the suggestion for it, and its selection: apart from [state], so a
     * typed letter or a moved caret changes only what the composer looks at.
     */
    val composer: StateFlow<ComposerText> get() = workspace.composer
    private val _selection = MutableStateFlow<TextRange?>(null)

    /** Selection in the composer; null means a caret at the end of the draft. */
    val composerSelection: StateFlow<TextRange?> = _selection.asStateFlow()
    val state: StateFlow<UiState> = _state


    // Declared before init: the workspace collector below may run at once (Main.immediate).
    private val signal = LongCommandSignal(application)

    /** Storage access was offered in this run already: refused once, it is not asked again. */
    private var storageOffered = false

    /** When each running session's command started, on the monotonic clock. */
    private val runStarted = HashMap<Long, Long>()

    /** Ayana is on screen; a long command's end then only vibrates, without a notification. */
    private var inForeground = true

    /** The keep-alive service is up, or is about to be started. */
    private var keepAliveOn = false
    private var keepAliveJob: kotlinx.coroutines.Job? = null

    val events: Flow<WorkspaceEvent> = workspace.events

    /** One-shot requests to scroll the transcript to a block (search jumps). */
    private val _scrollRequests = dropOldestSharedFlow<SearchHit>(extraBufferCapacity = 8)
    val scrollRequests: SharedFlow<SearchHit> = _scrollRequests.asSharedFlow()

    /** One-shot requests to scroll the transcript by a page: -1 up, 1 down (the page keys at an idle prompt). */
    private val _pageScroll = dropOldestSharedFlow<Int>(extraBufferCapacity = 4)
    val pageScroll: SharedFlow<Int> = _pageScroll.asSharedFlow()

    /** One-shot requests to force the transcript to its very bottom. */
    private val _jumpToBottom = dropOldestSharedFlow<Unit>(extraBufferCapacity = 4)
    val jumpToBottom: SharedFlow<Unit> = _jumpToBottom.asSharedFlow()

    init {
        rememberIntroSession()
        // The wallpaper is decoded now, while the first screen is still being built, so it is
        // there when that screen first draws.
        viewModelScope.launch {
            WallpaperCache.prefetch(storage.wallpaperFile(), workspace.state.value.settings.wallpaperVersion)
        }
        viewModelScope.launch {
            workspace.state.collect { projection ->
                _state.update { it.copy(workspace = projection) }
                watchLongCommands(projection)
            }
        }
        // A match the search found by reading further back is shown as a step to it is.
        viewModelScope.launch {
            workspace.searchArrivals.collect { _scrollRequests.tryEmit(it) }
        }
    }

    // ------------------------------------------------------------ long commands

    fun setInForeground(value: Boolean) {
        inForeground = value
        if (!value) workspace.leftScreen()
    }

    /** Notes when commands start and, when one that ran long enough ends, gives the signal. */
    private fun watchLongCommands(projection: WorkspaceState) {
        val now = android.os.SystemClock.elapsedRealtime()
        val settings = projection.settings
        for (session in projection.sessions) {
            val started = runStarted[session.id]
            if (session.running && started == null) {
                runStarted[session.id] = now
            } else if (!session.running && started != null) {
                runStarted.remove(session.id)
                if (refusedOnStorage(session)) offerStorageAccess()
                val seconds = (now - started) / 1000
                val long = seconds >= settings.longCommandSec
                AyanaLog.log(
                    "signal",
                    "command ended after ${seconds}s" + if (long) ", long" + (if (settings.signalLongCommands) ", signalled" else ", signal off") + (if (inForeground) ", app open" else ", app in background") else "",
                )
                if (settings.signalLongCommands && long) {
                    signal.fire(session.name, seconds, inForeground)
                }
            }
        }
        val alive = projection.sessions.mapTo(HashSet()) { it.id }
        runStarted.keys.retainAll(alive)
        keepAliveWhileRunning(runStarted.isNotEmpty())
    }

    /**
     * True when the answer of the command that just ended says the shared storage refused it: a
     * "Permission denied" (or "Operation not permitted") on a line, or for a command, that names it.
     */
    private fun refusedOnStorage(session: iatheiya.ayana.session.SessionView): Boolean {
        val blocks = session.blocks
        val output = blocks.lastOrNull()?.block as? iatheiya.ayana.core.model.OutputBlock ?: return false
        val command = (blocks.getOrNull(blocks.size - 2)?.block as? iatheiya.ayana.core.model.CommandBlock)?.text.orEmpty()
        val commandNamesStorage = STORAGE_PATHS.any { it in command }
        return output.text.takeLast(STORAGE_SCAN_CHARS).lineSequence().any { line ->
            REFUSALS.any { it in line } && (commandNamesStorage || STORAGE_PATHS.any { it in line })
        }
    }

    /** Asks once per run, and only while access is missing. */
    private fun offerStorageAccess() {
        if (storageOffered || hasStorageAccess()) return
        storageOffered = true
        AyanaLog.log("access", "a command was refused on the shared storage")
        _state.update { it.copy(askStorage = true) }
    }

    fun dismissStorageAsk() = _state.update { it.copy(askStorage = false) }

    fun hasStorageAccess(): Boolean {
        val app = getApplication<Application>()
        return if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.R) {
            android.os.Environment.isExternalStorageManager()
        } else {
            androidx.core.content.ContextCompat.checkSelfPermission(app, android.Manifest.permission.WRITE_EXTERNAL_STORAGE) ==
                android.content.pm.PackageManager.PERMISSION_GRANTED
        }
    }

    /**
     * Holds the process alive while any command runs. It starts only after a moment, so a quick
     * command never flashes the notification, and stops as soon as nothing runs.
     */
    private fun keepAliveWhileRunning(running: Boolean) {
        val app = getApplication<Application>()
        if (running) {
            if (keepAliveOn || keepAliveJob?.isActive == true) return
            keepAliveJob = viewModelScope.launch {
                kotlinx.coroutines.delay(KEEPALIVE_DELAY_MS)
                if (runStarted.isNotEmpty()) {
                    iatheiya.ayana.CommandKeepAliveService.start(app)
                    keepAliveOn = true
                }
            }
        } else {
            keepAliveJob?.cancel()
            keepAliveJob = null
            if (keepAliveOn) {
                iatheiya.ayana.CommandKeepAliveService.stop(app)
                keepAliveOn = false
            }
        }
    }

    /**
     * Once, at the very first start: the session Ayana opens with is the one whose greeting
     * shimmers. A start with sessions already used (an update) has no such session.
     */
    private fun rememberIntroSession() {
        val ws = workspace.state.value
        if (ws.settings.introSessionId != INTRO_UNSET) return
        val first = ws.sessions.singleOrNull()?.takeIf { it.blocks.isEmpty() }
        workspace.updateSettings { it.copy(introSessionId = first?.id ?: 0L) }
    }

    fun setGreetingAnimated(value: Boolean) = workspace.updateSettings { it.copy(greetingAnimated = value) }

    // ----------------------------------------------------------------- sessions

    fun newSession() {
        currentRecall()?.reset()
        keepCaret()
        workspace.newSession()
        _selection.value = null
    }

    fun selectSession(id: Long) {
        currentRecall()?.reset()
        keepCaret()
        workspace.selectSession(id)
        // Back where it was in this chat's draft (kept inside it, should the draft be shorter now).
        _selection.value = caretBySession[id]
    }

    /** Where the caret was in each chat's draft, so coming back to a chat finds it there. */
    private val caretBySession = HashMap<Long, TextRange>()

    private fun keepCaret() {
        val id = _state.value.workspace.currentSessionId ?: return
        val selection = _selection.value
        if (selection == null) caretBySession.remove(id) else caretBySession[id] = selection
    }

    fun requestRename(id: Long) = _state.update { it.copy(renameTargetId = id) }

    fun cancelRename() = _state.update { it.copy(renameTargetId = null) }

    fun renameSession(id: Long, name: String) {
        workspace.renameSession(id, name)
        _state.update { it.copy(renameTargetId = null) }
    }

    fun togglePin(id: Long) = workspace.togglePin(id)

    /** Deleting a session with a running command asks first. */
    fun requestDelete(id: Long) {
        val running = _state.value.workspace.sessions.any { it.id == id && it.running }
        if (running) {
            _state.update { it.copy(deleteTargetId = id) }
        } else {
            deleteSessionUndoably(id)
        }
    }

    fun confirmDelete() {
        val id = _state.value.deleteTargetId ?: return
        _state.update { it.copy(deleteTargetId = null) }
        deleteSessionUndoably(id)
    }

    /** The session leaves the list at once; it is deleted for good once its undo has run out. */
    private fun deleteSessionUndoably(id: Long) {
        workspace.putAwaySession(id)
        offerUndo(
            UndoOffer.Kind.Chat,
            commit = { workspace.deleteSession(id) },
            revert = { workspace.bringBackSession(id) },
        )
    }

    // -------------------------------------------------------------------- undo

    private val _undo = MutableStateFlow<UndoOffer?>(null)
    /** The deletion that can still be taken back, shown at the bottom with its time running out. */
    val undo: StateFlow<UndoOffer?> = _undo.asStateFlow()
    private var undoJob: Job? = null
    private var undoSerial = 0L

    private fun offerUndo(kind: UndoOffer.Kind, commit: () -> Unit, revert: () -> Unit) {
        // A deletion still waiting is made now: only the newest can be taken back.
        closeUndo()
        val offer = UndoOffer(++undoSerial, kind, UNDO_MS, android.os.SystemClock.uptimeMillis(), commit, revert)
        _undo.value = offer
        undoJob = viewModelScope.launch {
            delay(UNDO_MS)
            if (_undo.value === offer) closeUndo()
        }
    }

    /** Takes the deletion back. */
    fun undo() {
        val offer = _undo.value ?: return
        undoJob?.cancel()
        _undo.value = null
        offer.revert()
    }

    /**
     * Lets the deletion be made now, and the offer go. Made off the main thread: ending a session's
     * shell can take a moment, and the bar would stand still, its ring empty, while it did.
     */
    fun closeUndo() {
        val offer = _undo.value ?: return
        undoJob?.cancel()
        _undo.value = null
        viewModelScope.launch(Dispatchers.Default) { offer.commit() }
    }

    fun cancelDelete() = _state.update { it.copy(deleteTargetId = null) }

    // ------------------------------------------------------------------- input

    fun updateDraft(text: String) {
        currentRecall()?.reset()
        workspace.updateDraft(text)
    }

    fun sendDraft() {
        currentRecall()?.sent()
        if (workspace.sendDraft()) jumpIfEnabled()
    }

    fun setEditorExpanded(expanded: Boolean) = _state.update { it.copy(editorExpanded = expanded) }

    fun sendFromExpandedEditor() {
        sendDraft()
        _state.update { it.copy(editorExpanded = false) }
    }

    /** Runs a favourite or key payload straight to the shell. */
    fun executeDirectly(command: String) {
        if (workspace.executeDirectly(command)) jumpIfEnabled()
    }

    /** The jump-down button: animate the transcript to its very end. */
    fun requestJumpToBottom() {
        _jumpToBottom.tryEmit(Unit)
    }

    private fun jumpIfEnabled() {
        if (workspace.state.value.settings.autoScrollOnSend) _jumpToBottom.tryEmit(Unit)
    }

    /** A favourite into the composer, set apart from what is written there. */
    fun insertFavorite(text: String) {
        workspace.insertApart(text)
        _selection.value = null
    }

    fun insertIntoDraft(text: String) {
        workspace.insertIntoDraft(text)
        _selection.value = null
    }

    fun acceptSuggestion() {
        workspace.acceptSuggestion()
        _selection.value = null
    }

    /**
     * Raw bytes to the shell. The shell, and a program that asks a question, read a plain line,
     * without a line editor: an escape sequence (Esc, Alt, the arrow and function keys) or a control
     * key it does not handle would wait unseen in that line and be glued to the front of the next
     * command. Those are not sent then; Tab takes the suggestion and Ctrl+L clears the screen. A
     * program that reads every key gets them all.
     */
    fun sendDirectText(payload: String) {
        when {
            workspace.takesKeys() -> workspace.sendRaw(payload)
            payload == FORM_FEED -> workspace.clearScreen()
            payload == TAB -> acceptSuggestion()
            payload.any { it.code < 0x20 && it !in LINE_CONTROLS || it.code == 0x1b } ->
                AyanaLog.log("keys", "a key with no meaning at the prompt was not sent")
            else -> workspace.sendRaw(payload)
        }
    }

    fun tapProgram(button: MouseButton, row: Int, col: Int) = workspace.tapProgram(button, row, col)

    /** False when the program has no use for the button. */
    fun holdProgram(move: PointerMove, button: MouseButton, row: Int, col: Int): Boolean = workspace.holdProgram(move, button, row, col)

    fun scrollProgram(row: Int, col: Int, lines: Int) = workspace.scrollProgram(row, col, lines)

    /**
     * The cursor keys. They walk what was sent before (up and down) and move the caret in the
     * composer (left and right), or go to a program that wants them (Workspace.arrowsAreComposers).
     * The pages of a program that reads every key are always its own.
     */
    fun pressCursorKey(key: CursorKey) {
        val state = _state.value.workspace
        if (state.currentSessionId == null) return
        val page = key == CursorKey.PAGE_UP || key == CursorKey.PAGE_DOWN
        if (if (page) workspace.takesKeys() else !workspace.arrowsAreComposers()) {
            sendDirectText(key.sequence)
            return
        }
        val draftLength = workspace.composer.value.draft.length
        when (key) {
            CursorKey.UP -> recallCommand(older = true)
            CursorKey.DOWN -> recallCommand(older = false)
            CursorKey.LEFT -> moveCaret(-1)
            CursorKey.RIGHT -> moveCaret(1)
            CursorKey.HOME -> _selection.value = TextRange(0)
            CursorKey.END -> _selection.value = TextRange(draftLength)
            CursorKey.PAGE_UP -> _pageScroll.tryEmit(-1)
            CursorKey.PAGE_DOWN -> _pageScroll.tryEmit(1)
        }
    }

    fun setComposerSelection(selection: TextRange) {
        _selection.value = selection
    }

    /** Each session walks its own drafts (and the shared history) with its own recall. */
    private val recalls = HashMap<Long, CommandRecall>()

    private fun currentRecall(): CommandRecall? {
        val id = _state.value.workspace.currentSessionId ?: return null
        return recalls.getOrPut(id) { CommandRecall() }
    }

    /** Up and Down at an idle prompt; see [CommandRecall] for what they walk through. */
    private fun recallCommand(older: Boolean) {
        val state = _state.value.workspace
        val session = state.sessions.firstOrNull { it.id == state.currentSessionId } ?: return
        val recall = currentRecall() ?: return
        recall.setsAside = state.settings.downSetsDraftAside
        val draft = workspace.composer.value.draft
        val history = workspace.commandHistory()
        val text = (if (older) recall.up(history, draft) else recall.down(history, draft)) ?: return
        workspace.updateDraft(text)
        _selection.value = null
    }

    private fun moveCaret(delta: Int) {
        val draft = workspace.composer.value.draft
        val caret = _selection.value?.end ?: draft.length
        _selection.value = TextRange((caret + delta).coerceIn(0, draft.length))
    }

    /** The search of the full-screen program itself, in place of the chat's. */
    fun searchInProgram() = workspace.searchInProgram()

    fun onTranscriptAreaResized(rows: Int, cols: Int) = workspace.onAreaResized(rows, cols)

    fun toggleStickyCtrl() = _state.update { it.copy(stickyCtrl = !it.stickyCtrl) }

    fun consumeStickyCtrl() = _state.update { it.copy(stickyCtrl = false) }

    fun toggleStickyAlt() = _state.update { it.copy(stickyAlt = !it.stickyAlt) }

    fun consumeStickyAlt() = _state.update { it.copy(stickyAlt = false) }

    /**
     * A sticky key latched [payload] as the prefix for the next key; pressing it again clears it.
     * A [lock] key stays armed for every following key (until pressed again); a plain sticky key
     * is cleared once the next key has consumed it.
     */
    fun toggleStickyPrefix(payload: String, lock: Boolean) =
        _state.update {
            if (it.stickyPrefix == payload) {
                it.copy(stickyPrefix = null, stickyLock = false)
            } else {
                it.copy(stickyPrefix = payload, stickyLock = lock)
            }
        }

    /** Clears the armed prefix after a key used it — unless it was locked, which stays armed. */
    fun consumeStickyPrefix() =
        _state.update { if (it.stickyLock) it else it.copy(stickyPrefix = null) }

    /**
     * The composer's text changed. With a modifier armed, a single new character is taken as a
     * combination and sent to the terminal instead of entering the draft: Ctrl folds a letter to
     * its control char, Alt prefixes ESC, and a sticky key leads with its payload. Otherwise the
     * change is an ordinary draft edit.
     */
    fun onComposerTextChange(new: String) {
        val st = _state.value
        val old = currentDraft()
        val prefix = st.stickyPrefix
        if ((st.stickyCtrl || st.stickyAlt || prefix != null) && new.length == old.length + 1) {
            val at = old.commonPrefixWith(new).length
            val ch = new[at]
            val combinable = ch.isCtrlCombinable()
            val ctrlApplies = st.stickyCtrl && combinable
            // Intercept when a modifier actually bites: Ctrl on a letter, any Alt, or a sticky prefix.
            if (ctrlApplies || st.stickyAlt || prefix != null) {
                val base = if (ctrlApplies) ch.toControlChar().toString() else ch.toString()
                val withAlt = if (st.stickyAlt) "\u001B" + base else base
                sendDirectText(if (prefix != null) prefix + withAlt else withAlt)
                if (ctrlApplies) consumeStickyCtrl()
                if (st.stickyAlt) consumeStickyAlt()
                if (prefix != null) consumeStickyPrefix()
                return
            }
        }
        updateDraft(new)
    }

    private fun currentDraft(): String {
        return workspace.composer.value.draft
    }

    // ------------------------------------------------------------ attachments

    /**
     * Copies a picked file into the app's attachment folder, then puts the command or the path
     * that uses it into the composer, or runs the command when the setting says so.
     */
    /** Copies the picked files into Ayana's own storage, then puts one line for all of them in the composer. */
    fun importAttachments(uris: List<Uri>, action: String, context: Context) {
        viewModelScope.launch(Dispatchers.Default) {
            val imported = uris.mapNotNull { uri ->
                try {
                    importOne(uri, context)
                } catch (e: Exception) {
                    AyanaLog.error("attach", "could not copy a picked file", e)
                    null
                }
            }
            if (imported.isEmpty()) return@launch
            AyanaLog.log("attach", "copied ${imported.size} file(s) for \"$action\"")
            val line = Attachments.combined(action, imported)
            withContext(Dispatchers.Main) {
                if (action == Attachments.PATH) workspace.insertApart(line) else workspace.placeCommand(line)
                _selection.value = null
            }
        }
    }

    /** One picked file copied in: its new absolute path and the safe name it was given. */
    private fun importOne(uri: Uri, context: Context): Pair<String, String> {
        val resolver = context.contentResolver
        val name = runCatching {
            resolver.query(uri, arrayOf(android.provider.OpenableColumns.DISPLAY_NAME), null, null, null)?.use { cursor ->
                val idx = cursor.getColumnIndex(android.provider.OpenableColumns.DISPLAY_NAME)
                if (cursor.moveToFirst() && idx >= 0) cursor.getString(idx) else null
            }
        }.getOrNull() ?: "file"
        val safeName = Attachments.safeName(name)
        val dir = containerRuntime.attachmentsDir()
        val fileName = "${System.nanoTime()}_$safeName"
        val target = File(dir, fileName)
        resolver.openInputStream(uri)?.use { input ->
            target.outputStream().use { output -> input.copyTo(output) }
        } ?: throw IllegalStateException("cannot open $uri")
        return "$CONTAINER_ATTACHMENTS_DIR/$fileName" to safeName
    }


    // ------------------------------------------------------------------ favourites

    fun addFavorite(text: String) = workspace.addFavorite(text)

    fun updateFavorite(id: Long, text: String) = workspace.updateFavorite(id, text)

    fun deleteFavorite(id: Long) {
        val all = workspace.state.value.favorites
        val at = all.indexOfFirst { it.id == id }
        if (at < 0) return
        val favorite = all[at]
        workspace.deleteFavorite(id)
        offerUndo(UndoOffer.Kind.Favorite, commit = {}, revert = { workspace.restoreFavorite(favorite, at) })
    }

    fun togglePinFavorite(id: Long) = workspace.togglePinFavorite(id)

    fun setShowFavorites(visible: Boolean) = _state.update { it.copy(showFavorites = visible) }

    fun setShowKeys(visible: Boolean) = _state.update { it.copy(showKeys = visible) }

    /** Replaces the whole key row (used by the settings editor). */
    fun setCustomKeys(keys: List<CustomKey>) = workspace.setCustomKeys(keys)


    // ---------------------------------------------------------------- search

    fun enterSearch() {
        settleSearch()
        workspace.enterSearch()
    }

    fun exitSearch() {
        settleSearch()
        workspace.exitSearch()
    }

    /** Reads the stretch of the chat above what it shows. */
    fun loadEarlier() = workspace.loadEarlier()

    /** Stops reading the chat's history; the search covers what was read. */
    fun stopLoading() = workspace.stopLoading()

    /** The search waiting for typing to pause. */
    private var searchJob: Job? = null

    /**
     * The words show in the field at once; the search, its highlights and the jump to the first
     * match come once typing pauses, instead of the chat jumping about on every letter.
     */
    fun updateSearchQuery(query: String) {
        _state.update { it.copy(searchTyped = query) }
        searchJob?.cancel()
        searchJob = viewModelScope.launch {
            delay(SEARCH_SETTLE_MS)
            // Going through a long chat is done away from the main thread.
            val first = withContext(Dispatchers.Default) { workspace.setSearchQuery(query) }
            searchJob = null
            first?.let { _scrollRequests.tryEmit(it) }
            _state.update { it.copy(searchTyped = null) }
        }
    }

    private fun runSearch(query: String) {
        searchJob = null
        workspace.setSearchQuery(query)?.let { _scrollRequests.tryEmit(it) }
        _state.update { it.copy(searchTyped = null) }
    }

    /** Runs a search still waiting, now: stepping to a match always steps through what was typed. */
    private fun settleSearch() {
        val typed = _state.value.searchTyped ?: return
        searchJob?.cancel()
        if (_state.value.workspace.search != null) runSearch(typed) else _state.update { it.copy(searchTyped = null) }
    }

    fun nextSearchMatch() {
        if (_state.value.searchTyped != null) return settleSearch()
        workspace.nextSearchMatch()?.let { _scrollRequests.tryEmit(it) }
    }

    fun previousSearchMatch() {
        if (_state.value.searchTyped != null) return settleSearch()
        workspace.previousSearchMatch()?.let { _scrollRequests.tryEmit(it) }
    }

    // ------------------------------------------------------ block interactions

    fun toggleBlockCollapsed(blockId: String) = workspace.toggleBlock(blockId)

    /** Expands a block without collapsing anything (search navigation). */
    fun revealBlock(blockId: String) = workspace.revealBlock(blockId)

    fun showSelectText(text: String) = _state.update { it.copy(selectTextPayload = text) }

    fun dismissSelectText() = _state.update { it.copy(selectTextPayload = null) }

    // ------------------------------------------------------------- settings

    fun setShowSettings(visible: Boolean) = _state.update { it.copy(showSettings = visible) }

    fun setShowGlassTuning(visible: Boolean) = _state.update { it.copy(showGlassTuning = visible) }


    fun setKeyRowVisible(visible: Boolean) = workspace.updateSettings { it.copy(keyRowVisible = visible) }

    fun setKeyRows(rows: Int) = workspace.updateSettings { it.copy(keyRows = rows.coerceIn(1, 4)) }

    fun setKeyCols(cols: Int) = workspace.updateSettings { it.copy(keyCols = cols.coerceIn(3, 10)) }

    fun setAttachSendsNow(value: Boolean) = workspace.updateSettings { it.copy(attachSendsNow = value) }

    fun setFavoritesEnabled(value: Boolean) = workspace.updateSettings { it.copy(favoritesEnabled = value) }

    fun setGlowEnabled(value: Boolean) = workspace.updateSettings { it.copy(glowEnabled = value) }

    fun setGlowStrengthPct(value: Int) = workspace.updateSettings { it.copy(glowStrengthPct = value) }

    fun setGlowHeightDp(value: Int) = workspace.updateSettings { it.copy(glowHeightDp = value) }

    fun setGlowWidthPct(value: Int) = workspace.updateSettings { it.copy(glowWidthPct = value) }

    fun setGlowPeriodMs(value: Int) = workspace.updateSettings { it.copy(glowPeriodMs = value) }

    fun setEnterSends(value: Boolean) = workspace.updateSettings { it.copy(enterSends = value) }

    fun setAutoScrollOnSend(value: Boolean) = workspace.updateSettings { it.copy(autoScrollOnSend = value) }
    fun setScrollHidesKeyboard(value: Boolean) = workspace.updateSettings { it.copy(scrollHidesKeyboard = value) }

    /** Global transcript view: raw stream instead of chat blocks. */
    fun setRawStream(enabled: Boolean) = workspace.updateSettings { it.copy(rawStream = enabled) }

    fun setImmersiveMode(value: Boolean) = workspace.updateSettings { it.copy(immersiveMode = value) }

    // ------------------------------------------------------------ appearance

    fun setScreenAwake(mode: String) = workspace.updateSettings { it.copy(screenAwake = mode) }

    /** The signal switch. It is only turned on once notifications are allowed (see the settings screen). */
    fun setSignalLongCommands(value: Boolean) = workspace.updateSettings { it.copy(signalLongCommands = value) }

    fun markNotificationsAsked() = workspace.updateSettings { it.copy(notificationsAsked = true) }

    /**
     * The user was sent to the system's notification settings to allow them for the signal; when
     * they come back with notifications allowed, the signal they asked for is switched on.
     */
    private var signalWaitsForSettings = false

    fun waitForNotificationSettings() {
        signalWaitsForSettings = true
    }

    /**
     * Checked whenever Ayana comes back to the front. Notifications taken away switch the signal
     * off. Given back, they switch nothing on by themselves: allowing something is not asking for
     * it; only a return from the settings the user was sent to, to turn the signal on, does.
     */
    fun syncNotificationPermission() {
        val granted = getApplication<Application>().notificationsAllowed()
        val settings = workspace.state.value.settings
        if (signalWaitsForSettings) {
            signalWaitsForSettings = false
            if (granted) workspace.updateSettings { it.copy(signalLongCommands = true) }
        } else if (settings.signalLongCommands && !granted) {
            workspace.updateSettings { it.copy(signalLongCommands = false) }
        }
    }

    fun setLongCommandSec(sec: Int) = workspace.updateSettings { it.copy(longCommandSec = sec) }

    fun setWallpaperBlur(dp: Int) = workspace.updateSettings { it.copy(wallpaperBlurDp = dp) }

    /**
     * Every setting back to how Ayana ships: all the rooms, the key row, the glass tuning; the
     * picked wallpaper and font file go too. Sessions, favourites and history are not settings.
     */
    fun resetAllSettings() {
        storage.wallpaperFile().delete()
        storage.customFontFile().delete()
        iatheiya.ayana.ui.liquid.GlassTuning.reset()
        workspace.setCustomKeys(emptyList())
        workspace.updateSettings { AyanaSettings(shellPath = it.shellPath, notificationsAsked = it.notificationsAsked, introSessionId = it.introSessionId) }
    }


    fun setGlassEnabled(value: Boolean) = workspace.updateSettings { it.copy(glassEnabled = value) }

    fun setTintSoft(value: Boolean) = workspace.updateSettings { it.copy(tintSoft = value) }

    fun setGlassTinted(value: Boolean) = workspace.updateSettings { it.copy(glassTinted = value) }

    fun setTint(mode: String, argb: Long?) = workspace.updateSettings {
        it.copy(tintMode = mode, tintArgb = argb ?: it.tintArgb)
    }

    fun setFont(font: String) = workspace.updateSettings { it.copy(font = font) }

    fun setWallpaperDim(pct: Int) = workspace.updateSettings { it.copy(wallpaperDimPct = pct) }

    fun wallpaperFile(): File = storage.wallpaperFile()

    fun customFontFile(): File = storage.customFontFile()

    /** Copies a picked image in as the wallpaper; the new version makes every screen reload it. */
    fun importWallpaper(uri: Uri, context: Context) {
        val version = System.currentTimeMillis()
        importAppearanceFile(
            uri,
            context,
            storage.wallpaperFile(),
            // The picture made here is the one shown: kept, not decoded from the file again.
            prepare = { file ->
                val picture = shrinkWallpaper(file) ?: throw IllegalStateException("the wallpaper could not be prepared")
                WallpaperCache.put(file, version, picture.asImageBitmap())
            },
        ) {
            workspace.updateSettings { it.copy(wallpaperVersion = version) }
        }
    }

    fun removeWallpaper() {
        storage.wallpaperFile().delete()
        workspace.updateSettings { it.copy(wallpaperVersion = 0) }
    }

    /** Copies a picked font file in and switches the transcript to it, if Android can read it as a font. */
    fun importCustomFont(uri: Uri, context: Context) = importAppearanceFile(uri, context, storage.customFontFile()) { file ->
        val readable = runCatching { android.graphics.Typeface.createFromFile(file) }.isSuccess
        if (readable) {
            workspace.updateSettings { it.copy(font = FONT_CUSTOM, customFontVersion = System.currentTimeMillis()) }
        } else {
            file.delete()
            context.toast(R.string.appearance_font_unreadable)
        }
    }

    private fun importAppearanceFile(
        uri: Uri,
        context: Context,
        target: File,
        /** Run on the copied file, off the main thread, before [done]. */
        prepare: (File) -> Unit = {},
        done: (File) -> Unit,
    ) {
        viewModelScope.launch(Dispatchers.IO) {
            try {
                context.contentResolver.openInputStream(uri)?.use { input ->
                    target.outputStream().use { output -> input.copyTo(output) }
                } ?: throw IllegalStateException("cannot open $uri")
                prepare(target)
                withContext(Dispatchers.Main) { done(target) }
            } catch (e: Exception) {
                AyanaLog.error("look", "could not load the picked file", e)
            }
        }
    }

    fun setDownSetsDraftAside(value: Boolean) = workspace.updateSettings { it.copy(downSetsDraftAside = value) }

    fun setAutocompleteEnabled(value: Boolean) = workspace.updateSettings { it.copy(autocompleteEnabled = value) }

    fun setPinchZoomEnabled(value: Boolean) = workspace.updateSettings { it.copy(pinchZoomEnabled = value) }

    fun setVirtualizeLargeOutput(value: Boolean) =
        workspace.updateSettings { it.copy(virtualizeLargeOutput = value) }


    fun setOutputFontSize(sizeSp: Int) = workspace.updateSettings { it.copy(outputFontSizeSp = sizeSp) }

    /** The text size of full-screen programs, apart from the chat's. */
    fun setProgramFontSize(sizeSp: Float) = workspace.updateSettings { it.copy(programFontSizeSp = sizeSp) }

    fun setPreviewLines(lines: Int) = workspace.updateSettings { it.copy(previewLines = lines) }

    fun setBubbleFontSize(sizeSp: Int) = workspace.updateSettings { it.copy(bubbleFontSizeSp = sizeSp) }

    /**
     * Pinch on the transcript: scale both fonts together — the answers (output) and the user's own
     * command bubbles — so the whole conversation grows and shrinks as one, from anywhere on it.
     */
    fun onTranscriptFontZoom(factor: Float) {
        if (!workspace.state.value.settings.pinchZoomEnabled || factor == 1f) return
        workspace.updateSettings {
            it.copy(
                outputFontSizeSp = zoomStep(it.outputFontSizeSp, factor),
                bubbleFontSizeSp = zoomStep(it.bubbleFontSizeSp, factor),
            )
        }
    }

    /** Scales [size] by [factor], moving at least one sp in the pinch direction; the workspace clamps the range. */
    private fun zoomStep(size: Int, factor: Float): Int {
        val scaled = kotlin.math.round(size * factor).toInt()
        return when {
            scaled != size -> scaled
            factor > 1f -> size + 1
            else -> size - 1
        }
    }

    // ----------------------------------------------------------- lifecycle

    /**
     * Persists metadata (names, drafts, modes) and whatever else waits to be written; called from
     * onPause too. Off the main thread: leaving the app never waits for the disk.
     */
    fun persistTransientState() {
        viewModelScope.launch(Dispatchers.IO) { workspace.persistTransientState() }
    }

    override fun onCleared() {
        iatheiya.ayana.CommandKeepAliveService.stop(getApplication())
        workspace.close()
        containerRuntime.shutdown()
        super.onCleared()
    }

    private companion object {
        /** Where the shared storage shows up in paths. */
        private val STORAGE_PATHS = listOf("/sdcard", "/storage/", "/mnt/sdcard")
        private val REFUSALS = listOf("Permission denied", "Operation not permitted")
        /** How much of the end of an answer is looked at for a refusal. */
        private const val STORAGE_SCAN_CHARS = 4_000

        const val KEEPALIVE_DELAY_MS = 1000L
        const val CONTAINER_HOME = "/root"
        const val CONTAINER_ATTACHMENTS_DIR = "/root/.ayana/attachments"
    }

    class Factory(private val app: Application) : ViewModelProvider.Factory {
        @Suppress("UNCHECKED_CAST")
        override fun <T : ViewModel> create(modelClass: Class<T>): T = MainViewModel(app) as T
    }
}

private const val TAB = "\t"

/** Control keys a plain shell line handles itself: Enter, interrupt, end of input, stop, quit, erase. */
private val LINE_CONTROLS = setOf('\r', '\n', '\u0003', '\u0004', '\u001a', '\u001c', '\u0015', '\u0017', '\b')

/** A deletion that can still be taken back for [millis], the newest one only. */
class UndoOffer internal constructor(
    /** Tells one offer from the next, so a new one starts its time afresh. */
    val serial: Long,
    val kind: Kind,
    val millis: Long,
    /** When it was made, on the clock the ring reads ([android.os.SystemClock.uptimeMillis]). */
    val madeAt: Long,
    internal val commit: () -> Unit,
    internal val revert: () -> Unit,
) {
    enum class Kind { Chat, Favorite }
}

/** How long a deletion can be taken back. */
private const val UNDO_MS = 5_000L
