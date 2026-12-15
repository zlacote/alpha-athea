package iatheiya.ayana.core.journal

import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable

/**
 * Everything that ever happened in a session, in order. The journal is
 * the single source of truth: block views and the raw stream are pure
 * projections replayed from these events.
 */
@Serializable
sealed class JournalEvent {

    /** A command submitted from the editor. [seq] is unique per session. */
    @Serializable
    @SerialName("cmd")
    data class CommandSubmitted(
        val seq: Long,
        val text: String,
        val timestampMs: Long,
    ) : JournalEvent()

    /**
     * Raw bytes as they arrived from the engine. Stored verbatim (no
     * base64, no escaping) so parser improvements apply retroactively on
     * replay at zero encoding cost.
     */
    @Serializable
    @SerialName("out")
    data class OutputArrived(
        val bytes: ByteArray,
    ) : JournalEvent() {
        override fun equals(other: Any?): Boolean =
            other is OutputArrived && bytes.contentEquals(other.bytes)

        override fun hashCode(): Int = bytes.contentHashCode()
    }

    /** A real command boundary reported by a shell integration mark. */
    @Serializable
    @SerialName("fin")
    data class CommandFinished(
        val exitCode: Int?,
    ) : JournalEvent()

    /**
     * The user cleared the screen. Replay drops everything shown before it; the earlier
     * events stay in the journal.
     */
    /**
     * The answer to the last command ended, as the shell reported. Shows nothing: it marks where the
     * history can be cut into stretches without parting an answer from its command.
     */
    @Serializable
    @SerialName("end")
    object AnswerEnded : JournalEvent()

    @Serializable
    @SerialName("clr")
    data class ScreenCleared(
        val timestampMs: Long,
    ) : JournalEvent()
}
