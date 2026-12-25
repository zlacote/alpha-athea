package iatheiya.ayana.session

/**
 * Whether a full-screen program is at work or waits for the user. No program says so in one common
 * way, but they all show it alike: what works keeps drawing without being touched (a spinner, a
 * progress bar, text that is being written), and what waits stands still, save for a blinking cursor
 * or a clock. So a program works while what it shows changes by itself, again and again without a
 * longer pause; what it draws in answer to a key or a tap does not count.
 */
internal class ProgramActivity {
    private var since = 0L
    private var last = NEVER
    private var touched = NEVER

    /** Whether the program was at work when last looked at. */
    var working = false
        private set

    /** What the program shows has changed. */
    fun drawn(now: Long) {
        if (!working && (now - last > PAUSE_MS || now - touched < ANSWER_MS)) since = now
        last = now
        look(now)
    }

    /** The user did something the program may answer by drawing. */
    fun touched(now: Long) {
        touched = now
    }

    /** Brings [working] up to date, and says when to look again; null when nothing changes by itself. */
    fun look(now: Long): Long? {
        working = now - last < REST_MS && (working || last - since >= STEADY_MS)
        return if (working) last + REST_MS else null
    }

    private companion object {
        const val NEVER = -1_000_000L

        /** Changes further apart than this are single ones: a clock, a blinking cursor. */
        const val PAUSE_MS = 400L

        /** How long it has to go on to count as work. */
        const val STEADY_MS = 900L

        /** Work is over when nothing has changed for this long. */
        const val REST_MS = 1_500L

        /** How long what is drawn may still be the answer to a key. */
        const val ANSWER_MS = 700L
    }
}
