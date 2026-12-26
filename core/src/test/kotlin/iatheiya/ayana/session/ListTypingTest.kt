package iatheiya.ayana.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class ListTypingTest {

    /** Enter at the bar in [text]; the answer has the bar where the cursor is then. */
    private fun enter(text: String): String? {
        val at = text.indexOf('|')
        val typed = text.substring(0, at) + "\n" + text.substring(at + 1)
        return listAfterBreak(typed, at + 1)?.let { it.text.substring(0, it.cursor) + "|" + it.text.substring(it.cursor) }
    }

    @Test
    fun `an item is followed by the next`() {
        assertEquals("- one\n- |", enter("- one|"))
        assertEquals("a\n  + one\n  + |", enter("a\n  + one|"))
        assertEquals("1. one\n2. |", enter("1. one|"))
        assertEquals("9) one\n10) |", enter("9) one|"))
        assertEquals("* on\n* |e", enter("* on|e"))
    }

    @Test
    fun `the items below are numbered on`() {
        assertEquals("1. a\n2. |\n3. b\n4. c\nend", enter("1. a|\n2. b\n3. c\nend"))
        assertEquals("1. a\n2. |\n7. b", enter("1. a|\n7. b"))
    }

    @Test
    fun `an empty item ends the list`() {
        assertEquals("- one\n|", enter("- one\n- |"))
        assertEquals("1. a\n2. b\n|", enter("1. a\n2. b\n3. |"))
        assertEquals("|\nend", enter("- |\nend"))
    }

    @Test
    fun `anything else is a plain line break`() {
        for (plain in listOf("ls|", "-la|", "1.5 x|", "|- one", "- |one", "", "a -\n|").filter { '|' in it }) {
            assertNull(plain, enter(plain))
        }
        assertNull(listAfterBreak("- a", 3))
        assertNull(listAfterBreak("", 0))
    }

    @Test
    fun `a dot stands for the sign of an item`() {
        assertEquals(0, bulletIn("+ a"))
        assertEquals(2, bulletIn("  * "))
        assertEquals(-1, bulletIn("1. a"))
        assertEquals(-1, bulletIn("-a"))
        assertEquals(-1, bulletIn("**a** b"))
    }
}
