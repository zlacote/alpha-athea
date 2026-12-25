package iatheiya.ayana.screen

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Test

class BoxDrawingTest {

    private fun lines(char: Char) = char.code.let {
        listOf(BoxDrawing.up(it), BoxDrawing.right(it), BoxDrawing.down(it), BoxDrawing.left(it))
    }

    @Test
    fun `lines go where the character says`() {
        assertEquals(listOf(0, 1, 0, 1), lines('\u2500'))
        assertEquals(listOf(0, 1, 1, 0), lines('\u250C'))
        assertEquals(listOf(2, 2, 2, 2), lines('\u254B'))
        assertEquals(listOf(3, 3, 3, 0), lines('\u2560'))
        assertEquals(listOf(0, 3, 1, 0), lines('\u2552'))
        assertEquals(listOf(1, 0, 0, 1), lines('\u256F'))
        assertEquals(listOf(1, 0, 2, 0), lines('\u257D'))
        assertFalse(BoxDrawing.isLines(0x2571))
    }
}
