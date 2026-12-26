package iatheiya.ayana.session

import iatheiya.ayana.core.journal.JournalEvent
import iatheiya.ayana.core.journal.SessionJournal
import iatheiya.ayana.parse.StreamParser
import iatheiya.ayana.screen.FullScreenRouter
import iatheiya.ayana.screen.ScreenSnapshot
import iatheiya.ayana.transcript.TranscriptBuilder
import kotlinx.coroutines.Job
import kotlinx.coroutines.flow.MutableStateFlow

/**
 * One chat's way from its shell to the screen: the journal that keeps everything, the parser
 * that reads the shell's bytes, and the transcript built from them. It also knows how much of the
 * chat's history is shown, and where in the journal the rest lies. [Workspace] owns it and
 * guards it with its lock.
 */
internal class SessionPipe(
    val journal: SessionJournal,
    val parser: StreamParser,
    var builder: TranscriptBuilder,
) {
    /** Sends a full-screen program's output to its screen; null while the session has no shell. */
    var router: FullScreenRouter? = null

    /** Counts what came from the shell. */
    @Volatile var heard = 0

    /** What the screen shows of the program that has it now, and the program as the UI sees it. */
    var frames: MutableStateFlow<ScreenSnapshot>? = null
    var program: ProgramScreen? = null

    /** Whether the program is at work (see [ProgramActivity]), as last shown, and who looks again later. */
    var activity = ProgramActivity()
    var programWorking = false
    var workingLook: Job? = null

    /**
     * Where the stretches of the chat's history start in its journal, oldest first: one at the
     * last clear (or the start), then one at every command after it.
     */
    var pieces: LongArray = longArrayOf(0L)

    /** How many of [pieces], from the oldest, are not shown yet. */
    var hidden: Int = 0

    /** Whether the last stretch of the history has been read; a new chat has nothing to read. */
    var loaded: Boolean = true

    /** The history being read in the background, if any. */
    var loading: Job? = null

    /** Whether that reading goes on back, stretch after stretch, until the search finds an older match. */
    var searchingBack: Boolean = false

    /** The number of a command sent whose end the shell has not reported yet, if there is one. */
    var commandOpen: Long? = null

    /** When it was sent. */
    var commandSince: Long = 0L

    /** Whether there is one, once it has lasted long enough to show: most commands end before anyone could see. */
    var commandShown: Boolean = false

    /**
     * How many bare Enters the waiting shell got and has not answered yet. It answers each with a
     * prompt, which must not be taken for the end of a command sent right after.
     */
    var promptsDue: Int = 0

    companion object {
        /**
         * A saved chat, not read yet: only its commands are gone over, the output skipped unread,
         * and each is handed to [onCommand]. What it shows is read when it is opened, and then
         * only its last stretch.
         */
        fun unread(
            journal: SessionJournal,
            previewLines: Int,
            onCommand: (JournalEvent.CommandSubmitted) -> Unit,
        ): SessionPipe {
            var floor = 0L
            val starts = ArrayList<Long>()
            // Whether the answer to the command before had ended. A command typed while the one
            // before still ran is no place to cut: that answer goes on after it, in the same
            // colours and with its exit code still to come. Such a command stays in the stretch
            // with the one before.
            // Journals written before answers' ends were marked are cut at every command.
            var settled = true
            var marked = false
            journal.skim { mark ->
                when (val event = mark.event) {
                    is JournalEvent.CommandSubmitted -> {
                        onCommand(event)
                        if (settled || !marked) starts += mark.start
                        settled = false
                    }
                    is JournalEvent.CommandFinished -> settled = true
                    is JournalEvent.AnswerEnded -> {
                        settled = true
                        marked = true
                    }
                    // Nothing before a clear is ever shown again.
                    is JournalEvent.ScreenCleared -> {
                        floor = mark.end
                        starts.clear()
                    }
                    else -> Unit
                }
            }
            return SessionPipe(journal, StreamParser(), TranscriptBuilder(previewLines = previewLines)).apply {
                pieces = (listOf(floor) + starts).distinct().toLongArray()
                loaded = false
            }
        }
    }
}
