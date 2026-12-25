package iatheiya.ayana.core.terminal

/**
 * Saved states of the programs running in the chats' shells: Android ends them all together with the
 * app whenever it wants memory, and from the last saved state they go on at the next start.
 */
interface SessionSnapshots {

    enum class Result {
        Saved,

        /** Nothing has run since the last one, which is still good. */
        Same,

        /** The user has switched them off. */
        Off,

        Failed,
    }

    /** The chats whose programs the last snapshot can bring back. */
    fun savedSessions(): Set<Long>

    /** Takes one now, or, [ifUsed], only if anything has run since the last. Programs stand still meanwhile. */
    fun save(ifUsed: Boolean): Result
}
