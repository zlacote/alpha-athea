package iatheiya.ayana.session

import iatheiya.ayana.core.journal.JournalEvent
import iatheiya.ayana.core.journal.SessionJournal
import iatheiya.ayana.core.model.FavoriteCommand
import iatheiya.ayana.core.terminal.EngineEvent
import iatheiya.ayana.core.terminal.TerminalEngine
import iatheiya.ayana.data.AyanaSettings
import iatheiya.ayana.data.AyanaStorage
import iatheiya.ayana.data.CustomKey
import iatheiya.ayana.data.FavoritesIndex
import iatheiya.ayana.data.KeysIndex
import iatheiya.ayana.data.SessionMeta
import iatheiya.ayana.data.SessionsIndex
import iatheiya.ayana.parse.StreamEvent
import iatheiya.ayana.parse.StreamParser
import iatheiya.ayana.parse.applyTo
import iatheiya.ayana.screen.FullScreenRouter
import iatheiya.ayana.screen.TerminalScreen
import iatheiya.ayana.transcript.TranscriptBuilder
import iatheiya.ayana.transcript.TranscriptSearch
import iatheiya.ayana.util.AyanaLog
import iatheiya.ayana.util.normalizeCommand
import iatheiya.ayana.util.shellEval
import iatheiya.ayana.util.trimCommand
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.channels.BufferOverflow
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.delay
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.receiveAsFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import java.io.ByteArrayOutputStream
import java.io.File
import java.util.concurrent.ConcurrentHashMap

/**
 * Owns live sessions end-to-end: transcripts, journals, terminal backends,
 * favourites, custom keys, settings and drafts. Platform-free: the Android
 * view model forwards user intents here and renders [state].
 *
 * History survives restarts: journals are replayed into fresh transcripts at
 * startup, then live shells are attached behind the restored sessions.
 */
class Workspace(
    private val storage: AyanaStorage,
    private val scope: CoroutineScope,
    private val engines: EngineFactory,
    private val defaultSessionName: (Int) -> String,
    private val dispatcher: CoroutineDispatcher = Dispatchers.Default,
    private val virtualHome: String? = null,
    private val sessionEngines: ((shellPath: String, initialDir: String?) -> TerminalEngine)? = null,
) {

    private val _state = MutableStateFlow(WorkspaceState())
    val state: StateFlow<WorkspaceState> = _state.asStateFlow()

    // The open chat's draft and its suggestion, apart from [state]: a typed letter changes only
    // this, so nothing but the composer has to look again.
    private val _composer = MutableStateFlow(ComposerText())
    val composer: StateFlow<ComposerText> = _composer.asStateFlow()

    /**
     * One-shot notifications. Each event is delivered to exactly one collector
     * and waits in the queue until someone collects it, so a rotation does not
     * replay an old toast.
     */
    private val eventQueue = Channel<WorkspaceEvent>(
        capacity = EVENT_QUEUE_CAPACITY,
        onBufferOverflow = BufferOverflow.DROP_OLDEST,
    )
    val events: Flow<WorkspaceEvent> = eventQueue.receiveAsFlow()

    /** Guards every multi-step session mutation against concurrent engine events. */
    private val lock = Any()

    private val metas = LinkedHashMap<Long, SessionMeta>()
    private val pipes = LinkedHashMap<Long, SessionPipe>()
    /**
     * Sessions put away but not yet deleted, while the deletion can still be taken back: gone
     * from the list, their shells still running, their files kept.
     */
    private val putAway = HashSet<Long>()
    private val backends = HashMap<Long, TerminalEngine>()
    private val backendJobs = HashMap<Long, Job>()
    private val rawQueues = HashMap<Long, Channel<EngineEvent>>()
    /** When each session's shell started, to tell a shell that dies at once from one that lived. */
    private val shellStarts = HashMap<Long, Long>()
    /** The last size the screen reported, for a shell started again later. */
    @Volatile private var lastRows = INITIAL_ROWS
    @Volatile private var lastCols = INITIAL_COLS
    private val nextCommandSeqs = HashMap<Long, Long>()

    /** Submitted command texts per session, newest last (autocomplete source). */
    private val histories = HashMap<Long, MutableList<String>>()

    /** Every command sent in any session, in the order sent, newest last: what Up walks through. */
    private val sharedHistory = ArrayList<String>()

    /** Sessions with pending transcript refreshes, drained at a fixed rate. */
    private val dirtySessions = ConcurrentHashMap.newKeySet<Long>()

    private var nextSessionIdValue = 1L
    private var favoriteCounter = 0L

    // Both must be declared above init: restore() projects the stored sessions from inside the
    // constructor, and a property declared further down is still unset at that point (a lazy one
    // included, its delegate being a field too). That was a crash on every start with saved data.

    /** The shell's home, resolved through symlinks, for the `~` in the prompt. */
    private val canonicalHome: String =
        runCatching { storage.shellHome().canonicalPath }.getOrDefault(storage.shellHome().absolutePath).trimEnd('/')

    /** Resolving a path touches the disk, and the projection is rebuilt often: each path is resolved once. */
    private val shownDirectories = ConcurrentHashMap<String, String>()

    /**
     * Files waiting to be written, the newest of each kind: written a moment later, off the
     * caller's thread and outside [lock], so a slider dragged or a favourite added never waits for
     * the disk, and output is never held up behind a write.
     */
    private val pendingWrites = ConcurrentHashMap<String, () -> Unit>()
    private val writeSignal = Channel<Unit>(Channel.CONFLATED)
    private val writeGate = Any()

    init {
        restore()
        scope.launch(dispatcher) {
            for (signal in writeSignal) {
                delay(WRITE_COALESCE_MS)
                flushWrites()
            }
        }
        // Throttled refresh: heavy output produces many batches per second;
        // without throttling each one would trigger a full recomposition.
        scope.launch(dispatcher) {
            while (isActive) {
                delay(REFRESH_INTERVAL_MS)
                if (dirtySessions.isEmpty()) continue
                val toRefresh = dirtySessions.toList()
                dirtySessions.removeAll(toRefresh)
                synchronized(lock) {
                    for (id in toRefresh) refreshSession(id)
                }
                // Output is kept in the journal's buffer and written here, a few times a second,
                // instead of once for every piece the shell sends.
                for (id in toRefresh) synchronized(lock) { pipes[id] }?.journal?.flush()
            }
        }
    }

    // ----------------------------------------------------------- restoration

    private fun restore() {
        val index = storage.loadIndex()
        val settings = storage.loadSettings()
        val favorites = storage.loadFavorites()
        val keys = storage.loadKeys()
        _state.update {
            it.copy(settings = settings, favorites = favorites.items, customKeys = keys.items)
        }
        favoriteCounter = favorites.nextFavoriteId - 1

        val allCommands = ArrayList<JournalEvent.CommandSubmitted>()
        // Deleted while the deletion could still be taken back, and the app ended first: gone now.
        val leftAway = index.putAway.toSet()
        if (leftAway.isNotEmpty()) {
            scope.launch(dispatcher) { leftAway.forEach(storage::deleteSession) }
        }
        val restored = index.items.filter { it.id !in leftAway }.map { meta ->
            val commands = ArrayList<JournalEvent.CommandSubmitted>()
            val pipe = SessionPipe.unread(storage.journalFor(meta.id), settings.previewLines) { commands += it }
            allCommands += commands
            RestoredSession(
                meta = meta,
                pipe = pipe,
                history = commands.map { it.text }.toMutableList(),
                nextSeq = (commands.maxOfOrNull { it.seq } ?: 0L) + 1,
            )
        }
        synchronized(lock) {
            // The shared history in the order the commands were sent, across all sessions.
            allCommands.sortedBy { it.timestampMs }.takeLast(SHARED_HISTORY_CAP).mapTo(sharedHistory) { it.text }
            for (session in restored) {
                val id = session.meta.id
                metas[id] = session.meta
                pipes[id] = session.pipe
                histories[id] = session.history
                nextCommandSeqs[id] = session.nextSeq
                refreshSession(id)
            }
            nextSessionIdValue = maxOf(index.nextSessionId, (metas.keys.maxOrNull() ?: 0L) + 1)
            if (pipes.isEmpty()) {
                createSessionLocked()
            } else {
                // Back where the user was, when that session is still there.
                val open = index.currentSessionId?.takeIf { it in pipes } ?: pipes.keys.first()
                _state.update { it.copy(currentSessionId = open) }
                // Only the open chat is read and gets a shell now; every other one when it is
                // first opened, instead of all of them at once on every start.
                openLocked(open)
                publishComposerLocked()
            }
        }
    }

    // ---------------------------------------------------------- engine events

    private fun attachEngine(id: Long, shellPath: String) {
        val initialDir = metas[id]?.lastDir
        val engine = sessionEngines?.invoke(shellPath, initialDir) ?: engines.create(shellPath)
        shellStarts[id] = System.currentTimeMillis()
        if (!engine.start(lastRows, lastCols)) {
            // The session still appears; submissions to it will be dropped.
            eventQueue.trySend(WorkspaceEvent.ShellStartFailed)
            return
        }
        backends[id] = engine
        // Every shell can start a full-screen program (an editor, a pager), whatever marks it sends.
        pipes[id]?.let { pipe ->
            pipe.router = FullScreenRouter(TerminalScreen(lastRows, lastCols))
        }
        // The collector only forwards into an unbounded queue, which can never
        // drop. A batch worker drains everything queued per iteration: one lock
        // acquisition, one journal append and one refresh per burst.
        val queue = Channel<EngineEvent>(Channel.UNLIMITED)
        rawQueues[id] = queue
        scope.launch(dispatcher) {
            engine.events.collect { queue.send(it) }
        }
        backendJobs[id] = scope.launch(dispatcher) {
            while (isActive) {
                val batch = ArrayList<EngineEvent>(8)
                batch.add(queue.receive())
                while (true) batch.add(queue.tryReceive().getOrNull() ?: break)
                // One dead event must never kill the pipeline forever.
                try {
                    processBatch(id, batch)
                } catch (e: Exception) {
                    AyanaLog.error("output", "could not process a batch of shell output", e)
                }
            }
        }
    }

    /** Starts the session's shell if it has none yet, at the screen's last size. */
    private fun ensureEngineLocked(id: Long) {
        val pipe = pipes[id] ?: return
        // Not before its history is read: the shell's first words belong below it.
        if (id in backends || !pipe.loaded) return
        attachEngine(id, _state.value.settings.shellPath)
    }

    // ---------------------------------------------------------------- history

    /**
     * Makes the chat ready to be shown: its last stretch of history is read, then its shell started.
     * A short stretch is read at once; a long one in the background, while the chat shows that it
     * is loading.
     */
    private fun openLocked(id: Long) {
        val pipe = pipes[id] ?: return
        if (pipe.loaded) {
            ensureEngineLocked(id)
            return
        }
        if (pipe.loading != null) return
        val from = (pipe.pieces.size - TAIL_PIECES).coerceAtLeast(0)
        val start = pipe.pieces.getOrElse(from) { 0L }
        if (pipe.journal.length() - start <= READ_AT_ONCE_BYTES) {
            installTailLocked(id, pipe, readHistory(pipe, start, Long.MAX_VALUE, ""), from)
            return
        }
        pipe.loading = scope.launch(dispatcher) {
            val builder = readHistory(pipe, start, Long.MAX_VALUE, "")
            synchronized(lock) {
                if (pipes[id] !== pipe) return@synchronized
                pipe.loading = null
                installTailLocked(id, pipe, builder, from)
            }
        }
        refreshSession(id)
    }

    private fun installTailLocked(id: Long, pipe: SessionPipe, builder: TranscriptBuilder, hidden: Int) {
        pipe.builder = builder
        pipe.hidden = hidden
        pipe.loaded = true
        if (_state.value.currentSessionId == id) {
            ensureEngineLocked(id)
            backends[id]?.resize(lastRows, lastCols)
        }
        refreshSession(id)
    }

    /** Replays the journal between two places into a fresh transcript. */
    private fun readHistory(pipe: SessionPipe, from: Long, until: Long, tag: String): TranscriptBuilder {
        val replay = TranscriptBuilder.Replay(previewLines = _state.value.settings.previewLines, outputIdTag = tag)
        pipe.journal.read(from, until, replay::accept)
        return replay.builder
    }

    /** Reads the stretch of the current chat just above what it shows, when there is one. */
    fun loadEarlier() {
        val id = _state.value.currentSessionId ?: return
        synchronized(lock) {
            val pipe = pipes[id] ?: return
            if (!pipe.loaded || pipe.hidden == 0 || pipe.loading != null) return
            startEarlierLocked(id, pipe, searchBack = false)
        }
    }

    /**
     * Reads the current chat's history further back, stretch after stretch, for the search: until
     * it finds a message older than all it found so far, which it then shows, or, [toStart], to the
     * chat's very start, to show the oldest message found. Reaching the start with nothing older,
     * the search goes round to the newest.
     */
    private fun searchBackLocked(id: Long, toStart: Boolean) {
        val pipe = pipes[id] ?: return
        if (!pipe.loaded || pipe.hidden == 0 || pipe.searchingBack) return
        pipe.loading?.cancel()
        searchBackToStart = toStart
        startEarlierLocked(id, pipe, searchBack = true)
    }

    /** What the search reading back is after: the chat's start (true) or the next older message. */
    private var searchBackToStart = false

    /** Stops reading the history of the current chat; what was read so far stays. */
    fun stopLoading() {
        val id = _state.value.currentSessionId ?: return
        synchronized(lock) {
            val pipe = pipes[id] ?: return
            if (!pipe.loaded) return
            pipe.loading?.cancel()
            pipe.loading = null
            pipe.searchingBack = false
            refreshSession(id)
        }
    }

    private fun startEarlierLocked(id: Long, pipe: SessionPipe, searchBack: Boolean) {
        pipe.searchingBack = searchBack
        // The job holds the lock-guarded slot only while it is the one reading: a stopped or
        // replaced reader puts nothing in, so no stretch is ever shown twice.
        pipe.loading = scope.launch(dispatcher) {
            val me = coroutineContext[Job]
            try {
                while (true) {
                    val range = synchronized(lock) {
                        if (pipes[id] !== pipe || pipe.loading !== me || pipe.hidden == 0) null
                        else (pipe.hidden - if (searchBack) SEARCH_PIECES else EARLIER_PIECES).coerceAtLeast(0) to pipe.hidden
                    } ?: break
                    val (from, to) = range
                    val blocks = readHistory(pipe, pipe.pieces[from], pipe.pieces[to], "p$from-").takeBlocks()
                    ensureActive()
                    val done = synchronized(lock) {
                        if (pipes[id] !== pipe || pipe.loading !== me) return@launch
                        pipe.builder.prepend(blocks)
                        pipe.hidden = from
                        refreshSession(id)
                        // An open search covers what was just read too.
                        val query = _state.value.search?.query
                        val before = _state.value.search?.hits?.size ?: 0
                        if (query != null && _state.value.currentSessionId == id) rerunSearchLocked(id, query)
                        // Searching back for the next older message, one found ends the reading: it
                        // is the one shown next, the one just above where the search stood. Going
                        // to the start, the oldest is shown once there. At the start with nothing
                        // older, the search goes round to the newest.
                        val found = searchBack && !searchBackToStart && (_state.value.search?.hits?.size ?: 0) > before
                        if (found) showOlderMatchLocked(hadAny = before > 0)
                        if (searchBack && from == 0 && !found) {
                            showMatchLocked { hits -> if (searchBackToStart) 0 else hits.lastIndex }
                        }
                        val done = from == 0 || !searchBack || found
                        if (done) {
                            pipe.loading = null
                            pipe.searchingBack = false
                            refreshSession(id)
                        }
                        done
                    }
                    if (done) break
                }
            } finally {
                synchronized(lock) {
                    if (pipe.loading === me) {
                        pipe.loading = null
                        pipe.searchingBack = false
                        if (pipes[id] === pipe) refreshSession(id)
                    }
                }
            }
        }
        refreshSession(id)
    }

    private fun processBatch(id: Long, batch: List<EngineEvent>) {
        // Under the lock as a whole: a command sent meanwhile must land in the journal in the
        // same place, relative to this output, as in the transcript, or a restart would show the
        // output under a different command than it was shown under before.
        synchronized(lock) { processBatchLocked(id, batch) }
    }

    private fun processBatchLocked(id: Long, batch: List<EngineEvent>) {
        val pipe = pipes[id] ?: return
        var shellExited = false
        var exitCode = -1
        val output = ByteArrayOutputStream()
        for (event in batch) {
            when (event) {
                is EngineEvent.Output -> output.write(event.data)
                is EngineEvent.Exited -> {
                    shellExited = true
                    exitCode = event.exitCode
                }
            }
        }
        val bytes = output.toByteArray()
        val router = pipe.router
        val wasFullScreen = router?.screen?.altActive == true
        // A full-screen program's output is shown as its screen, so it is not journaled as transcript text.
        val chat = if (router == null || bytes.isEmpty()) bytes else router.route(bytes)
        val isFullScreen = router?.screen?.altActive == true
        if (wasFullScreen != isFullScreen) AyanaLog.log("screen", "full screen ${if (isFullScreen) "on" else "off"}")
        if (chat.isNotEmpty()) {
            pipe.journal.append(JournalEvent.OutputArrived(chat))
            var ended = false
            var latestDir: String? = null
            for (event in pipe.parser.feed(chat)) {
                event.applyTo(pipe.builder)
                if (event is StreamEvent.CommandEnd) ended = true
                if (event is StreamEvent.WorkingDirectory) latestDir = event.path
            }
            if (latestDir != null) {
                val cur = metas[id]
                if (cur != null && cur.lastDir != latestDir) {
                    metas[id] = cur.copy(lastDir = latestDir)
                    persistIndexLocked()
                }
            }
            // Where the history may be cut later, without parting an answer from its command.
            if (ended) pipe.journal.append(JournalEvent.AnswerEnded)
        }
        if (shellExited) {
            pipe.builder.applyCommandEnd(null)
            restartShellLocked(id, exitCode)
        }
        if (bytes.isNotEmpty() || shellExited) dirtySessions.add(id)
    }

    /**
     * A session's shell has ended: by `exit`, or killed, by the system (code -9, which Android
     * does to a background app's processes after a while) or otherwise. The session is a
     * conversation and goes on, so a fresh shell takes its place at once. One that ends again
     * within moments of starting is left ended, so a broken shell cannot loop.
     */
    private fun restartShellLocked(id: Long, exitCode: Int) {
        val lived = System.currentTimeMillis() - (shellStarts[id] ?: 0L)
        backends.remove(id)
        rawQueues.remove(id)?.cancel()
        pipes[id]?.router = null
        // This very worker is the one being replaced: it stops once this batch is done.
        val worker = backendJobs.remove(id)
        val restarted = lived >= MIN_SHELL_LIFE_MS
        if (restarted) attachEngine(id, _state.value.settings.shellPath)
        eventQueue.trySend(WorkspaceEvent.ShellExited(exitCode, restarted))
        worker?.cancel()
    }

    // ---------------------------------------------------------------- sessions

    fun newSession() {
        synchronized(lock) { createSessionLocked() }
    }

    fun selectSession(id: Long) {
        synchronized(lock) {
            _state.update { it.copy(currentSessionId = id, search = null) }
            openLocked(id)
            publishComposerLocked()
            // Its shell may have been sized for another screen (the keyboard was up, the window
            // was split): it learns the size the chat has now.
            backends[id]?.resize(lastRows, lastCols)
            pipes[id]?.router?.screen?.resize(lastRows, lastCols)
            persistIndexLocked()
        }
    }

    fun renameSession(id: Long, name: String) {
        val trimmed = name.trim()
        if (trimmed.isEmpty()) return
        mutateMeta(id) { it.copy(name = trimmed) }
    }

    fun togglePin(id: Long) = mutateMeta(id) {
        it.copy(pinned = !it.pinned, pinnedAt = if (it.pinned) 0 else System.currentTimeMillis())
    }

    /**
     * Takes a session out of the list, keeping all of it, so its deletion can still be taken back
     * ([bringBackSession]) until it is made ([deleteSession]). Another one is opened in its place
     * when it was open; a new one when it was the last.
     */
    fun putAwaySession(id: Long) {
        synchronized(lock) {
            if (id !in pipes || id in putAway) return
            val order = pipes.keys.filter { it !in putAway }
            val current = _state.value.currentSessionId
            putAway += id
            _state.update { st -> st.copy(sessions = st.sessions.filter { it.id != id }) }
            when {
                order.size <= 1 -> createSessionLocked()
                current == id -> neighbourOf(order, id)?.let { selectSession(it) }
            }
            persistIndexLocked()
        }
    }

    /** Puts a session put away back in the list, where it was. */
    fun bringBackSession(id: Long) {
        synchronized(lock) {
            if (!putAway.remove(id) || id !in pipes) return
            refreshSession(id)
            val order = pipes.keys.toList()
            _state.update { st -> st.copy(sessions = st.sessions.sortedBy { order.indexOf(it.id) }) }
            persistIndexLocked()
        }
    }

    fun deleteSession(id: Long) {
        synchronized(lock) {
            if (id !in pipes) return
            putAway.remove(id)
            // Pick the successor from the order before removal, among those still listed.
            val order = pipes.keys.filter { it == id || it !in putAway }
            val current = _state.value.currentSessionId
            val successor = if (current == id) neighbourOf(order, id) else current
            backends.remove(id)?.terminate()
            rawQueues.remove(id)?.cancel()
            backendJobs.remove(id)?.cancel()
            metas.remove(id)
            pipes.remove(id)?.let { pipe ->
                pipe.loading?.cancel()
                pipe.journal.close()
            }
            nextCommandSeqs.remove(id)
            histories.remove(id)
            if (pipes.keys.none { it !in putAway }) {
                createSessionLocked()
            } else {
                _state.update { it.copy(currentSessionId = successor, search = null) }
                publishComposerLocked()
                persistIndexLocked()
            }
            rebuildAllSessions()
        }
        // Its files go away outside the lock and off the caller's thread: nothing waits on them.
        scope.launch(dispatcher) { storage.deleteSession(id) }
    }

    private fun neighbourOf(order: List<Long>, id: Long): Long? {
        val index = order.indexOf(id)
        return order.getOrNull(index + 1) ?: order.getOrNull(index - 1)
    }

    // ------------------------------------------------------------------ input

    fun updateDraft(text: String) {
        val id = _state.value.currentSessionId ?: return
        synchronized(lock) {
            val current = metas[id] ?: return
            // In memory only: a disk write per keystroke is visible as paste jank.
            // Drafts persist on pause, on send and on session switch instead.
            // Only the draft changes: the transcript keeps its block list, so the
            // transcript view does not redo its layout work on every key press.
            metas[id] = current.copy(draft = text)
            publishComposerLocked()
        }
    }

    /** Submits the draft. Returns false when there was nothing to send. */
    fun sendDraft(): Boolean {
        val id = _state.value.currentSessionId ?: return false
        synchronized(lock) {
            if (pipes[id]?.router?.screen?.altActive == true) return sendToFullScreen(id)
            val draft = metas[id]?.draft.orEmpty().trimCommand()
            if (draft.isBlank()) return false
            // The draft is cleared before the command goes in, so the screen gets both in one
            // update: the words leave the composer in the very frame the message appears.
            metas[id]?.let { metas[id] = it.copy(draft = "") }
            // Shown by the submit's own refresh; without a submit, by its own. The composer is
            // cleared after, so the words never leave it before the message is there.
            if (!submit(id, draft)) refreshSession(id)
            publishComposerLocked()
        }
        // Kept on disk away from the caller's thread: a file write in the moment of sending
        // showed as a stall in the message's flight.
        scope.launch(dispatcher) { persistTransientState() }
        return true
    }

    /** A full-screen program gets the typed text and Enter as raw input: no command bubble, no history. */
    private fun sendToFullScreen(id: Long): Boolean {
        val backend = backends[id] ?: return false
        val text = metas[id]?.draft.orEmpty()
        backend.write((text + "\r").toByteArray(Charsets.UTF_8))
        mutateMeta(id) { it.copy(draft = "") }
        return true
    }

    /** Runs a favourite or key payload straight to the shell. Returns false when there was nothing to run. */
    fun executeDirectly(command: String): Boolean {
        val id = _state.value.currentSessionId ?: return false
        val text = command.trimCommand()
        if (text.isBlank()) return false
        submit(id, text)
        return true
    }

    /** Appends text to the draft, e.g. a favourite that should be edited before running. */
    fun insertIntoDraft(text: String) {
        val id = _state.value.currentSessionId ?: return
        mutateMeta(id) { it.copy(draft = it.draft + text) }
    }

    /**
     * Puts [text] on a line of its own at the end of the draft: after a line break when the last
     * line already holds something, right there when the draft is empty or ends with a break.
     */
    fun insertOnNewLine(text: String) {
        val id = _state.value.currentSessionId ?: return
        mutateMeta(id) { meta ->
            val draft = meta.draft
            val separator = if (draft.isEmpty() || draft.endsWith('\n')) "" else "\n"
            meta.copy(draft = draft + separator + text)
        }
    }

    /** Tab with a visible suggestion: take the whole command. */
    fun acceptSuggestion() {
        val id = _state.value.currentSessionId ?: return
        synchronized(lock) {
            val suggestion = _composer.value.suggestion ?: return
            // A suggestion left over from an earlier draft is not shown on an empty field, so it is not taken.
            val draft = metas[id]?.draft.orEmpty()
            if (draft.isEmpty()) return
            // All of it, the lines not yet shown included: it is shown a line at a time only so that
            // it never covers what is being written.
            if (suggestionStep(draft, suggestion) == null) return
            metas[id]?.let { metas[id] = it.copy(draft = suggestion) }
            persistIndexLocked()
            publishComposerLocked(suggest = false)
        }
    }

    /**
     * Clears the shown transcript of the current session. The journal keeps every event, so a
     * restart shows the same cleared screen and nothing is lost from disk.
     */
    fun clearScreen() {
        val id = _state.value.currentSessionId ?: return
        synchronized(lock) {
            val pipe = pipes[id] ?: return
            if (!pipe.loaded) return
            pipe.journal.append(JournalEvent.ScreenCleared(timestampMs = System.currentTimeMillis()))
            pipe.builder.applyScreenCleared()
            // Nothing above the clear is shown again, so there is nothing left to read for it.
            pipe.loading?.cancel()
            pipe.loading = null
            pipe.searchingBack = false
            pipe.hidden = 0
            refreshSession(id)
        }
    }

    /** Commands sent in the current session, oldest first, for walking back with the up key. */
    /** The commands sent in all sessions, oldest first: Up recalls from any session. */
    fun commandHistory(): List<String> = synchronized(lock) { sharedHistory.toList() }

    /** Raw bytes to the current shell, bypassing the draft (key row). */
    fun sendRaw(payload: String) {
        val id = _state.value.currentSessionId ?: return
        val backend = synchronized(lock) {
            ensureEngineLocked(id)
            backends[id]
        } ?: return
        backend.write(payload.toByteArray(Charsets.UTF_8))
    }

    fun onAreaResized(rows: Int, cols: Int) {
        val id = _state.value.currentSessionId ?: return
        val safeRows = rows.coerceAtLeast(1)
        val safeCols = cols.coerceAtLeast(1)
        lastRows = safeRows
        lastCols = safeCols
        val (backend, screen) = synchronized(lock) { backends[id] to pipes[id]?.router?.screen }
        screen?.resize(safeRows, safeCols)
        backend?.resize(safeRows, safeCols)
    }

    /**
     * Shows the open chat's draft in the composer, with its ghost-text suggestion: the newest
     * command sent in it that extends the draft, zsh-autosuggestions style.
     */
    private fun publishComposerLocked(suggest: Boolean = true) {
        val id = _state.value.currentSessionId
        val draft = id?.let { metas[it]?.draft }.orEmpty()
        val suggestion = if (!suggest || id == null || !_state.value.settings.autocompleteEnabled || draft.isEmpty()) {
            null
        } else {
            histories[id]?.lastOrNull { it != draft && it.startsWith(draft) }
        }
        _composer.value = ComposerText(sessionId = id, draft = draft, suggestion = suggestion)
    }

    /** Sends [text] to the session's shell and shows it in the transcript; false when it could not. */
    private fun submit(id: Long, text: String): Boolean {
        val backend = synchronized(lock) {
            ensureEngineLocked(id)
            backends[id]
        }
        if (backend == null) {
            AyanaLog.error("send", "chat $id has no shell to send to")
            return false
        }
        val seq = synchronized(lock) {
            val pipe = pipes[id] ?: return false
            val seq = nextCommandSeqs[id] ?: return false
            nextCommandSeqs[id] = seq + 1
            if (!backend.reportsCommandEnds) {
                // The output of the previous command ends here, so the new output lands below this command.
                pipe.journal.append(JournalEvent.CommandFinished(exitCode = null))
                pipe.builder.applyCommandEnd(null)
            }
            pipe.journal.append(
                JournalEvent.CommandSubmitted(seq = seq, text = text, timestampMs = System.currentTimeMillis()),
            )
            pipe.builder.applyCommandSubmitted(seq, text)
            val history = histories.getOrPut(id) { mutableListOf() }
            history.add(text)
            if (history.size > HISTORY_CAP) history.removeAt(0)
            sharedHistory.add(text)
            if (sharedHistory.size > SHARED_HISTORY_CAP) sharedHistory.removeAt(0)
            refreshSession(id)
            seq
        }
        val payload = text.shellEval()
        AyanaLog.log("send", "command #$seq, ${payload.length} chars")
        backend.write(payload.toByteArray(Charsets.UTF_8))
        return true
    }

    // ------------------------------------------------------------- favourites

    fun addFavorite(text: String) {
        val trimmed = text.trimCommand()
        if (trimmed.isEmpty()) return
        synchronized(lock) {
            val current = _state.value.favorites
            if (current.any { it.text == trimmed }) return
            saveFavorites(current + FavoriteCommand(id = ++favoriteCounter, text = trimmed))
        }
    }

    fun updateFavorite(id: Long, text: String) {
        val trimmed = text.normalizeCommand()
        if (trimmed.isEmpty()) return
        synchronized(lock) {
            val current = _state.value.favorites
            if (current.any { it.id == id && it.text == trimmed }) return
            saveFavorites(current.map { if (it.id == id) it.copy(text = trimmed) else it })
        }
    }

    fun togglePinFavorite(id: Long) {
        synchronized(lock) {
            saveFavorites(_state.value.favorites.map { if (it.id == id) it.copy(pinned = !it.pinned, pinnedAt = if (it.pinned) 0 else System.currentTimeMillis()) else it })
        }
    }

    /** Puts a deleted favourite back, at [at] in the list (or at its end). */
    fun restoreFavorite(favorite: FavoriteCommand, at: Int) {
        synchronized(lock) {
            val current = _state.value.favorites
            if (current.any { it.id == favorite.id }) return
            val items = current.toMutableList()
            items.add(at.coerceIn(0, items.size), favorite)
            saveFavorites(items)
        }
    }

    fun deleteFavorite(id: Long) {
        synchronized(lock) {
            saveFavorites(_state.value.favorites.filterNot { it.id == id })
        }
    }

    private fun saveFavorites(items: List<FavoriteCommand>) {
        val index = FavoritesIndex(items = items, nextFavoriteId = favoriteCounter + 1)
        writeLater("favorites") { storage.saveFavorites(index) }
        _state.update { it.copy(favorites = items) }
    }

    // -------------------------------------------------------------- key row

    fun setCustomKeys(keys: List<CustomKey>) {
        synchronized(lock) {
            writeLater("keys") { storage.saveKeys(KeysIndex(items = keys)) }
            _state.update { it.copy(customKeys = keys) }
        }
    }

    // ------------------------------------------------------------- placement

    /**
     * Puts a command the app prepared (a file copied, moved or linked) into the composer on a line
     * of its own, or runs it at once when the setting says so.
     */
    fun placeCommand(command: String) {
        if (_state.value.settings.attachSendsNow) {
            executeDirectly(command)
            return
        }
        val draft = currentDraft()
        insertIntoDraft(if (draft.isEmpty() || draft.endsWith("\n")) command else "\n$command")
    }

    /** Puts an already quoted path into the composer, after a space on the same line. */
    fun placePath(quotedPath: String) {
        val draft = currentDraft()
        insertIntoDraft(if (draft.isEmpty() || draft.last().isWhitespace()) quotedPath else " $quotedPath")
    }

    private fun currentDraft(): String {
        val state = _state.value
        return synchronized(lock) { state.currentSessionId?.let { metas[it]?.draft }.orEmpty() }
    }

    // ----------------------------------------------------------------- search

    fun enterSearch() {
        _state.update { it.copy(search = SearchState()) }
    }

    fun exitSearch() {
        _state.update { it.copy(search = null) }
        // A search going back through the history stops with it; what was read stays.
        val id = _state.value.currentSessionId ?: return
        synchronized(lock) {
            val pipe = pipes[id] ?: return
            if (!pipe.searchingBack) return
            pipe.loading?.cancel()
            pipe.loading = null
            pipe.searchingBack = false
            refreshSession(id)
        }
    }

    /**
     * Matches found later than asked for: by reading further back through the history, after the
     * search had shown all it found in what was read. Each is to be revealed as a step is.
     */
    private val _searchArrivals = MutableSharedFlow<SearchHit>(extraBufferCapacity = 8, onBufferOverflow = BufferOverflow.DROP_OLDEST)
    val searchArrivals: SharedFlow<SearchHit> = _searchArrivals.asSharedFlow()

    /**
     * Re-runs the search over the current session, as a messenger does: from the newest message
     * with a match, going up to older ones. Returns the message to reveal, if any. It covers what
     * is read; up from the oldest message (or with none) reads on back through the history.
     */
    fun setSearchQuery(query: String): SearchHit? {
        val id = _state.value.currentSessionId ?: return null
        val blocks = _state.value.sessions.firstOrNull { it.id == id }?.blocks.orEmpty()
        val hits = TranscriptSearch.hits(blocks, query)
        _state.update { st ->
            st.copy(
                search = (st.search ?: SearchState()).copy(query = query, hits = hits, index = hits.lastIndex.coerceAtLeast(0)),
            )
        }
        return hits.lastOrNull()
    }

    /** After reading back found older messages: the one just above where the search stood is shown. */
    private fun showOlderMatchLocked(hadAny: Boolean) {
        // The search stood on the oldest message it had, kept on it when the search ran again (see
        // rerunSearchLocked), and the messages just read come before it. With none before, the
        // newest of those read is the first one shown.
        showMatchLocked { hits -> if (hadAny) (_state.value.search!!.index - 1).coerceAtLeast(0) else hits.lastIndex }
    }

    /** Shows the message [pick] chooses among the search's, revealed as a step is. */
    private fun showMatchLocked(pick: (List<SearchHit>) -> Int) {
        val search = _state.value.search ?: return
        if (search.hits.isEmpty()) return
        val index = pick(search.hits).coerceIn(search.hits.indices)
        _state.update { st -> st.copy(search = st.search?.copy(index = index)) }
        _searchArrivals.tryEmit(search.hits[index])
    }

    private fun rerunSearchLocked(id: Long, query: String) {
        val blocks = _state.value.sessions.firstOrNull { it.id == id }?.blocks.orEmpty()
        val hits = TranscriptSearch.hits(blocks, query)
        // The match being looked at stays the one looked at, now further down the list.
        _state.update { st ->
            val shown = st.search?.current
            val index = shown?.let { hits.indexOf(it) }?.takeIf { it >= 0 } ?: 0
            st.copy(search = st.search?.copy(hits = hits, index = index))
        }
    }

    /**
     * Down: the next newer message with a match. From the newest, round to the oldest: in a chat
     * with history not read yet, that is read first, and the oldest comes through [searchArrivals].
     */
    fun nextSearchMatch(): SearchHit? {
        val search = _state.value.search ?: return null
        if (search.query.isBlank()) return null
        if (search.index < search.hits.lastIndex) return stepTo(search.index + 1)
        if (readsBack(toStart = true)) return null
        return if (search.hits.isEmpty()) null else stepTo(0)
    }

    /**
     * Up: the next older message with a match. At the oldest one read so far, the search goes on
     * back through the history not read yet, and the message it finds there comes through
     * [searchArrivals]. With nothing older anywhere, round to the newest.
     */
    fun previousSearchMatch(): SearchHit? {
        val search = _state.value.search ?: return null
        if (search.query.isBlank()) return null
        if (search.index > 0 && search.hits.isNotEmpty()) return stepTo(search.index - 1)
        if (readsBack(toStart = false)) return null
        return if (search.hits.isEmpty()) null else stepTo(search.hits.lastIndex)
    }

    /** Starts reading the history back for the search; false when there is none left to read. */
    private fun readsBack(toStart: Boolean): Boolean {
        val id = _state.value.currentSessionId ?: return false
        return synchronized(lock) {
            val pipe = pipes[id] ?: return@synchronized false
            if (pipe.hidden == 0 || !pipe.loaded) return@synchronized false
            searchBackLocked(id, toStart)
            true
        }
    }

    private fun stepTo(index: Int): SearchHit? {
        val search = _state.value.search ?: return null
        if (index !in search.hits.indices) return null
        _state.update { st -> st.copy(search = st.search?.copy(index = index)) }
        return search.hits[index]
    }

    // ------------------------------------------------------- block interaction

    fun toggleBlock(blockId: String) {
        val id = _state.value.currentSessionId ?: return
        synchronized(lock) {
            pipes[id]?.builder?.toggleExpanded(blockId)
            refreshSession(id)
        }
    }

    /** Expands a block without collapsing anything (search navigation). */
    fun revealBlock(blockId: String) {
        val id = _state.value.currentSessionId ?: return
        synchronized(lock) {
            pipes[id]?.builder?.reveal(blockId)
            refreshSession(id)
        }
    }

    // --------------------------------------------------------------- settings

    /**
     * Applies a settings change, keeps every live view consistent with it and
     * persists the result. Bounds are enforced here, once, for every caller.
     */
    fun updateSettings(transform: (AyanaSettings) -> AyanaSettings) {
        synchronized(lock) {
            val before = _state.value.settings
            val after = transform(before).withinBounds()
            if (after == before) return
            _state.update { it.copy(settings = after) }
            if (after.autocompleteEnabled != before.autocompleteEnabled) publishComposerLocked()
            if (after.previewLines != before.previewLines) {
                pipes.values.forEach { it.builder.applyPreviewLines(after.previewLines) }
            }
            if (after.previewLines != before.previewLines || after.rawStream != before.rawStream) {
                for (id in pipes.keys.toList()) refreshSession(id)
            }
            writeLater("settings") { storage.saveSettings(after) }
        }
    }

    private fun AyanaSettings.withinBounds(): AyanaSettings = copy(
        outputFontSizeSp = outputFontSizeSp.coerceIn(10, 22),
        previewLines = previewLines.coerceIn(1, 10),
        bubbleFontSizeSp = bubbleFontSizeSp.coerceIn(12, 24),
        wallpaperDimPct = wallpaperDimPct.coerceIn(0, 90),
        wallpaperBlurDp = wallpaperBlurDp.coerceIn(0, 40),
        longCommandSec = longCommandSec.coerceIn(3, 600),
    )

    // ------------------------------------------------------------ persistence

    /** Persists metadata (names, drafts, pins). Call on pause and before shutdown. */
    fun persistTransientState() {
        val journals = synchronized(lock) {
            persistIndexLocked()
            pipes.values.map { it.journal }
        }
        flushWrites()
        journals.forEach { it.flush() }
    }

    /** Puts [write] in line as the newest of its [kind]; an older one still waiting is dropped. */
    private fun writeLater(kind: String, write: () -> Unit) {
        pendingWrites[kind] = write
        writeSignal.trySend(Unit)
    }

    /** Writes whatever is waiting, now, on the caller's thread. One writer at a time, in order. */
    private fun flushWrites() {
        synchronized(writeGate) {
            for (kind in pendingWrites.keys.toList()) {
                val write = pendingWrites.remove(kind) ?: continue
                runCatching(write).onFailure { AyanaLog.error("store", "could not save $kind", it) }
            }
        }
    }

    /** Stops every shell and closes every journal. */
    fun close() {
        flushWrites()
        synchronized(lock) {
            backends.values.forEach { it.terminate() }
            rawQueues.values.forEach { it.cancel() }
            pipes.values.forEach { it.journal.close() }
        }
    }

    // ------------------------------------------------------------- internals

    private fun createSessionLocked() {
        val settings = _state.value.settings
        val id = nextSessionIdValue++
        metas[id] = SessionMeta(id = id, name = defaultSessionName(pipes.size + 1))
        histories[id] = mutableListOf()
        val journal = storage.journalFor(id)
        pipes[id] = SessionPipe(
            journal = journal,
            parser = StreamParser(),
            builder = TranscriptBuilder(previewLines = settings.previewLines),
        )
        nextCommandSeqs[id] = journal.nextCommandSeq() + 1
        attachEngine(id, settings.shellPath)
        refreshSession(id)
        _state.update { it.copy(currentSessionId = id, search = null) }
        publishComposerLocked()
        persistIndexLocked()
    }

    private fun mutateMeta(id: Long, persist: Boolean = true, transform: (SessionMeta) -> SessionMeta) {
        synchronized(lock) {
            val current = metas[id] ?: return
            metas[id] = transform(current)
            if (persist) persistIndexLocked()
            refreshSession(id)
            publishComposerLocked()
        }
    }

    private fun persistIndexLocked() {
        val items = metas.values.sortedBy { it.id }
        val nextId = maxOf(nextSessionIdValue, (items.maxOfOrNull { it.id } ?: 0L) + 1)
        nextSessionIdValue = nextId
        val index = SessionsIndex(
            items = items,
            nextSessionId = nextId,
            currentSessionId = _state.value.currentSessionId,
            putAway = putAway.toList(),
        )
        writeLater("index") { storage.saveIndex(index) }
    }

    private fun refreshSession(id: Long) {
        if (id in putAway) return
        val pipe = pipes[id] ?: return
        val meta = metas[id] ?: return
        val rawStream = _state.value.settings.rawStream
        val snapshot = pipe.builder.snapshot()
        val view = SessionView(
            id = meta.id,
            name = meta.name,
            pinned = meta.pinned,
            pinnedAt = meta.pinnedAt,
            rawStream = rawStream,
            blocks = snapshot.blocks,
            running = snapshot.running,
            fullScreen = pipe.router?.screen?.takeIf { it.altActive }?.snapshot(),
            directory = pipe.builder.workingDirectory?.let(::abbreviateHome),
            loaded = pipe.loaded,
            hasEarlier = pipe.loaded && pipe.hidden > 0,
            searchingBack = pipe.searchingBack,
        )
        _state.update { st ->
            val sessions = st.sessions.toMutableList()
            val index = sessions.indexOfFirst { it.id == id }
            if (index >= 0) sessions[index] = view else sessions.add(view)
            st.copy(sessions = sessions)
        }
    }

    /**
     * `~` for the shell's home folder, as shells show it in their prompt. Both sides are compared
     * resolved: the shell reports its physical directory (/data/data/...), while the home was handed
     * over through a symlinked path (/data/user/0/...), so a plain prefix check never matched.
     */
    private fun abbreviateHome(path: String): String = shownDirectories.getOrPut(path) {
        val vhome = virtualHome?.trimEnd('/')
        if (vhome != null) {
            val clean = if (path.length > 1) path.trimEnd('/') else path
            when {
                clean == vhome -> "~"
                clean.startsWith("$vhome/") -> "~" + clean.substring(vhome.length)
                else -> clean
            }
        } else {
            val resolved = runCatching { File(path).canonicalPath }.getOrDefault(path)
            when {
                resolved == canonicalHome -> "~"
                resolved.startsWith("$canonicalHome/") -> "~" + resolved.substring(canonicalHome.length)
                else -> resolved
            }
        }
    }



    private fun rebuildAllSessions() {
        for (id in pipes.keys.toList()) refreshSession(id)
        _state.update { st -> st.copy(sessions = st.sessions.filter { it.id in pipes && it.id !in putAway }) }
    }

    private class RestoredSession(
        val meta: SessionMeta,
        val pipe: SessionPipe,
        val history: MutableList<String>,
        val nextSeq: Long,
    )

    private companion object {
        const val INITIAL_ROWS = 24
        /** A shell that ends sooner than this after starting is not started again. */
        const val MIN_SHELL_LIFE_MS = 3_000L
        const val INITIAL_COLS = 80
        const val HISTORY_CAP = 500
        const val SHARED_HISTORY_CAP = 2000
        const val REFRESH_INTERVAL_MS = 100L
        /** How long a file write waits for newer changes of its kind, so a slider drag writes once. */
        const val WRITE_COALESCE_MS = 250L
        const val EVENT_QUEUE_CAPACITY = 16

        /** How many commands of a chat, with their answers, are read when it is opened. */
        const val TAIL_PIECES = 40

        /** How many more are read each time the chat is scrolled to the top of what it shows. */
        const val EARLIER_PIECES = 40

        /** How many at a time while the search reads back through the history. */
        const val SEARCH_PIECES = 200

        /** A last stretch this short is read at once, without showing that the chat is loading. */
        const val READ_AT_ONCE_BYTES = 512L * 1024
    }
}
