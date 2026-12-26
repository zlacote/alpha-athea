package iatheiya.ayana.core.terminal

/**
 * Saved states of the programs running in the chats' shells: Android ends them all together with the
 * app whenever it wants memory, and from the last saved state they go on at the next start.
 */
interface SessionSnapshots {

    sealed interface Result {
        /** It takes [bytes] of storage. */
        data class Saved(val bytes: Long) : Result

        /** Nothing has run since the last one, which is still good. */
        data object Same : Result

        /** The user has switched them off. */
        data object Off : Result

        data object Failed : Result
    }

    /** The chats whose programs the last snapshot can bring back. */
    fun savedSessions(): Set<Long>

    /** Takes one now, or, [ifUsed], only if anything has run since the last. Programs stand still meanwhile. */
    fun save(ifUsed: Boolean): Result
}
