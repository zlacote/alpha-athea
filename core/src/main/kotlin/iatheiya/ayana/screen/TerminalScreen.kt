package iatheiya.ayana.screen

import iatheiya.ayana.parse.SgrState
import java.io.ByteArrayOutputStream
import java.util.Base64

/**
 * The screen a program draws over the whole terminal, such as vim, top or less. The shell output
 * is shown as a transcript; while a program uses the alternate screen, its grid is shown instead.
 *
 * It is a small terminal of the xterm kind, which is what the shell says it is (TERM is
 * xterm-256color): the parts of xterm that such programs rely on are here, and the questions they
 * ask are answered (see [takeReplies]). What it does not know it swallows whole, so that no piece
 * of a sequence is ever shown as text. A finger is the program's mouse: see [press], [pointer] and [scroll].
 */
class TerminalScreen(rows: Int, cols: Int, private val clock: () -> Long = { System.nanoTime() / 1_000_000 }) {

    private var rowCount = rows.coerceAtLeast(1)
    private var colCount = cols.coerceAtLeast(1)
    private var grid = Array(rowCount) { Line(colCount) }
    private var mainGrid: Array<Line>? = null
    private var mainCursor = Cursor()
    private var savedCursor = Cursor()

    private var cursorRow = 0
    private var cursorCol = 0

    /** The last column is written and the next character opens a new line, not before it comes. */
    private var wrapPending = false
    private var scrollTop = 0
    private var scrollBottom = rowCount - 1
    private var tabStops = defaultTabs(colCount)

    private val sgr = SgrState()
    private var pen = CellStyle.DEFAULT
    private var lastCode = 0

    /** Which of the four character sets are the line-drawing one, and which of the first two is in use. */
    private val lineDrawing = BooleanArray(4)
    private var charset = 0

    private var autowrap = true
    private var originMode = false
    private var insertMode = false
    private var cursorVisible = true
    private var cursorShape = CursorShape.BLOCK

    private val replies = ByteArrayOutputStream()

    /** What the screen shows while the program draws its next frame; null when it is not at it. */
    private var heldFrame: ScreenSnapshot? = null
    private var heldSince = 0L
    private var lastSnapshot: ScreenSnapshot? = null

    /** True while a program uses the alternate screen. */
    @Volatile
    var altActive = false
        private set

    /** Whether the cursor is hidden: a program that lets one choose with the arrows hides it. */
    @get:Synchronized
    val cursorHidden: Boolean get() = !cursorVisible

    /** The program wants the arrows, Home and End in their other form (see [keyBytes]). */
    @Volatile
    var applicationCursorKeys = false
        private set

    /** The program tells pasted text from typed text by the marks around it. */
    @Volatile
    var bracketedPaste = false
        private set

    /** Which movements of the mouse the program wants to hear of (its mode's number); 0 for none. */
    private var mouse = 0

    /** The form it wants them in, by its mode's number; 0 for the oldest one. */
    private var mouseForm = 0

    /** Without a mouse, turning its wheel presses the arrows: a pager can be read by dragging it. */
    private var wheelIsArrows = true

    /** The program says itself that it is at work (as a progress bar in the taskbar would show). */
    @Volatile
    var reportsWork = false
        private set

    /**
     * The shell's own mark for a command that ended, found while a program had the screen: the
     * program is gone without having given the screen back (it was killed, say). The one who feeds
     * this screen passes the mark on to the chat it was meant for.
     */
    internal var endMark: String? = null

    /** What the program has put on the clipboard; whoever feeds this screen takes it from here. */
    internal var copied: String? = null

    /** Called from the output worker; the UI reads the screen through [snapshot] on another thread. */
    @Synchronized
    fun feed(bytes: ByteArray) {
        for (byte in bytes) decode(byte.toInt() and 0xFF)
    }

    /**
     * Draws [bytes] from [from] on for as long as the program has the alternate screen. Returns
     * where it gave it back, or the size of [bytes]: the rest belongs to the chat.
     */
    @Synchronized
    internal fun feedProgram(bytes: ByteArray, from: Int): Int {
        var at = from
        while (at < bytes.size) {
            decode(bytes[at++].toInt() and 0xFF)
            if (!altActive && parsing == Parsing.TEXT) break
        }
        return at
    }

    /** Tells the screen of one whole sequence that a program sent before it took the screen. */
    @Synchronized
    internal fun feedSequence(bytes: ByteArray, from: Int, to: Int) {
        for (at in from until to) decode(bytes[at].toInt() and 0xFF)
    }

    /** The answers to what the program asked, to be sent to it as if they were typed; null for none. */
    @Synchronized
    fun takeReplies(): ByteArray? {
        if (replies.size() == 0) return null
        return replies.toByteArray().also { replies.reset() }
    }

    /** The bytes of a key as the program wants them: the cursor keys have two forms. */
    fun keyBytes(sequence: String): String {
        val cursorKey = sequence.length == 3 && sequence.startsWith("\u001B[") && sequence[2] in CURSOR_KEYS
        return if (applicationCursorKeys && cursorKey) "\u001BO" + sequence[2] else sequence
    }

    /** The bytes of a click with a button on a cell; null when the program does not want them. */
    @Synchronized
    fun press(button: MouseButton, row: Int, col: Int): ByteArray? {
        val down = pointer(PointerMove.DOWN, button, row, col) ?: return null
        return down + (pointer(PointerMove.UP, button, row, col) ?: return down)
    }

    /**
     * The bytes of one movement of a mouse: a button goes down on a cell, is moved over another
     * while held, or is let go. Null for what the program does not want to hear of.
     */
    @Synchronized
    fun pointer(move: PointerMove, button: MouseButton, row: Int, col: Int): ByteArray? {
        if (!altActive || mouse == 0) return null
        return when (move) {
            PointerMove.DOWN -> mouseEvent(button.code, row, col, released = false)
            PointerMove.UP -> if (mouse == 9) null else mouseEvent(button.code, row, col, released = true)
            PointerMove.HELD -> if (mouse < 1002) null else mouseEvent(button.code + MOVED, row, col, released = false)
        }
    }

    /**
     * The bytes that move the text of the program by [lines], towards its end if positive, with a
     * finger on a cell: turns of the mouse wheel, or the arrows in a program without a mouse.
     */
    @Synchronized
    fun scroll(row: Int, col: Int, lines: Int): ByteArray? {
        if (!altActive || lines == 0) return null
        val back = lines < 0
        val one: ByteArray
        val times: Int
        if (mouse == 0) {
            if (!wheelIsArrows) return null
            one = keyBytes(if (back) "\u001B[A" else "\u001B[B").toByteArray()
            times = kotlin.math.abs(lines)
        } else {
            // What is left of a turn counts for the next one the same way.
            if (back != wheelRest < 0) wheelRest = 0
            wheelRest += lines
            times = kotlin.math.abs(wheelRest / LINES_A_TURN)
            wheelRest %= LINES_A_TURN
            one = mouseEvent(if (back) WHEEL_UP else WHEEL_DOWN, row, col, released = false).takeIf { mouse > 9 } ?: return null
        }
        if (times == 0) return null
        val out = ByteArrayOutputStream()
        repeat(times.coerceAtMost(rowCount)) { out.write(one) }
        return out.toByteArray()
    }

    /** Lines the finger has moved that make no whole turn of the wheel yet. */
    private var wheelRest = 0

    private fun mouseEvent(button: Int, row: Int, col: Int, released: Boolean): ByteArray? {
        val x = col.coerceIn(0, colCount - 1) + 1
        val y = row.coerceIn(0, rowCount - 1) + 1
        // Only the newer forms can say which button was let go.
        val code = if (released && mouseForm != 1006) BUTTON_NONE else button
        return when (mouseForm) {
            1006 -> "\u001B[<$code;$x;$y${if (released) 'm' else 'M'}".toByteArray()
            1015 -> "\u001B[${code + 32};$x;${y}M".toByteArray()
            1005 -> ("\u001B[M" + (code + 32).toChar() + (x + 32).toChar() + (y + 32).toChar()).toByteArray()
            // One byte for each number: there is no way to name a cell further away.
            else -> if (x > 223 || y > 223) null else {
                byteArrayOf(0x1B, '['.code.toByte(), 'M'.code.toByte(), (code + 32).toByte(), (x + 32).toByte(), (y + 32).toByte())
            }
        }
    }

    @get:Synchronized
    val rows: Int get() = rowCount

    @get:Synchronized
    val cols: Int get() = colCount

    /**
     * The screen in its new size. The program draws it anew once it hears of the change; until
     * then the line with the cursor stays in sight, so a lower screen loses the rows below the
     * cursor first and only then those at the top.
     */
    @Synchronized
    fun resize(rows: Int, cols: Int) {
        val newRows = rows.coerceAtLeast(1)
        val newCols = cols.coerceAtLeast(1)
        if (newRows == rowCount && newCols == colCount) return
        val lost = (cursorRow - (newRows - 1)).coerceAtLeast(0)
        grid = resized(grid, newRows, newCols, lost)
        mainGrid?.let { main ->
            val mainLost = (mainCursor.row - (newRows - 1)).coerceAtLeast(0)
            mainGrid = resized(main, newRows, newCols, mainLost)
            mainCursor.row -= mainLost
        }
        savedCursor.row = (savedCursor.row - lost).coerceAtLeast(0)
        if (newCols > tabStops.size) {
            val old = tabStops
            tabStops = defaultTabs(newCols).also { old.copyInto(it) }
        }
        rowCount = newRows
        colCount = newCols
        scrollTop = 0
        scrollBottom = rowCount - 1
        moveTo(cursorRow - lost, cursorCol)
        // The frame held back is of the old size.
        heldFrame = null
    }

    /**
     * What there is to show. While the program is in the middle of a frame it asked not to be
     * shown (see [holdsFrame]), that is the frame before. The same object as the last time when
     * nothing changed since.
     */
    @Synchronized
    fun snapshot(): ScreenSnapshot {
        heldFrame?.let { if (clock() - heldSince < HOLD_MS) return it }
        heldFrame = null
        return current()
    }

    /** [snapshot] while a program has the screen, else null. */
    @Synchronized
    fun programSnapshot(): ScreenSnapshot? = if (altActive) snapshot() else null

    /** True while the last frame is shown instead of the one being drawn: there is more to come. */
    @get:Synchronized
    val holdsFrame: Boolean get() = heldFrame != null

    private fun current(): ScreenSnapshot {
        val last = lastSnapshot
        var same = last != null && last.lines.size == rowCount && last.cols == colCount &&
            last.cursorRow == cursorRow && last.cursorCol == cursorCol &&
            last.cursorVisible == cursorVisible && last.cursorShape == cursorShape
        val lines = ArrayList<ScreenRow>(rowCount)
        for (row in 0 until rowCount) {
            val shown = grid[row].shown()
            if (same && last!!.lines[row] !== shown) same = false
            lines += shown
        }
        if (same) return last!!
        return ScreenSnapshot(lines, colCount, cursorRow, cursorCol, cursorVisible, cursorShape).also { lastSnapshot = it }
    }

    /**
     * Back to how a program finds a terminal, but for the text on it. What a program that was
     * killed had asked for must not be waiting for the next one.
     */
    @Synchronized
    fun reset() {
        sgr.reset()
        pen = CellStyle.DEFAULT
        lineDrawing.fill(false)
        charset = 0
        autowrap = true
        originMode = false
        insertMode = false
        cursorVisible = true
        cursorShape = CursorShape.BLOCK
        applicationCursorKeys = false
        bracketedPaste = false
        mouse = 0
        mouseForm = 0
        wheelIsArrows = true
        reportsWork = false
        scrollTop = 0
        scrollBottom = rowCount - 1
        savedCursor = Cursor()
        heldFrame = null
    }

    // ------------------------------------------------------------- decoding

    /** The character being put together from its UTF-8 bytes, and how many of them are to come. */
    private var partial = 0
    private var missing = 0
    private var smallest = 0

    private fun decode(byte: Int) {
        if (missing > 0) {
            if (byte and 0xC0 == 0x80) {
                partial = (partial shl 6) or (byte and 0x3F)
                if (--missing == 0) {
                    val valid = partial in smallest..0x10FFFF && partial !in 0xD800..0xDFFF
                    step(if (valid) partial else REPLACEMENT)
                }
                return
            }
            // Cut short: a mark for what is lost, and the byte is read on its own.
            missing = 0
            step(REPLACEMENT)
        }
        when {
            byte < 0x80 -> step(byte)
            byte in 0xC2..0xDF -> begin(byte and 0x1F, 1, 0x80)
            byte in 0xE0..0xEF -> begin(byte and 0x0F, 2, 0x800)
            byte in 0xF0..0xF4 -> begin(byte and 0x07, 3, 0x10000)
            else -> step(REPLACEMENT)
        }
    }

    private fun begin(bits: Int, more: Int, atLeast: Int) {
        partial = bits
        missing = more
        smallest = atLeast
    }

    // ------------------------------------------------------------ parsing

    private enum class Parsing { TEXT, ESCAPE, ESCAPE_MORE, CONTROL, STRING, STRING_ESCAPE }

    private var parsing = Parsing.TEXT

    /** The parameters of a control sequence, or the text of a string, as they come. */
    private val body = StringBuilder()

    /** The character between the introducer and the last one of a sequence (`ESC ( 0`, `CSI 2 SP q`). */
    private var between = 0

    /** What opened the string being read: `]` for a command (OSC), `P`, `_`, `^` or `X` for others. */
    private var stringKind = 0

    private fun step(code: Int) {
        when (parsing) {
            Parsing.TEXT -> if (code >= 0x20) text(code) else control(code)
            Parsing.STRING -> string(code)
            Parsing.STRING_ESCAPE -> {
                parsing = Parsing.TEXT
                // An escape that does not end the string breaks it off, and begins its own sequence.
                if (code == '\\'.code) endString("\u001B\\") else escape(code)
            }
            // Control characters work inside a sequence too, without disturbing it.
            Parsing.ESCAPE -> if (code >= 0x20) escape(code) else control(code)
            Parsing.ESCAPE_MORE -> when {
                code < 0x20 -> control(code)
                code < 0x30 -> between = code
                else -> {
                    parsing = Parsing.TEXT
                    escapeWith(between, code)
                }
            }
            Parsing.CONTROL -> when {
                code < 0x20 -> control(code)
                code < 0x30 -> between = code
                code < 0x40 -> if (body.length < MAX_PARAMETERS) body.append(code.toChar())
                else -> {
                    parsing = Parsing.TEXT
                    if (code < DEL) command(code.toChar())
                }
            }
        }
    }

    private fun control(code: Int) {
        when (code) {
            ESC -> parsing = Parsing.ESCAPE
            CAN, SUB -> parsing = Parsing.TEXT
            '\r'.code -> {
                cursorCol = 0
                wrapPending = false
            }
            '\n'.code, 0x0B, 0x0C -> lineFeed()
            '\b'.code -> {
                if (cursorCol > 0) cursorCol--
                wrapPending = false
            }
            '\t'.code -> tabForward(1)
            SHIFT_OUT -> charset = 1
            SHIFT_IN -> charset = 0
        }
    }

    private fun text(code: Int) {
        if (code == DEL || code in 0x80..0x9F) return
        put(if (lineDrawing[charset] && code in 0x5F..0x7E) LINE_DRAWING[code - 0x5F].code else code)
    }

    private fun escape(code: Int) {
        parsing = Parsing.TEXT
        when (code.toChar()) {
            '[' -> {
                body.setLength(0)
                between = 0
                parsing = Parsing.CONTROL
            }
            ']', 'P', '_', '^', 'X' -> {
                body.setLength(0)
                stringKind = code
                parsing = Parsing.STRING
            }
            in ' '..'/' -> {
                between = code
                parsing = Parsing.ESCAPE_MORE
            }
            '7' -> saveCursor()
            '8' -> restoreCursor()
            'D' -> lineFeed()
            'E' -> {
                cursorCol = 0
                lineFeed()
            }
            'H' -> tabStops[cursorCol] = true
            'M' -> reverseIndex()
            'Z' -> reply(DEVICE)
            'c' -> {
                leaveAltScreen()
                reset()
                eraseRows(0, rowCount)
                tabStops = defaultTabs(colCount)
                moveTo(0, 0)
            }
            else -> Unit
        }
    }

    private fun escapeWith(first: Int, last: Int) {
        when (first.toChar()) {
            '(', ')', '*', '+' -> lineDrawing[first - '('.code] = last == '0'.code
            '#' -> if (last == '8'.code) {
                // The alignment test: the screen full of E.
                scrollTop = 0
                scrollBottom = rowCount - 1
                for (line in grid) line.fill(0, colCount, 'E'.code, CellStyle.DEFAULT)
                moveTo(0, 0)
            }
            else -> Unit
        }
    }

    private fun string(code: Int) {
        when (code) {
            ESC -> parsing = Parsing.STRING_ESCAPE
            BEL -> {
                parsing = Parsing.TEXT
                endString("\u0007")
            }
            CAN, SUB -> parsing = Parsing.TEXT
            // The rest of a longer one (a picture) is read past and forgotten; what is copied is
            // allowed to be long.
            else -> if (body.length < MAX_STRING || (body.length < MAX_COPIED && body.startsWith(COPY))) body.appendCodePoint(code)
        }
    }

    // ------------------------------------------------------------ sequences

    /** The numbers of the control sequence being carried out; -1 for one left out. */
    private val args = IntArray(MAX_ARGS)
    private var argCount = 0

    private fun arg(index: Int, default: Int): Int =
        if (index < argCount && args[index] > 0) args[index] else default

    private fun readArgs(from: Int) {
        argCount = 1
        args[0] = -1
        for (k in from until body.length) {
            val ch = body[k]
            val last = argCount - 1
            when {
                ch in '0'..'9' -> args[last] = (args[last].coerceAtLeast(0) * 10 + (ch - '0')).coerceAtMost(MAX_ARG)
                argCount == MAX_ARGS -> return
                else -> args[argCount++] = -1
            }
        }
    }

    private fun command(final: Char) {
        val first = if (body.isEmpty()) ' ' else body[0]
        val mark = if (first in '<'..'?') first else ' '
        if (final == 'm') {
            if (between == 0 && mark == ' ') {
                sgr.applySgr(body)
                pen = CellStyle.of(sgr)
            }
            return
        }
        readArgs(if (mark == ' ') 0 else 1)
        when {
            between != 0 -> commandWith(between.toChar(), mark, final)
            mark == ' ' -> plainCommand(final)
            mark == '?' -> when (final) {
                'h', 'l' -> for (k in 0 until argCount) setPrivateMode(args[k], final == 'h')
                'J' -> eraseDisplay(arg(0, 0))
                'K' -> eraseLine(arg(0, 0))
                'n' -> when (arg(0, 0)) {
                    6 -> reply("\u001B[?${reportedRow()};${cursorCol + 1}R")
                    // Dark or light: Ayana is dark.
                    996 -> reply("\u001B[?997;1n")
                }
            }
            mark == '>' -> when (final) {
                'c' -> reply("\u001B[>0;10;1c")
                'q' -> reply("\u001BP>|Ayana\u001B\\")
            }
            mark == '=' -> if (final == 'c') reply("\u001BP!|00000000\u001B\\")
        }
    }

    private fun plainCommand(final: Char) {
        when (final) {
            '@' -> insertBlanks(arg(0, 1))
            'A' -> moveUp(arg(0, 1), cursorCol)
            'B', 'e' -> moveDown(arg(0, 1), cursorCol)
            'C', 'a' -> moveTo(cursorRow, cursorCol + arg(0, 1))
            'D' -> moveTo(cursorRow, cursorCol - arg(0, 1))
            'E' -> moveDown(arg(0, 1), 0)
            'F' -> moveUp(arg(0, 1), 0)
            'G', '`' -> moveTo(cursorRow, arg(0, 1) - 1)
            'H', 'f' -> moveToOrigin(arg(0, 1) - 1, arg(1, 1) - 1)
            'I' -> tabForward(arg(0, 1))
            'J' -> eraseDisplay(arg(0, 0))
            'K' -> eraseLine(arg(0, 0))
            'L' -> if (cursorRow in scrollTop..scrollBottom) {
                scrollDown(cursorRow, scrollBottom, arg(0, 1))
                moveTo(cursorRow, 0)
            }
            'M' -> if (cursorRow in scrollTop..scrollBottom) {
                scrollUp(cursorRow, scrollBottom, arg(0, 1))
                moveTo(cursorRow, 0)
            }
            'P' -> deleteChars(arg(0, 1))
            'S' -> scrollUp(scrollTop, scrollBottom, arg(0, 1))
            // With more numbers it is about the mouse.
            'T', '^' -> if (argCount == 1) scrollDown(scrollTop, scrollBottom, arg(0, 1))
            'X' -> {
                erase(cursorRow, cursorCol, cursorCol + arg(0, 1))
                wrapPending = false
            }
            'Z' -> tabBack(arg(0, 1))
            'b' -> if (lastCode != 0) repeat(arg(0, 1).coerceAtMost(rowCount * colCount)) { put(lastCode) }
            'c' -> if (arg(0, 0) == 0) reply(DEVICE)
            'd' -> moveToOrigin(arg(0, 1) - 1, cursorCol)
            'g' -> when (arg(0, 0)) {
                0 -> tabStops[cursorCol] = false
                3 -> tabStops.fill(false)
            }
            'h', 'l' -> for (k in 0 until argCount) if (args[k] == 4) insertMode = final == 'h'
            'n' -> when (arg(0, 0)) {
                5 -> reply("\u001B[0n")
                6 -> reply("\u001B[${reportedRow()};${cursorCol + 1}R")
            }
            'r' -> setScrollRegion(arg(0, 1) - 1, arg(1, rowCount).coerceAtMost(rowCount) - 1)
            's' -> saveCursor()
            't' -> if (arg(0, 0) == 18) reply("\u001B[8;$rowCount;${colCount}t")
            'u' -> restoreCursor()
            else -> Unit
        }
    }

    private fun commandWith(between: Char, mark: Char, final: Char) {
        when {
            between == ' ' && final == 'q' -> cursorShape = when (arg(0, 1)) {
                3, 4 -> CursorShape.UNDERLINE
                5, 6 -> CursorShape.BAR
                else -> CursorShape.BLOCK
            }
            between == '!' && final == 'p' -> reset()
            between == '$' && final == 'p' -> {
                val mode = arg(0, 0)
                val on = if (mark == '?') privateMode(mode) else if (mode == 4) insertMode else null
                val state = if (on == null) 0 else if (on) 1 else 2
                reply("\u001B[${if (mark == '?') "?" else ""}$mode;$state\$y")
            }
        }
    }

    /**
     * What a program that has the screen told it to get there: enough for another screen to take
     * the program over, which then only has to draw. Null while no program has it.
     */
    @Synchronized
    fun programModes(): String? {
        if (!altActive) return null
        val on = listOfNotNull(
            1.takeIf { applicationCursorKeys },
            2004.takeIf { bracketedPaste },
            mouse.takeIf { it != 0 },
            mouseForm.takeIf { it != 0 },
            1049,
        )
        val off = listOfNotNull(7.takeIf { !autowrap }, 25.takeIf { !cursorVisible }, 1007.takeIf { !wheelIsArrows })
        return on.joinToString("") { "\u001B[?${it}h" } + off.joinToString("") { "\u001B[?${it}l" }
    }

    /** Whether the mode is on; null for one this screen does not have. */
    private fun privateMode(mode: Int): Boolean? = when (mode) {
        1 -> applicationCursorKeys
        6 -> originMode
        7 -> autowrap
        9, 1000, 1002, 1003 -> mouse == mode
        1005, 1006, 1015 -> mouseForm == mode
        1007 -> wheelIsArrows
        25 -> cursorVisible
        47, 1047, 1049 -> altActive
        2004 -> bracketedPaste
        2026 -> heldFrame != null
        else -> null
    }

    private fun setPrivateMode(mode: Int, on: Boolean) {
        when (mode) {
            1 -> applicationCursorKeys = on
            6 -> {
                originMode = on
                moveToOrigin(0, 0)
            }
            7 -> {
                autowrap = on
                if (!on) wrapPending = false
            }
            9, 1000, 1002, 1003 -> mouse = if (on) mode else 0
            1005, 1006, 1015 -> mouseForm = if (on) mode else 0
            1007 -> wheelIsArrows = on
            25 -> cursorVisible = on
            47, 1047, 1049 -> if (on) enterAltScreen() else leaveAltScreen()
            1048 -> if (on) saveCursor() else restoreCursor()
            2004 -> bracketedPaste = on
            2026 -> if (!on) {
                heldFrame = null
            } else if (heldFrame == null) {
                heldFrame = current()
                heldSince = clock()
            }
        }
    }

    /** A string is whole; [end] is what ended it, and ends the answer to it too. */
    private fun endString(end: String) {
        when (stringKind.toChar()) {
            ']' -> operatingCommand(body.toString(), end)
            'P' -> when {
                // Questions about single settings and key codes: none is known here, and the
                // answer that says so is better than none, which would be waited for.
                body.startsWith("\$q") -> reply("\u001BP0\$r\u001B\\")
                body.startsWith("+q") -> reply("\u001BP0+r\u001B\\")
            }
        }
    }

    private fun operatingCommand(text: String, end: String) {
        if (text.startsWith(COPY)) return copy(text)
        val parts = text.split(';')
        when (parts[0]) {
            // Pairs of a palette number and its colour, or a question mark in its place.
            "4" -> for (k in 1 until parts.size - 1 step 2) {
                val index = parts[k].toIntOrNull() ?: continue
                if (parts[k + 1] == "?" && index in 0..255) {
                    reply("\u001B]4;$index;${colorName(SgrState.fromPalette256(index).argb.toInt())}$end")
                }
            }
            // The default colours, in a row from the one named: a program picks a dark or a light
            // look by them.
            "10", "11", "12" -> for (k in 1 until parts.size) {
                val which = parts[0].toInt() + k - 1
                if (parts[k] == "?" && which <= 12) {
                    reply("\u001B]$which;${colorName(if (which == 11) BACKGROUND else FOREGROUND)}$end")
                }
            }
            // Progress: the state (0 for none), then how far.
            "9" -> if (parts.getOrNull(1) == "4") reportsWork = parts.getOrNull(2).orEmpty().ifEmpty { "0" } != "0"
            "133" -> if (altActive && parts.getOrNull(1) == "D") {
                leaveAltScreen()
                reset()
                endMark = "\u001B]$text\u0007"
            }
        }
    }

    /**
     * `52;<which>;<base64>`: the program copies. A question mark in place of the text asks for the
     * clipboard, which a program does not get this way: it may hold what is not meant for it.
     */
    private fun copy(text: String) {
        val data = text.substringAfter(';').substringAfter(';', "")
        if (!altActive || data.isEmpty() || data == "?" || text.length >= MAX_COPIED) return
        copied = runCatching { String(Base64.getDecoder().decode(data), Charsets.UTF_8) }.getOrNull()
    }

    private fun colorName(rgb: Int): String {
        fun part(shift: Int) = (rgb shr shift and 0xFF).toString(16).padStart(2, '0').repeat(2)
        return "rgb:${part(16)}/${part(8)}/${part(0)}"
    }

    private fun reply(text: String) {
        // A program that asks without end and never listens is not remembered without end.
        if (replies.size() < MAX_REPLIES) replies.write(text.toByteArray(Charsets.US_ASCII))
    }

    private fun reportedRow(): Int = cursorRow + 1 - if (originMode) scrollTop else 0

    // ------------------------------------------------------------ cursor

    /** What "save cursor" keeps. */
    private class Cursor {
        var row = 0
        var col = 0
        var wrapPending = false
        var originMode = false
        var charset = 0
        val lineDrawing = BooleanArray(4)
        val sgr = SgrState()
    }

    private fun saveCursor() = saveTo(savedCursor)

    private fun saveTo(cursor: Cursor) {
        cursor.row = cursorRow
        cursor.col = cursorCol
        cursor.wrapPending = wrapPending
        cursor.originMode = originMode
        cursor.charset = charset
        lineDrawing.copyInto(cursor.lineDrawing)
        cursor.sgr.copyFrom(sgr)
    }

    private fun restoreCursor() = restoreFrom(savedCursor)

    private fun restoreFrom(cursor: Cursor) {
        moveTo(cursor.row, cursor.col)
        wrapPending = cursor.wrapPending && cursorCol == colCount - 1
        originMode = cursor.originMode
        charset = cursor.charset
        cursor.lineDrawing.copyInto(lineDrawing)
        sgr.copyFrom(cursor.sgr)
        pen = CellStyle.of(sgr)
    }

    private fun moveTo(row: Int, col: Int) {
        cursorRow = row.coerceIn(0, rowCount - 1)
        cursorCol = col.coerceIn(0, colCount - 1)
        wrapPending = false
    }

    /** To a place named by its numbers: in origin mode they count from the scrolling region. */
    private fun moveToOrigin(row: Int, col: Int) {
        if (originMode) moveTo((scrollTop + row).coerceAtMost(scrollBottom), col) else moveTo(row, col)
    }

    // Up and down stop at the edge of the scrolling region when they start inside it.
    private fun moveUp(n: Int, col: Int) =
        moveTo((cursorRow - n).coerceAtLeast(if (cursorRow >= scrollTop) scrollTop else 0), col)

    private fun moveDown(n: Int, col: Int) =
        moveTo((cursorRow + n).coerceAtMost(if (cursorRow <= scrollBottom) scrollBottom else rowCount - 1), col)

    private fun tabForward(n: Int) {
        var col = cursorCol
        repeat(n.coerceAtMost(colCount)) {
            col++
            while (col < colCount && !tabStops[col]) col++
        }
        cursorCol = col.coerceAtMost(colCount - 1)
        wrapPending = false
    }

    private fun tabBack(n: Int) {
        var col = cursorCol
        repeat(n.coerceAtMost(colCount)) {
            col--
            while (col > 0 && !tabStops[col]) col--
        }
        moveTo(cursorRow, col)
    }

    // ------------------------------------------------------------ editing

    private fun put(code: Int) {
        val width = cellWidth(code)
        if (width == 0) {
            attach(code)
            return
        }
        if (width > colCount) return
        if (wrapPending || cursorCol + width > colCount) {
            if (autowrap) {
                cursorCol = 0
                lineFeed()
            } else {
                cursorCol = colCount - width
            }
            wrapPending = false
        }
        val line = grid[cursorRow]
        if (insertMode) line.shiftRight(cursorCol, width, pen.erased)
        line.put(cursorCol, code, width, pen)
        lastCode = code
        cursorCol += width
        if (cursorCol >= colCount) {
            cursorCol = colCount - 1
            wrapPending = autowrap
        }
    }

    /** An accent or a joiner goes over the character written last. */
    private fun attach(code: Int) {
        val line = grid[cursorRow]
        var col = if (wrapPending) cursorCol else cursorCol - 1
        if (col > 0 && line.isTail(col)) col--
        if (col >= 0) line.attach(col, code)
    }

    private fun lineFeed() {
        when {
            cursorRow == scrollBottom -> scrollUp(scrollTop, scrollBottom, 1)
            cursorRow < rowCount - 1 -> cursorRow++
        }
        wrapPending = false
    }

    private fun reverseIndex() {
        if (cursorRow == scrollTop) {
            scrollDown(scrollTop, scrollBottom, 1)
        } else if (cursorRow > 0) {
            cursorRow--
        }
        wrapPending = false
    }

    private fun setScrollRegion(top: Int, bottom: Int) {
        if (top < bottom) {
            scrollTop = top
            scrollBottom = bottom
            moveToOrigin(0, 0)
        }
    }

    private fun scrollUp(top: Int, bottom: Int, n: Int) {
        val count = n.coerceAtMost(bottom - top + 1)
        // The lines that leave come back blank at the other end.
        val gone = grid.copyOfRange(top, top + count)
        for (row in top..bottom - count) grid[row] = grid[row + count]
        gone.copyInto(grid, bottom - count + 1)
        eraseRows(bottom - count + 1, bottom + 1)
    }

    private fun scrollDown(top: Int, bottom: Int, n: Int) {
        val count = n.coerceAtMost(bottom - top + 1)
        val gone = grid.copyOfRange(bottom - count + 1, bottom + 1)
        for (row in bottom downTo top + count) grid[row] = grid[row - count]
        gone.copyInto(grid, top)
        eraseRows(top, top + count)
    }

    private fun insertBlanks(n: Int) {
        grid[cursorRow].shiftRight(cursorCol, n, pen.erased)
        wrapPending = false
    }

    private fun deleteChars(n: Int) {
        grid[cursorRow].shiftLeft(cursorCol, n, pen.erased)
        wrapPending = false
    }

    private fun eraseDisplay(mode: Int) {
        when (mode) {
            0 -> {
                erase(cursorRow, cursorCol, colCount)
                eraseRows(cursorRow + 1, rowCount)
            }
            1 -> {
                eraseRows(0, cursorRow)
                erase(cursorRow, 0, cursorCol + 1)
            }
            2 -> eraseRows(0, rowCount)
        }
        wrapPending = false
    }

    private fun eraseLine(mode: Int) {
        when (mode) {
            0 -> erase(cursorRow, cursorCol, colCount)
            1 -> erase(cursorRow, 0, cursorCol + 1)
            2 -> erase(cursorRow, 0, colCount)
        }
        wrapPending = false
    }

    private fun eraseRows(from: Int, to: Int) {
        for (row in from until to) erase(row, 0, colCount)
    }

    private fun erase(row: Int, from: Int, to: Int) =
        grid[row].fill(from, to.coerceAtMost(colCount), ScreenRow.BLANK, pen.erased)

    private fun enterAltScreen() {
        if (altActive) return
        mainGrid = grid
        saveTo(mainCursor)
        grid = Array(rowCount) { Line(colCount) }
        savedCursor = Cursor()
        altActive = true
        endMark = null
        scrollTop = 0
        scrollBottom = rowCount - 1
        moveTo(0, 0)
        if (heldFrame != null) heldFrame = current()
    }

    private fun leaveAltScreen() {
        val main = mainGrid ?: return
        grid = main
        mainGrid = null
        savedCursor = Cursor()
        altActive = false
        reportsWork = false
        heldFrame = null
        scrollTop = 0
        scrollBottom = rowCount - 1
        restoreFrom(mainCursor)
    }

    private fun resized(old: Array<Line>, rows: Int, cols: Int, lost: Int): Array<Line> =
        Array(rows) { row -> old.getOrNull(row + lost)?.resized(cols) ?: Line(cols) }

    /** One line of cells. Half of a wide character never stays behind when the other goes. */
    private class Line(private val cols: Int) {
        private val codes = IntArray(cols) { ScreenRow.BLANK }
        private val styles = LongArray(cols)
        private var marks: Array<String?>? = null
        private var shown: ScreenRow? = null

        /** The line as it is now, copied only when it was drawn on since the last time. */
        fun shown(): ScreenRow =
            shown ?: ScreenRow(codes.copyOf(), styles.copyOf(), marks?.copyOf()).also { shown = it }

        fun isTail(col: Int): Boolean = codes[col] == ScreenRow.TAIL

        fun put(col: Int, code: Int, width: Int, style: CellStyle) {
            touch(col, col + width)
            codes[col] = code
            styles[col] = style.bits
            if (width == 2) {
                codes[col + 1] = ScreenRow.TAIL
                styles[col + 1] = style.bits
            }
        }

        fun attach(col: Int, code: Int) {
            val all = marks ?: arrayOfNulls<String>(cols).also { marks = it }
            val before = all[col].orEmpty()
            if (before.length >= MAX_MARKS) return
            all[col] = before + String(Character.toChars(code))
            shown = null
        }

        fun fill(from: Int, to: Int, code: Int, style: CellStyle) {
            if (from >= to) return
            touch(from, to)
            codes.fill(code, from, to)
            styles.fill(style.bits, from, to)
        }

        fun shiftRight(from: Int, n: Int, blank: CellStyle) {
            val count = n.coerceAtMost(cols - from)
            touch(from, from)
            codes.copyInto(codes, from + count, from, cols - count)
            styles.copyInto(styles, from + count, from, cols - count)
            marks?.let { it.copyInto(it, from + count, from, cols - count) }
            // Pushed half over the edge.
            if (cols - count > from && startsWide(cols - 1)) codes[cols - 1] = ScreenRow.BLANK
            blank(from, from + count, blank)
        }

        fun shiftLeft(from: Int, n: Int, blank: CellStyle) {
            val count = n.coerceAtMost(cols - from)
            touch(from, from + count)
            codes.copyInto(codes, from, from + count, cols)
            styles.copyInto(styles, from, from + count, cols)
            marks?.let { it.copyInto(it, from, from + count, cols) }
            blank(cols - count, cols, blank)
        }

        fun resized(newCols: Int): Line {
            if (newCols == cols) return this
            val line = Line(newCols)
            val kept = minOf(cols, newCols)
            codes.copyInto(line.codes, 0, 0, kept)
            styles.copyInto(line.styles, 0, 0, kept)
            marks?.let { line.marks = it.copyOf(newCols) }
            if (newCols < cols && isTail(newCols)) line.codes[newCols - 1] = ScreenRow.BLANK
            return line
        }

        /** Before cells are written: a wide character cut at either end goes, and all accents there. */
        private fun touch(from: Int, to: Int) {
            shown = null
            if (from < cols && isTail(from) && from > 0) {
                codes[from - 1] = ScreenRow.BLANK
                codes[from] = ScreenRow.BLANK
            }
            if (to < cols && isTail(to)) codes[to] = ScreenRow.BLANK
            marks?.fill(null, from, to)
        }

        private fun blank(from: Int, to: Int, style: CellStyle) {
            codes.fill(ScreenRow.BLANK, from, to)
            styles.fill(style.bits, from, to)
            marks?.fill(null, from, to)
        }

        private fun startsWide(col: Int): Boolean = codes[col] >= 0x1100 && cellWidth(codes[col]) == 2
    }

    private companion object {
        const val ESC = 0x1B
        const val BEL = 0x07
        const val DEL = 0x7F
        const val CAN = 0x18
        const val SUB = 0x1A
        const val SHIFT_OUT = 0x0E
        const val SHIFT_IN = 0x0F
        const val REPLACEMENT = 0xFFFD
        const val TAB_WIDTH = 8
        const val MAX_ARGS = 32
        const val MAX_ARG = 99_999
        const val MAX_PARAMETERS = 256
        const val MAX_STRING = 1024

        /** The command that copies, and how long it may be: Android takes no more at once. */
        const val COPY = "52;"
        const val MAX_COPIED = 512 * 1024
        const val MAX_REPLIES = 4096
        const val MAX_MARKS = 16

        /** Added to a button's number while it is moved. */
        const val MOVED = 32
        const val BUTTON_NONE = 3
        const val WHEEL_UP = 64
        const val WHEEL_DOWN = 65

        /** Programs move the text by about this much for one turn of the wheel. */
        const val LINES_A_TURN = 3

        /** The longest a frame is held back: a program that stops halfway must not freeze the screen. */
        const val HOLD_MS = 500L

        /** The cursor keys with two forms: up, down, right, left, end and home. */
        const val CURSOR_KEYS = "ABCDFH"

        /** A VT220 with colours. */
        const val DEVICE = "\u001B[?62;22c"

        // The theme's own black and near-white (see DarkColors): Ayana has no light one.
        const val BACKGROUND = 0x000000
        const val FOREGROUND = 0xECECEC

        /** What the codes 0x5F to 0x7E mean in the line-drawing character set. */
        const val LINE_DRAWING =
            "\u00A0\u25C6\u2592\u2409\u240C\u240D\u240A\u00B0\u00B1\u2424\u240B\u2518\u2510\u250C\u2514\u253C" +
                "\u23BA\u23BB\u2500\u23BC\u23BD\u251C\u2524\u2534\u252C\u2502\u2264\u2265\u03C0\u2260\u00A3\u00B7"

        fun defaultTabs(cols: Int) = BooleanArray(cols) { it > 0 && it % TAB_WIDTH == 0 }
    }
}

/** The buttons of a mouse a finger can stand for. */
enum class MouseButton(internal val code: Int) { LEFT(0), MIDDLE(1), RIGHT(2) }

/** What a held button does. */
enum class PointerMove { DOWN, HELD, UP }
