package iatheiya.ayana.screen

import java.io.ByteArrayOutputStream

/**
 * Splits shell output between the chat and a full-screen program. Output goes to the chat until
 * a program switches to the alternate screen (as editors, pagers and monitors do); from there to
 * its end the bytes draw the program's [screen] instead. Only the switch is looked for while the
 * chat has the output, so ordinary output costs a byte scan and is never drawn into a grid.
 */
class FullScreenRouter(val screen: TerminalScreen) {

    /** The end of the last piece, held back because it may be the start of a switch. */
    private var held = ByteArray(0)

    /** Draws what belongs to the program and returns what belongs to the chat (possibly empty). */
    fun route(bytes: ByteArray): ByteArray {
        var input = if (held.isEmpty()) bytes else held + bytes
        held = ByteArray(0)
        val chat = ByteArrayOutputStream()
        while (input.isNotEmpty()) {
            if (!screen.altActive) {
                val enter = indexOfAny(input, ENTER)
                if (enter < 0) {
                    val keep = partialTail(input, ENTER)
                    chat.write(input, 0, input.size - keep)
                    held = input.copyOfRange(input.size - keep, input.size)
                    break
                }
                chat.write(input, 0, enter)
                input = input.copyOfRange(enter, input.size)
            }
            // The program has the screen: everything up to and including its switch back is its.
            val leave = indexOfAny(input, LEAVE)
            if (leave < 0) {
                val keep = partialTail(input, LEAVE)
                screen.feed(input.copyOfRange(0, input.size - keep))
                held = input.copyOfRange(input.size - keep, input.size)
                break
            }
            val end = leave + LEAVE.first { startsWith(input, leave, it) }.size
            screen.feed(input.copyOfRange(0, end))
            input = input.copyOfRange(end, input.size)
        }
        return chat.toByteArray()
    }

    private fun indexOfAny(input: ByteArray, needles: List<ByteArray>): Int {
        for (i in input.indices) {
            if (input[i] != ESC) continue
            if (needles.any { startsWith(input, i, it) }) return i
        }
        return -1
    }

    /** How many bytes at the end could begin one of [needles]; they wait for the next piece. */
    private fun partialTail(input: ByteArray, needles: List<ByteArray>): Int {
        val longest = needles.maxOf { it.size } - 1
        for (keep in minOf(longest, input.size) downTo 1) {
            val from = input.size - keep
            if (input[from] != ESC) continue
            if (needles.any { it.size > keep && (0 until keep).all { k -> it[k] == input[from + k] } }) return keep
        }
        return 0
    }

    private fun startsWith(input: ByteArray, at: Int, needle: ByteArray): Boolean {
        if (at + needle.size > input.size) return false
        for (k in needle.indices) if (input[at + k] != needle[k]) return false
        return true
    }

    private companion object {
        const val ESC: Byte = 0x1b
        val ENTER = listOf("\u001b[?1049h", "\u001b[?1047h", "\u001b[?47h").map { it.toByteArray() }
        val LEAVE = listOf("\u001b[?1049l", "\u001b[?1047l", "\u001b[?47l").map { it.toByteArray() }
    }
}
