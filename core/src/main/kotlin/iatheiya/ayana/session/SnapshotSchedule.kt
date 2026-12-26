package iatheiya.ayana.session

import iatheiya.ayana.core.terminal.SessionSnapshots
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withTimeoutOrNull

/**
 * When to take a snapshot: by what is going on, not by the clock. Work that goes on is saved every
 * few minutes; work that took a while, as soon as it is done; and whatever has been done since the
 * last one, when the app leaves the screen, as that is when Android may end it. With nothing done,
 * nothing is saved.
 */
class SnapshotSchedule(
    /** Takes one now, or, told true, only if anything has run since the last. */
    private val take: (ifUsed: Boolean) -> SessionSnapshots.Result,
    scope: CoroutineScope,
    dispatcher: CoroutineDispatcher,
    /** Whether a command runs in any chat. */
    private val working: () -> Boolean,
    /** How long to leave the last snapshot alone: until what comes back from it is back. */
    startAfterMs: Long,
    private val now: () -> Long = { System.nanoTime() / 1_000_000L },
) {
    /** Something was sent to a shell or came from it since the last snapshot. */
    @Volatile private var used = false

    /** Asked for, with how long to wait first. */
    private val asked = Channel<Long>(Channel.UNLIMITED)

    init {
        scope.launch(dispatcher) {
            delay(startAfterMs)
            while (isActive) {
                val first = withTimeoutOrNull(WORK_PERIOD_MS) { asked.receive() }
                if (first == null && !working()) continue
                // Asked again meanwhile, it is at the earliest of the moments wanted: the app may
                // leave the screen in the pause after a command, and one command after another
                // must not put it off.
                var left = first ?: 0L
                while (left > 0L) {
                    val from = now()
                    val sooner = withTimeoutOrNull(left) { asked.receive() } ?: break
                    left = minOf(left - (now() - from), sooner)
                }
                // One snapshot answers everything asked until now.
                while (asked.tryReceive().isSuccess) Unit
                save()
            }
        }
    }

    fun used() {
        used = true
    }

    /** A command has ended after [tookMs]. */
    fun ended(tookMs: Long) {
        // A moment later, when the shell and what the command left running have settled.
        if (tookMs >= WORTH_SAVING_MS) asked.trySend(SETTLE_MS)
    }

    /** The app has left the screen. */
    fun left() {
        asked.trySend(0L)
    }

    private fun save() {
        val wasUsed = used
        used = false
        // A shell that was only told `cd` has used no time anyone could measure, so whether to save
        // is known here; what runs without a word is known there.
        if (take(!wasUsed) == SessionSnapshots.Result.Failed && wasUsed) used = true
    }

    private companion object {
        const val WORK_PERIOD_MS = 5 * 60_000L

        /** A command shorter than this is typed again sooner than it is missed. */
        const val WORTH_SAVING_MS = 30_000L
        const val SETTLE_MS = 2_000L
    }
}
