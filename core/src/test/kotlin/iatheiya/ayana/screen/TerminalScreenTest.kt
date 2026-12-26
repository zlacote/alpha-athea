package iatheiya.ayana.screen

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotSame
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Test

class TerminalScreenTest {

    private fun TerminalScreen.write(text: String) = feed(text.toByteArray(Charsets.UTF_8))

    @Test
    fun `text wraps at the right edge`() {
        val screen = TerminalScreen(rows = 3, cols = 4)
        screen.write("abcdef")

        assertEquals(listOf("abcd", "ef", ""), screen.snapshot().rows)
    }

    @Test
    fun `carriage return overwrites from the start of the line`() {
        val screen = TerminalScreen(rows = 3, cols = 10)
        screen.write("abc\rX")

        assertEquals(listOf("Xbc", "", ""), screen.snapshot().rows)
    }

    @Test
    fun `cursor position is one-based`() {
        val screen = TerminalScreen(rows = 5, cols = 10)
        screen.write("\u001B[3;5HX")

        assertEquals(listOf("", "", "    X", "", ""), screen.snapshot().rows)
        assertEquals(2, screen.snapshot().cursorRow)
    }

    @Test
    fun `relative cursor moves overwrite earlier text`() {
        val screen = TerminalScreen(rows = 2, cols = 10)
        screen.write("ab\u001B[2DX")

        assertEquals("Xb", screen.snapshot().rows[0])
    }

    @Test
    fun `erase display clears everything and erase line clears to the end`() {
        val screen = TerminalScreen(rows = 2, cols = 20)
        screen.write("hello\r\nworld\u001B[2J")
        assertEquals(listOf("", ""), screen.snapshot().rows)

        screen.write("\u001B[1;1Hhello world\r\u001B[6G\u001B[K")
        assertEquals("hello", screen.snapshot().rows[0])
    }

    @Test
    fun `line feed on the last row scrolls the screen up`() {
        val screen = TerminalScreen(rows = 2, cols = 5)
        screen.write("one\r\ntwo\r\nthree")

        assertEquals(listOf("two", "three"), screen.snapshot().rows)
    }

    @Test
    fun `insert line pushes the rows below down`() {
        val screen = TerminalScreen(rows = 3, cols = 3)
        screen.write("aaa\r\nbbb\r\nccc")
        screen.write("\u001B[2;1H\u001B[L")

        assertEquals(listOf("aaa", "", "bbb"), screen.snapshot().rows)
    }

    @Test
    fun `colours and window titles do not reach the grid`() {
        val screen = TerminalScreen(rows = 1, cols = 10)
        screen.write("\u001B]0;title\u0007\u001B[31mred\u001B[0m")

        assertEquals("red", screen.snapshot().rows[0])
    }

    @Test
    fun `alternate screen shows the program and then restores the shell output`() {
        val screen = TerminalScreen(rows = 2, cols = 10)
        screen.write("main")
        screen.write("\u001B[?1049h")
        assertTrue(screen.altActive)
        assertEquals(listOf("", ""), screen.snapshot().rows)

        screen.write("vim")
        assertEquals("vim", screen.snapshot().rows[0])

        screen.write("\u001B[?1049l")
        assertFalse(screen.altActive)
        assertEquals("main", screen.snapshot().rows[0])
    }

    @Test
    fun `a utf-8 character split across chunks is decoded whole`() {
        val screen = TerminalScreen(rows = 1, cols = 4)
        val bytes = "\u00E9".toByteArray(Charsets.UTF_8)
        screen.feed(bytes.copyOfRange(0, 1))
        screen.feed(bytes.copyOfRange(1, bytes.size))

        assertEquals("\u00E9", screen.snapshot().rows[0])
    }

    @Test
    fun `resizing keeps the text that still fits`() {
        val screen = TerminalScreen(rows = 1, cols = 5)
        screen.write("abcde")
        screen.resize(rows = 2, cols = 3)

        assertEquals(listOf("abc", ""), screen.snapshot().rows)
    }

    // --------------------------------------------------------------- style

    @Test
    fun `colours and attributes stay with the cells they were written in`() {
        val screen = TerminalScreen(rows = 1, cols = 10)
        screen.write("\u001B[1;31ma\u001B[0;4;48;5;196mb\u001B[38;2;1;2;3;7mc\u001B[md")

        val line = screen.snapshot().lines[0]
        assertEquals(0xCC0000, line.style(0).foreground)
        assertTrue(line.style(0).bold)
        assertEquals(-1, line.style(1).foreground)
        assertEquals(0xFF0000, line.style(1).background)
        assertTrue(line.style(1).underline)
        assertEquals(0x010203, line.style(2).foreground)
        assertTrue(line.style(2).inverse)
        assertEquals(CellStyle.DEFAULT, line.style(3))
    }

    @Test
    fun `erasing leaves the background and no other attribute`() {
        val screen = TerminalScreen(rows = 2, cols = 4)
        screen.write("abcd\r\u001B[1;4;44m\u001B[K")

        val style = screen.snapshot().lines[0].style(2)
        assertEquals(0x0000CC, style.background)
        assertFalse(style.underline)
        assertEquals("", screen.snapshot().rows[0])
    }

    @Test
    fun `a sequence that sets key codes is not taken for colours`() {
        val screen = TerminalScreen(rows = 1, cols = 4)
        screen.write("\u001B[>4;2m\u001B[?4ma")

        assertEquals(CellStyle.DEFAULT, screen.snapshot().lines[0].style(0))
    }

    @Test
    fun `the saved cursor brings its style back`() {
        val screen = TerminalScreen(rows = 2, cols = 4)
        screen.write("\u001B[31m\u001B7\u001B[0m\u001B[2;2H\u001B8a")

        assertEquals("a", screen.snapshot().rows[0])
        assertEquals(0xCC0000, screen.snapshot().lines[0].style(0).foreground)
    }

    // ---------------------------------------------------------- characters

    @Test
    fun `wide characters take two cells and accents none`() {
        val screen = TerminalScreen(rows = 1, cols = 10)
        screen.write("\u4F60\uD83D\uDE00e\u0301x")

        val shown = screen.snapshot()
        assertEquals("\u4F60\uD83D\uDE00e\u0301x", shown.rows[0])
        assertEquals(6, shown.cursorCol)
        assertEquals(ScreenRow.TAIL, shown.lines[0].code(1))
        assertEquals(0x1F600, shown.lines[0].code(2))
        assertEquals("\u0301", shown.lines[0].marks(4))
    }

    @Test
    fun `a wide character does not hang over the edge and is never cut in half`() {
        val screen = TerminalScreen(rows = 2, cols = 3)
        screen.write("ab\u4F60")
        assertEquals(listOf("ab", "\u4F60"), screen.snapshot().rows)

        screen.write("\u001B[2;2Hx")
        assertEquals(" x", screen.snapshot().rows[1])
        screen.write("\u001B[2;1H\u4F60\u001B[2;1H\u001B[P")
        assertEquals("", screen.snapshot().rows[1])
        screen.write("\u001B[2;1Ha\u4F60\u001B[2;1H\u001B[@")
        assertEquals(" a", screen.snapshot().rows[1])
    }

    @Test
    fun `the line drawing set turns letters into lines`() {
        val screen = TerminalScreen(rows = 1, cols = 6)
        screen.write("\u001B(0lqk\u001B(Bq")

        assertEquals("\u250C\u2500\u2510q", screen.snapshot().rows[0])
    }

    @Test
    fun `broken utf-8 shows a mark and what follows is read`() {
        val screen = TerminalScreen(rows = 1, cols = 6)
        screen.feed(byteArrayOf(0xE4.toByte(), 0xBD.toByte(), 'a'.code.toByte(), 0xFF.toByte(), 'b'.code.toByte()))

        assertEquals("\uFFFDa\uFFFDb", screen.snapshot().rows[0])
    }

    // --------------------------------------------------------------- modes

    @Test
    fun `without autowrap the last column is written over`() {
        val screen = TerminalScreen(rows = 2, cols = 3)
        screen.write("\u001B[?7labcde")
        assertEquals(listOf("abe", ""), screen.snapshot().rows)
    }

    @Test
    fun `origin mode counts from the scrolling region`() {
        val screen = TerminalScreen(rows = 5, cols = 5)
        screen.write("\u001B[2;4r\u001B[?6h\u001B[1;1Ha\u001B[9;1Hb\u001B[6n")

        assertEquals(listOf("", "a", "", "b", ""), screen.snapshot().rows)
        assertEquals("\u001B[3;2R", screen.takeReplies()?.decodeToString())
    }

    @Test
    fun `lines scroll inside the region only`() {
        val screen = TerminalScreen(rows = 4, cols = 3)
        screen.write("a\r\nb\r\nc\r\nd\u001B[2;3r\u001B[3;1H\nx")
        assertEquals(listOf("a", "c", "x", "d"), screen.snapshot().rows)

        screen.write("\u001B[2;1H\u001BMy")
        assertEquals(listOf("a", "y", "c", "d"), screen.snapshot().rows)
    }

    @Test
    fun `insert mode, tab stops and repeating`() {
        val screen = TerminalScreen(rows = 1, cols = 20)
        screen.write("abc\r\u001B[4hX\u001B[4l")
        assertEquals("Xabc", screen.snapshot().rows[0])

        screen.write("\r\u001B[2K\tT\u001B[1G\u001B[3g\u001B[4G\u001BH\r\tU\u001B[Zv")
        assertEquals("   v    T", screen.snapshot().rows[0])

        screen.write("\r\u001B[2K-\u001B[4b")
        assertEquals("-----", screen.snapshot().rows[0])
    }

    @Test
    fun `cursor keys take the form the program asked for`() {
        val screen = TerminalScreen(rows = 1, cols = 5)
        assertEquals("\u001B[A", screen.keyBytes("\u001B[A"))
        screen.write("\u001B[?1h")
        assertEquals("\u001BOA", screen.keyBytes("\u001B[A"))
        assertEquals("\u001BOF", screen.keyBytes("\u001B[F"))
        assertEquals("\u001B[5~", screen.keyBytes("\u001B[5~"))
        assertEquals("x", screen.keyBytes("x"))
        screen.write("\u001B[!p")
        assertEquals("\u001B[A", screen.keyBytes("\u001B[A"))
    }

    @Test
    fun `the cursor has a shape and can be hidden`() {
        val screen = TerminalScreen(rows = 1, cols = 5)
        screen.write("\u001B[5 q\u001B[?25l")
        assertEquals(CursorShape.BAR, screen.snapshot().cursorShape)
        assertFalse(screen.snapshot().cursorVisible)
        screen.write("\u001B[0 q\u001B[?12;25h")
        assertEquals(CursorShape.BLOCK, screen.snapshot().cursorShape)
        assertTrue(screen.snapshot().cursorVisible)
    }

    // ------------------------------------------------- strings and answers

    @Test
    fun `strings are swallowed whole up to their end`() {
        val screen = TerminalScreen(rows = 1, cols = 10)
        screen.write("a\u001B]2;title\u001B\\b\u001BPq#1;2\u001B\\c\u001B_Gi=1\u001B\\d\u001B^x\u0007e")
        // Broken off by a new sequence, which still counts.
        screen.write("\u001B]0;half\u001B[31mf")

        assertEquals("abcdef", screen.snapshot().rows[0])
        assertEquals(0xCC0000, screen.snapshot().lines[0].style(5).foreground)
    }

    @Test
    fun `questions are answered`() {
        val screen = TerminalScreen(rows = 5, cols = 9)
        fun answer(question: String): String? {
            screen.write(question)
            return screen.takeReplies()?.decodeToString()
        }
        assertEquals("\u001B[0n", answer("\u001B[5n"))
        assertEquals("\u001B[2;3R", answer("\u001B[2;3H\u001B[6n"))
        assertEquals("\u001B[?62;22c", answer("\u001B[c"))
        assertEquals("\u001B[>0;10;1c", answer("\u001B[>c"))
        assertEquals("\u001B[8;5;9t", answer("\u001B[18t"))
        assertEquals("\u001B[?2004;2\$y", answer("\u001B[?2004\$p"))
        assertEquals("\u001B[?2004;1\$y", answer("\u001B[?2004h\u001B[?2004\$p"))
        assertEquals("\u001B[?1016;0\$y", answer("\u001B[?1016\$p"))
        assertEquals("\u001B]11;rgb:0000/0000/0000\u0007", answer("\u001B]11;?\u0007"))
        assertEquals("\u001B]10;rgb:ecec/ecec/ecec\u001B\\", answer("\u001B]10;?\u001B\\"))
        assertEquals("\u001BP0+r\u001B\\", answer("\u001BP+q4d73\u001B\\"))
        assertNull(answer("\u001B[?u\u001B]11;#ffffff\u0007text"))
        assertEquals("text", screen.snapshot().rows[1].trim())
    }

    // ------------------------------------------------------------- frames

    @Test
    fun `a frame is held back until it is whole, but not for ever`() {
        var now = 0L
        val screen = TerminalScreen(rows = 1, cols = 5, clock = { now })
        screen.write("old")
        screen.write("\u001B[?2026h\r\u001B[Kne")
        assertEquals("old", screen.snapshot().rows[0])
        assertTrue(screen.holdsFrame)

        screen.write("w\u001B[?2026l")
        assertEquals("new", screen.snapshot().rows[0])
        assertFalse(screen.holdsFrame)

        screen.write("\u001B[?2026h\rNEW")
        now += 1_000
        assertEquals("NEW", screen.snapshot().rows[0])
    }

    @Test
    fun `rows not drawn on stay the same objects`() {
        val screen = TerminalScreen(rows = 3, cols = 5)
        screen.write("a\r\nb")
        val before = screen.snapshot()
        assertSame(before, screen.snapshot())

        screen.write("c")
        val after = screen.snapshot()
        assertSame(before.lines[0], after.lines[0])
        assertNotSame(before.lines[1], after.lines[1])
        assertEquals("b", before.rows[1])
    }

    @Test
    fun `a lower screen keeps the line with the cursor`() {
        val screen = TerminalScreen(rows = 5, cols = 5)
        screen.write("1\r\n2\r\n3\r\n4\r\n5\u001B[4;1H")
        screen.resize(rows = 3, cols = 5)

        assertEquals(listOf("2", "3", "4"), screen.snapshot().rows)
        assertEquals(2, screen.snapshot().cursorRow)

        // With the cursor near the top it is the end that goes.
        screen.write("\u001B[1;1H")
        screen.resize(rows = 2, cols = 5)
        assertEquals(listOf("2", "3"), screen.snapshot().rows)
        screen.resize(rows = 3, cols = 5)
        assertEquals(listOf("2", "3", ""), screen.snapshot().rows)
    }

    // ------------------------------------------------------ real programs

    /**
     * What nano and vim really send (recorded at a terminal of this size while editing a small
     * script), against what another terminal emulator, pyte, shows of it. After the rows of text
     * come as many that say how each cell looks (r inverse, b with a background, c coloured), and
     * the cursor.
     */
    @Test
    fun `nano looks as in another terminal`() = compare("nano", rows = 40)

    @Test
    fun `vim looks as in another terminal`() = compare("vim", rows = 24)

    private fun compare(name: String, rows: Int) {
        val bytes = resource("$name.bin")
        val expected = resource("$name.txt").decodeToString().lines()
        // In pieces of an odd size, as a pipe may cut them.
        val screen = TerminalScreen(rows, cols = 64)
        for (at in bytes.indices step 61) screen.feed(bytes.copyOfRange(at, minOf(at + 61, bytes.size)))

        val shown = screen.snapshot()
        val looks = shown.lines.map { line ->
            (0 until line.cols).joinToString("") { col ->
                val style = line.style(col)
                when {
                    style.inverse -> "r"
                    style.background >= 0 -> "b"
                    style.foreground >= 0 && line.code(col) > ' '.code -> "c"
                    else -> "."
                }
            }.trimEnd('.')
        }
        val text = shown.rows.map { java.text.Normalizer.normalize(it, java.text.Normalizer.Form.NFC) }
        assertEquals(expected.take(rows * 2 + 1), text + looks + "${shown.cursorRow} ${shown.cursorCol}")
    }

    private fun resource(name: String): ByteArray = javaClass.getResourceAsStream("/screen/$name")!!.use { it.readBytes() }

    @Test
    fun `nothing a program sends breaks the screen`() {
        val random = java.util.Random(7)
        val finals = "ABCDEFGHIJKLMPSTXZ@`abcdefghlmnpqrstu"
        val pieces = listOf("a", "\u4F60", "\u0301", "\uD83D\uDE00", "\r", "\n", "\t", "\b", "\u001B7", "\u001B8", "\u001BM", "\u001BD", "\u001B(0", "\u001B#8")
        val screen = TerminalScreen(rows = 6, cols = 7)
        repeat(40_000) {
            when (random.nextInt(20)) {
                0 -> screen.resize(1 + random.nextInt(9), 1 + random.nextInt(12))
                1 -> screen.write("\u001B[?${listOf(6, 7, 1049, 2026)[random.nextInt(4)]}${if (random.nextBoolean()) "h" else "l"}")
                in 2..9 -> screen.write("\u001B[${random.nextInt(12)};${random.nextInt(12)}${finals[random.nextInt(finals.length)]}")
                else -> screen.write(pieces[random.nextInt(pieces.size)])
            }
            val shown = screen.snapshot()
            assertTrue(shown.cursorRow in shown.lines.indices && shown.cursorCol in 0 until shown.cols)
            for (line in shown.lines) for (col in 0 until line.cols) {
                val wide = line.code(col) >= 0x1100 && cellWidth(line.code(col)) == 2
                val tail = col + 1 < line.cols && line.code(col + 1) == ScreenRow.TAIL
                assertEquals(wide, tail)
            }
            assertTrue(shown.lines.none { it.code(0) == ScreenRow.TAIL })
        }
    }

    private fun ByteArray?.shown() = this?.toString(Charsets.ISO_8859_1)

    @Test
    fun `each form of the mouse has its own bytes`() {
        val screen = TerminalScreen(rows = 30, cols = 300)
        assertNull(screen.press(MouseButton.LEFT, 0, 0))
        screen.write("\u001B[?1049h")
        assertNull(screen.press(MouseButton.LEFT, 0, 0))
        screen.write("\u001B[?1000h")
        assertEquals("\u001B[M !!\u001B[M#!!", screen.press(MouseButton.LEFT, 0, 0).shown())
        // The oldest form has no way to name a cell this far.
        assertNull(screen.press(MouseButton.LEFT, 1, 250))
        screen.write("\u001B[?1006h")
        assertEquals("\u001B[<0;251;2M\u001B[<0;251;2m", screen.press(MouseButton.LEFT, 1, 250).shown())
        assertEquals("\u001B[<1;3;2M\u001B[<1;3;2m", screen.press(MouseButton.MIDDLE, 1, 2).shown())
        screen.write("\u001B[?1006l\u001B[?1015h")
        assertEquals("\u001B[32;251;2M\u001B[35;251;2M", screen.press(MouseButton.LEFT, 1, 250).shown())
        screen.write("\u001B[?1015l\u001B[?1000l\u001B[?9h")
        assertEquals("\u001B[M !!", screen.press(MouseButton.LEFT, 0, 0).shown())
        // Beside the grid counts as its edge.
        screen.write("\u001B[?1006h\u001B[?1003h")
        assertEquals("\u001B[<0;300;30M\u001B[<0;300;30m", screen.press(MouseButton.LEFT, 99, 999).shown())
    }

    @Test
    fun `the right button is pressed, moved and let go`() {
        val screen = TerminalScreen(rows = 30, cols = 100)
        screen.write("\u001B[?1049h")
        fun right(move: PointerMove, row: Int, col: Int) = screen.pointer(move, MouseButton.RIGHT, row, col).shown()
        assertNull(right(PointerMove.DOWN, 0, 0))
        screen.write("\u001B[?1000h\u001B[?1006h")
        assertEquals("\u001B[<2;3;2M", right(PointerMove.DOWN, 1, 2))
        // Moves are for a program that asked for them.
        assertNull(right(PointerMove.HELD, 1, 3))
        assertEquals("\u001B[<2;4;2m", right(PointerMove.UP, 1, 3))
        screen.write("\u001B[?1002h")
        assertEquals("\u001B[<34;4;2M", right(PointerMove.HELD, 1, 3))
        screen.write("\u001B[?1006l")
        assertEquals("\u001B[M\"!!", right(PointerMove.DOWN, 0, 0))
        assertEquals("\u001B[M#!!", right(PointerMove.UP, 0, 0))
    }

    @Test
    fun `dragging turns the wheel, or presses the arrows without a mouse`() {
        val screen = TerminalScreen(rows = 10, cols = 20)
        assertNull(screen.scroll(0, 0, 3))
        screen.write("\u001B[?1049h")
        assertEquals("\u001B[A\u001B[A", screen.scroll(0, 0, -2).shown())
        screen.write("\u001B[?1h")
        assertEquals("\u001BOB", screen.scroll(0, 0, 1).shown())
        screen.write("\u001B[?1007l")
        assertNull(screen.scroll(0, 0, 1))
        screen.write("\u001B[?1000h\u001B[?1006h")
        assertNull(screen.scroll(0, 0, 2))
        assertEquals("\u001B[<65;1;1M", screen.scroll(0, 0, 2).shown())
        // Turned round, what was left over is forgotten.
        assertNull(screen.scroll(0, 0, -2))
        assertEquals("\u001B[<64;1;1M", screen.scroll(0, 0, -1).shown())
    }

    @Test
    fun `the mouse is asked about, handed on and forgotten`() {
        val screen = TerminalScreen(rows = 3, cols = 9)
        screen.write("\u001B[?1000h\u001B[?1006h\u001B[?1049h\u001B[?1000\$p\u001B[?1002\$p\u001B[?1016\$p")
        assertEquals("\u001B[?1000;1\$y\u001B[?1002;2\$y\u001B[?1016;0\$y", screen.takeReplies().shown())
        val other = TerminalScreen(rows = 3, cols = 9)
        other.write(screen.programModes()!!)
        assertEquals(screen.press(MouseButton.LEFT, 1, 1).shown(), other.press(MouseButton.LEFT, 1, 1).shown())
        screen.reset()
        assertNull(screen.press(MouseButton.LEFT, 1, 1))
    }
}
