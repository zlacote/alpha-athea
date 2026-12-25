package iatheiya.ayana.screen

import java.io.ByteArrayOutputStream

/**
 * Splits shell output between the chat and a full-screen program. Output goes to the chat until
 * a program switches to the alternate screen (as editors, pagers and monitors do); from there to
 * its end the bytes draw the program's [screen] instead. While the chat has the output only the
 * escape sequences in it are looked at, so ordinary output costs a byte scan and is never drawn
 * into a grid.
 */
class FullScreenRouter(val screen: TerminalScreen) {

    /** The end of the last piece, held back because it is the start of a sequence. */
    private var held = ByteArray(0)

    /** Draws what belongs to the program and returns what belongs to the chat (possibly empty). */
    fun route(bytes: ByteArray): ByteArray {
        val input = if (held.isEmpty()) bytes else held + bytes
        held = NOTHING
        val chat = ByteArrayOutputStream()
        var at = 0
        while (at < input.size) {
            if (!screen.altActive) {
                val from = at
                at = scanChat(input, from)
                // Nothing but chat, as nearly always: handed on as it came.
                if (from == 0 && at == input.size && chat.size() == 0) return input
                chat.write(input, from, at - from)
                if (!screen.altActive) {
                    held = input.copyOfRange(at, input.size)
                    break
                }
                at = sequenceEnd(input, at)
            }
            // The program has the screen: everything up to and including its switch back is its.
            at = screen.feedProgram(input, at)
            screen.endMark?.let {
                chat.write(it.toByteArray())
                screen.endMark = null
            }
        }
        return chat.toByteArray()
    }

    /**
     * Goes over chat output from [from] and stops at the sequence that gives a program the screen
     * (which the screen has then been told of), at one still to be completed, or at the end. What a
     * program asks and sets before it takes the screen is passed on too: nano turns its paste marks
     * on first, and others ask for the colours and wait for the answer. It stays in the chat's
     * output as well, where it shows as nothing.
     */
    private fun scanChat(input: ByteArray, from: Int): Int {
        var at = from
        while (at < input.size) {
            if (input[at] != ESC) {
                at++
                continue
            }
            val end = sequenceEnd(input, at)
            // Only a short one waits for its end: a long one is a string, and none of this one's.
            if (end < 0) return if (input.size - at < LONGEST_HELD) at else input.size
            if (concernsScreen(input, at, end)) {
                screen.feedSequence(input, at, end)
                if (screen.altActive) return at
            }
            at = end
        }
        return at
    }

    /** Where the sequence that starts at [at] ends; -1 when the rest of it is still to come. */
    private fun sequenceEnd(input: ByteArray, at: Int): Int {
        if (at + 1 >= input.size) return -1
        when (input[at + 1].toInt().toChar()) {
            '[' -> {
                for (k in at + 2 until input.size) if (input[k] !in PARAMETERS) return k + 1
                return -1
            }
            ']', 'P', '_', '^', 'X' -> {
                for (k in at + 2 until input.size) {
                    if (input[k] == BEL) return k + 1
                    if (input[k] == ESC) return if (k + 1 < input.size) k + 2 else -1
                }
                return -1
            }
            else -> return at + 2
        }
    }

    /** Whether it is a private mode, or one of the questions the screen answers. */
    private fun concernsScreen(input: ByteArray, at: Int, end: Int): Boolean {
        val kind = input[at + 1].toInt().toChar()
        // A command that ends in a question mark asks for a colour.
        if (kind == ']') return input[end - if (input[end - 1] == BEL) 2 else 3] == '?'.code.toByte()
        // So does one that names a setting or a key code (`ESC P $ q`, `ESC P + q`).
        if (kind == 'P') return end - at > 4 && input[at + 3] == 'q'.code.toByte()
        if (kind != '[' || end - at < 3) return false
        val first = input[at + 2].toInt().toChar()
        return when (input[end - 1].toInt().toChar()) {
            'h', 'l' -> first == '?'
            'c', 'n' -> true
            'p' -> input[end - 2] == '$'.code.toByte()
            'q' -> first == '>'
            else -> false
        }
    }

    private companion object {
        const val ESC: Byte = 0x1b
        const val BEL: Byte = 0x07
        val NOTHING = ByteArray(0)

        /** The bytes a control sequence is made of before its last one. */
        val PARAMETERS = 0x20.toByte()..0x3F.toByte()

        /** A sequence that is not whole is waited for up to this length. */
        const val LONGEST_HELD = 64
    }
}
