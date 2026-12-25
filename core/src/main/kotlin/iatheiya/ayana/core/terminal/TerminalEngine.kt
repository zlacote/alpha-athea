package iatheiya.ayana.core.terminal

import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow

/** Events produced by a running terminal backend. */
sealed interface EngineEvent {
    /** Raw bytes read from the process output. */
    data class Output(val data: ByteArray) : EngineEvent

    /**
     * Process terminated. [exitCode] follows shell conventions:
     * non-negative = exit code, negative = killed by signal N.
     */
    data class Exited(val exitCode: Int) : EngineEvent
}

/**
 * Fundamental boundary between the Ayana UI and any terminal backend.
 * The UI depends only on this interface; concrete engines are replaceable
 * without touching a single screen.
 */
interface TerminalEngine {
    val events: SharedFlow<EngineEvent>
    val isAlive: StateFlow<Boolean>

    /**
     * True when the backend marks where each command ends (the built-in shell does). A backend
     * that cannot, such as a remote shell over SSH, ends the output of a command when the next
     * one is submitted.
     */
    val reportsCommandEnds: Boolean get() = true

    /**
     * True while what runs in it reads whole lines, as a prompt or a yes-or-no question does: keys
     * that are not text (the arrows, Escape) mean nothing to it and would only end up in the line.
     * False while it reads every key. Null when the backend cannot tell.
     */
    val readsLines: Boolean? get() = null

    /** Spawns the backend process. Returns false if it could not be started. */
    fun start(initialRows: Int, initialCols: Int): Boolean

    fun write(data: ByteArray)

    fun resize(rows: Int, cols: Int)

    /**
     * The arguments of each program that has the terminal now (several when they work together, as
     * git and its pager do), the newest first. Empty when the backend cannot tell.
     */
    fun foregroundPrograms(): List<List<String>> = emptyList()

    /** Forcefully stops the backend process. */
    fun terminate()
}
