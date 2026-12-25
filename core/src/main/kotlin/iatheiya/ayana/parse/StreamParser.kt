package iatheiya.ayana.parse

import iatheiya.ayana.text.Style
import iatheiya.ayana.text.StyledText
import iatheiya.ayana.text.StyledTextBuilder
import java.nio.ByteBuffer
import java.nio.CharBuffer
import java.nio.charset.CodingErrorAction

/** Semantic events extracted from the raw terminal byte stream. */
sealed interface StreamEvent {
    /** Human-readable text with its colour spans. */
    data class Text(val styled: StyledText) : StreamEvent {
        val value: String get() = styled.text
    }

    /**
     * The last [count] characters already handed over were taken back: a carriage return or a
     * backspace went over a line that an earlier piece of output had already shown (a progress
     * bar redrawing itself).
     */
    data class Rewound(val count: Int) : StreamEvent

    /** The running command finished (OSC 133;D), exit code when reported. */
    data class CommandEnd(val exitCode: Int?) : StreamEvent

    /** The shell's working directory, reported at every prompt (OSC 7). */
    data class WorkingDirectory(val path: String) : StreamEvent
}

/**
 * Incremental washer between the engine and the transcript.
 *
 * Responsibilities:
 *  - stream-decode UTF-8 across chunk boundaries without replacement gaps;
 *  - keep ANSI SGR colours as spans, strip other VT noise;
 *  - apply carriage-return overwrite semantics;
 *  - recognise shell integration marks (OSC 133 C/D[;exit]).
 *
 * Pure Kotlin: no Android dependencies, fully unit-testable.
 */
class StreamParser {

    private enum class State { NORMAL, ESC, CSI, OSC, OSC_ESC, CHARSET }

    private var state = State.NORMAL
    private val csiBuffer = StringBuilder()
    private val oscBuffer = StringBuilder()

    /** The string being read is not an operating system command: only its end matters. */
    private var oscIgnored = false

    private val sgr = SgrState()

    /** Style for printable text; rebuilt only when an SGR sequence changes it. */
    private var cachedStyle: Style? = null

    /** The line being assembled; moves into [pending] at a newline or mark. */
    private val line = StyledTextBuilder()

    /** Finished lines that have not been emitted as a [StreamEvent.Text] yet. */
    private val pending = StyledTextBuilder()

    private val events = ArrayList<StreamEvent>()
    private var cursorAtLineStart = false

    /** Characters of the unfinished line that earlier pieces already handed over. */
    private var shownOfLine = 0

    private val decoder = Charsets.UTF_8.newDecoder()
        .onMalformedInput(CodingErrorAction.REPLACE)
        .onUnmappableCharacter(CodingErrorAction.REPLACE)

    private var carry = ByteArray(0)

    fun feed(chunk: ByteArray): List<StreamEvent> {
        events.clear()
        for (ch in decode(chunk)) step(ch)
        finishLine()
        flushPending()
        return ArrayList(events)
    }

    // ------------------------------------------------------------- decoding

    private fun decode(chunk: ByteArray): String {
        if (chunk.isEmpty()) return ""
        val bytes = if (carry.isEmpty()) chunk else carry + chunk
        val input = ByteBuffer.wrap(bytes)
        val output = CharBuffer.allocate(bytes.size)
        decoder.decode(input, output, false)
        output.flip()
        val text = output.toString()
        carry = ByteArray(input.remaining()).also { input.get(it) }
        return text
    }

    // ------------------------------------------------------------ state machine

    private fun step(ch: Char) {
        when (state) {
            State.ESC -> stepEsc(ch)
            State.CSI -> stepCsi(ch)
            State.OSC -> stepOsc(ch)
            State.OSC_ESC -> stepOscEsc(ch)
            State.CHARSET -> state = State.NORMAL
            State.NORMAL -> stepNormal(ch)
        }
    }

    private fun stepEsc(ch: Char) {
        when (ch) {
            '[' -> {
                csiBuffer.setLength(0)
                state = State.CSI
            }
            ']' -> {
                oscBuffer.setLength(0)
                oscIgnored = false
                state = State.OSC
            }
            // Other strings (a question about a key code, a picture) end the same way and say
            // nothing to a chat.
            'P', '_', '^', 'X' -> {
                oscBuffer.setLength(0)
                oscIgnored = true
                state = State.OSC
            }
            '(', ')' -> state = State.CHARSET
            else -> state = State.NORMAL
        }
    }

    private fun stepCsi(ch: Char) {
        when {
            ch in '0'..'?' || ch in ' '..'/' -> csiBuffer.append(ch)
            ch == 'm' -> {
                sgr.applySgr(csiBuffer.toString())
                cachedStyle = null
                state = State.NORMAL
            }
            else -> state = State.NORMAL // any other CSI is stripped
        }
    }

    private fun stepOsc(ch: Char) {
        when (ch) {
            BEL -> {
                state = State.NORMAL
                handleOsc(oscBuffer.toString())
            }
            ESC -> state = State.OSC_ESC
            else -> if (!oscIgnored) oscBuffer.append(ch)
        }
    }

    private fun stepOscEsc(ch: Char) {
        // An escape that does not end the string breaks it off and begins its own sequence: a
        // string never closed must not take the end of its command with it.
        if (ch != '\\') return stepEsc(ch)
        state = State.NORMAL
        handleOsc(oscBuffer.toString())
    }

    private fun stepNormal(ch: Char) {
        when (ch) {
            ESC -> state = State.ESC
            '\n' -> {
                line.append('\n', currentStyle())
                pending.absorb(line)
                cursorAtLineStart = false
                shownOfLine = 0
            }
            '\r' -> cursorAtLineStart = true
            '\b' -> {
                cursorAtLineStart = false
                if (line.length > 0) line.removeLast() else rewind(1)
            }
            '\t' -> line.append('\t', currentStyle())
            else -> if (ch >= ' ') {
                if (cursorAtLineStart) {
                    line.clear()
                    rewind(shownOfLine)
                    cursorAtLineStart = false
                }
                line.append(ch, currentStyle())
            }
        }
    }

    // ------------------------------------------------------------------ marks

    private fun handleOsc(payload: String) {
        if (oscIgnored) return
        if (payload.startsWith("7;")) {
            directoryFrom(payload.substring(2))?.let { events.add(StreamEvent.WorkingDirectory(it)) }
            return
        }
        val parts = payload.split(';')
        if (parts.firstOrNull()?.toIntOrNull() != 133) return
        finishLine()
        flushPending()
        // What follows a mark belongs to another block: nothing before it is taken back.
        shownOfLine = 0
        when (parts.getOrNull(1)) {
            "D" -> events.add(StreamEvent.CommandEnd(parts.getOrNull(2)?.toIntOrNull()))
            // "A" and "B" mark the prompt and "C" the start of output: an output block opens with
            // its first text instead, and a command that prints nothing keeps its code anyway.
            else -> Unit
        }
    }

    /** A plain path, or the path of a `file://host/path` URL as other shells send it. */
    private fun directoryFrom(value: String): String? {
        val path = if (value.startsWith("file://")) {
            value.removePrefix("file://").let { rest -> rest.substring(rest.indexOf('/').coerceAtLeast(0)) }
        } else {
            value
        }
        return path.takeIf { it.startsWith("/") }
    }

    // ---------------------------------------------------------------- helpers

    /** The chat projection of the current attributes. Reverse video swaps the two colours. */
    private fun currentStyle(): Style =
        cachedStyle ?: Style(
            foreground = if (sgr.reverse) sgr.background ?: REVERSE_FOREGROUND else sgr.foreground,
            background = if (sgr.reverse) sgr.foreground ?: REVERSE_BACKGROUND else sgr.background,
            bold = sgr.bold,
            dim = sgr.dim,
            italic = sgr.italic,
            underline = sgr.underline,
            strikethrough = sgr.strikethrough,
        ).also { cachedStyle = it }

    /** Takes back [count] characters of the line that earlier pieces already handed over. */
    private fun rewind(count: Int) {
        if (count <= 0 || shownOfLine <= 0) return
        val taken = minOf(count, shownOfLine)
        // Text gathered before this point in the same piece goes first, so the order holds.
        finishLine()
        flushPending()
        events.add(StreamEvent.Rewound(taken))
        shownOfLine -= taken
    }

    private fun finishLine() {
        // An unfinished line is handed over as it is now; a later piece may still go back over it.
        shownOfLine += line.length
        pending.absorb(line)
    }

    private fun flushPending() {
        if (pending.length == 0) return
        events.add(StreamEvent.Text(pending.build()))
        pending.clear()
    }

    private companion object {
        const val ESC = '\u001B'
        const val BEL = '\u0007'
        val REVERSE_FOREGROUND = iatheiya.ayana.text.Rgb(0xFF000000)
        val REVERSE_BACKGROUND = iatheiya.ayana.text.Rgb(0xFFCCCCCC)
    }
}
