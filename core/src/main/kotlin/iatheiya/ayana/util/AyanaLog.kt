package iatheiya.ayana.util

import java.time.LocalTime
import java.time.format.DateTimeFormatter

/** Receives every log line. The Android app forwards them to logcat. */
fun interface LogSink {
    fun write(isError: Boolean, tag: String, message: String, error: Throwable?)
}

/**
 * In-memory diagnostic ring buffer. Everything around the shell pipeline
 * (spawn, write, read, parse, journal) reports here, so failures can be
 * exported from Settings and inspected instead of being guessed at.
 */
object AyanaLog {

    private const val CAPACITY = 600
    private val lines = ArrayDeque<Line>()
    private val lock = Any()
    private val clock = DateTimeFormatter.ofPattern("HH:mm:ss.SSS")

    @Volatile
    var sink: LogSink? = null

    fun log(tag: String, message: String) {
        enqueue(tag, readable(message))
        sink?.write(isError = false, tag = tag, message = message, error = null)
    }

    fun error(tag: String, message: String, error: Throwable? = null) {
        val cause = error?.let { " (${it::class.java.simpleName}${it.message?.let { m -> ": $m" } ?: ""})" } ?: ""
        enqueue(tag, "ERROR " + readable(message) + cause)
        sink?.write(isError = true, tag = tag, message = message, error = error)
    }

    /**
     * One line per event: the time, a padded tag so the messages line up, and the message. The
     * same message again right after itself is not written twice: the line already there counts it.
     */
    private fun enqueue(tag: String, message: String) = synchronized(lock) {
        val time = LocalTime.now().format(clock)
        val last = lines.lastOrNull()
        if (last != null && last.tag == tag && last.message == message) {
            lines[lines.lastIndex] = last.copy(time = time, count = last.count + 1)
            return@synchronized
        }
        lines.addLast(Line(time, tag, message, 1))
        while (lines.size > CAPACITY) lines.removeFirst()
    }

    fun dump(): String = synchronized(lock) {
        lines.joinToString("\n") { line ->
            val repeat = if (line.count > 1) "  (x${line.count})" else ""
            "${line.time}  ${line.tag.padEnd(TAG_WIDTH)}  ${line.message}$repeat"
        }
    }

    fun clear() = synchronized(lock) { lines.clear() }

    private data class Line(val time: String, val tag: String, val message: String, val count: Int)

    /** Control characters (escape sequences from the shell, line breaks) shown as text, not obeyed. */
    private fun readable(message: String): String = buildString(message.length) {
        for (c in message) {
            when {
                c == '\n' -> append("\\n")
                c == '\r' -> append("\\r")
                c == '\t' -> append("\\t")
                c == '\u001b' -> append("ESC")
                c < ' ' || c == '\u007f' -> append("^").append(((c.code + 64) and 0x7f).toChar())
                else -> append(c)
            }
        }
    }

    private const val TAG_WIDTH = 8
}
