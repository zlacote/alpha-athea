package iatheiya.ayana.parse

import iatheiya.ayana.text.Rgb
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class SgrStateTest {

    @Test
    fun `empty body is a full reset`() {
        val sgr = SgrState()
        sgr.applySgr("1;31")
        assertEquals(Rgb(0xFFCC0000), sgr.foreground)
        assertTrue(sgr.bold)

        sgr.applySgr("")
        assertNull(sgr.foreground)
        assertFalse(sgr.bold)
    }

    @Test
    fun `zero code resets too`() {
        val sgr = SgrState()
        sgr.applySgr("4;32")
        sgr.applySgr("0")
        assertNull(sgr.foreground)
        assertFalse(sgr.underline)
    }

    @Test
    fun `chat attributes round trip`() {
        val sgr = SgrState()
        sgr.applySgr("1;31;44")
        assertEquals(Rgb(0xFFCC0000), sgr.foreground)
        assertEquals(Rgb(0xFF0000CC), sgr.background)
        assertTrue(sgr.bold)

        // 22 clears weight without touching colour, which is the pair that
        // terminates a bold run in real output.
        sgr.applySgr("22")
        assertFalse(sgr.bold)
        assertEquals(Rgb(0xFFCC0000), sgr.foreground)
    }

    @Test
    fun `grid only attributes are tracked`() {
        val sgr = SgrState()
        sgr.applySgr("3;4;7;9")
        assertTrue(sgr.italic)
        assertTrue(sgr.underline)
        assertTrue(sgr.reverse)
        assertTrue(sgr.strikethrough)

        sgr.applySgr("23;24;27;29")
        assertFalse(sgr.italic)
        assertFalse(sgr.underline)
        assertFalse(sgr.reverse)
        assertFalse(sgr.strikethrough)
    }

    @Test
    fun `256 colour cube and greyscale resolve`() {
        val sgr = SgrState()
        sgr.applySgr("38;5;196")
        // Index 196 is the top of the cube: r=5 -> 255, g=b=0.
        assertEquals(Rgb(0xFFFF0000), sgr.foreground)

        sgr.applySgr("48;5;232")
        // First greyscale step.
        assertEquals(Rgb(0xFF080808), sgr.background)

        sgr.applySgr("38;5;15")
        assertEquals(Rgb(0xFFFFFFFF), sgr.foreground)
    }

    @Test
    fun `truecolour is resolved`() {
        val sgr = SgrState()
        sgr.applySgr("38;2;18;52;86")
        assertEquals(Rgb(0xFF123456), sgr.foreground)
    }

    @Test
    fun `default foreground clears without touching background`() {
        val sgr = SgrState()
        sgr.applySgr("31;42")
        sgr.applySgr("39")
        assertNull(sgr.foreground)
        assertEquals(Rgb(0xFF00CC00), sgr.background)
    }

    @Test
    fun `unparseable codes are ignored rather than fatal`() {
        val sgr = SgrState()
        sgr.applySgr("38;5")
        sgr.applySgr("nonsense;31")
        assertEquals(Rgb(0xFFCC0000), sgr.foreground)
    }

    @Test
    fun `numbers joined by colons belong together`() {
        val sgr = SgrState()
        sgr.applySgr("4:3;38:2::1:2:3;48:5:196;58:2::9:9:9")
        assertTrue(sgr.underline)
        assertEquals(Rgb(0xFF010203), sgr.foreground)
        assertEquals(Rgb(0xFFFF0000), sgr.background)
        assertFalse(sgr.bold)
        sgr.applySgr("4:0;38:2:4:5:6")
        assertFalse(sgr.underline)
        assertEquals(Rgb(0xFF040506), sgr.foreground)
    }

    @Test
    fun `the colour of an underline is not taken for attributes`() {
        val sgr = SgrState()
        sgr.applySgr("58;5;1;58;2;3;4;7;9")
        assertFalse(sgr.bold || sgr.italic || sgr.underline || sgr.reverse)
        assertTrue(sgr.strikethrough)
    }

    @Test
    fun `an empty number is a zero`() {
        val sgr = SgrState()
        sgr.applySgr("1")
        sgr.applySgr(";31")
        assertFalse(sgr.bold)
        assertEquals(Rgb(0xFFCC0000), sgr.foreground)
    }
}
