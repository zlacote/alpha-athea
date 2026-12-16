package iatheiya.ayana.session

import iatheiya.ayana.core.model.FavoriteCommand
import iatheiya.ayana.core.terminal.TerminalEngine
import iatheiya.ayana.data.AyanaSettings
import iatheiya.ayana.data.CustomKey
import iatheiya.ayana.screen.ScreenSnapshot
import iatheiya.ayana.transcript.BlockView

/** Everything one session shows. Its draft is apart, in [ComposerText], so typing changes nothing here. */
data class SessionView(
    val id: Long,
    val name: String,
    val pinned: Boolean,
    /** When it was pinned: the pinned keep the order they were pinned in, the newest last. */
    val pinnedAt: Long = 0,
    val rawStream: Boolean,
    val blocks: List<BlockView>,
    val running: Boolean,
    /** The screen of a full-screen program while it runs; null otherwise. */
    val fullScreen: ScreenSnapshot? = null,
    /** The shell's working directory with the home folder shown as `~`; null until reported. */
    val directory: String? = null,
    /** False while the chat's history is still being read, when it is first opened. */
    val loaded: Boolean = true,
    /** Earlier history is there to read, above what is shown. */
    val hasEarlier: Boolean = false,
    /** The history is being read back, for the search to find an older match. */
    val searchingBack: Boolean = false,
)

/** One place the search found its words: the block, and which of its matches, counted from its start. */
data class SearchHit(val blockId: String, val occurrence: Int)

/** Search within one session transcript: every match, not only every block that has one. */
data class SearchState(
    val query: String = "",
    val hits: List<SearchHit> = emptyList(),
    val index: Int = 0,
) {
    /** The match being shown; null with none. */
    val current: SearchHit? get() = hits.getOrNull(index)

    /** The blocks with at least one match, in order. */
    val matchBlockIds: List<String> get() = hits.map { it.blockId }.distinct()
}

/** Everything the workspace publishes. Presentation-only flags are not part of it. */
data class WorkspaceState(
    val sessions: List<SessionView> = emptyList(),
    val currentSessionId: Long? = null,
    val favorites: List<FavoriteCommand> = emptyList(),
    val customKeys: List<CustomKey> = emptyList(),
    val settings: AyanaSettings = AyanaSettings(),
    val search: SearchState? = null,
)

/** What the composer shows: the open chat's draft and the command suggested to complete it. */
data class ComposerText(
    val sessionId: Long? = null,
    val draft: String = "",
    val suggestion: String? = null,
)

/** One-shot notifications for the user. */
sealed interface WorkspaceEvent {
    data object ShellStartFailed : WorkspaceEvent

    /** A session's shell ended; [restarted] when a fresh one took its place. */
    data class ShellExited(val exitCode: Int, val restarted: Boolean = false) : WorkspaceEvent
}

/** Creates the terminal backend for a new session. The workspace starts it. */
fun interface EngineFactory {
    fun create(shellPath: String): TerminalEngine
}
