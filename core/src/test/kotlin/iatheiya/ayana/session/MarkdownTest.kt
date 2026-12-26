package iatheiya.ayana.session

import org.junit.Assert.assertEquals
import org.junit.Test

class MarkdownTest {

    /** The pieces as `style:words`, a `?` after those a shell may have a use for. */
    private fun pieces(text: String) = markdownOf(text).pieces.map {
        val words = text.substring(it.start + it.opening, it.end - it.closing)
        "${it.style.name.lowercase()}:$words" + if (it.mayBeCommand) "?" else ""
    }

    @Test
    fun `pieces of a line`() {
        assertEquals(listOf("bold:b c", "italic:d", "struck:e", "code:*f*"), pieces("A **b c** *d* ~~e~~ `*f*`"))
        assertEquals(listOf("bold:b", "bold:c"), pieces("**b**, (**c**)."))
        assertEquals(listOf("bold:a `b` c", "code:b"), pieces("**a `b` c**"))
        assertEquals(listOf("heading:Title", "bold:x"), pieces("## Title\n1. **x**").map { it.substringBefore(" **") })
    }

    @Test
    fun `signs that mean something else stay`() {
        for (plain in listOf("**", "****", "** a **", "2 * 3 * 4", "ls **/x/**", "a*b*c", "#x", "#!/bin/sh", "x **y", "`a", "**a** `".take(3))) {
            assertEquals(plain, emptyList<String>(), pieces(plain))
        }
        assertEquals(listOf("italic:old?"), pieces("rm *old*"))
        assertEquals(listOf("code:date?"), pieces("echo `date`"))
        assertEquals(listOf("bold:word"), pieces("a **word**"))
    }

    @Test
    fun `nothing is read inside a block of code`() {
        assertEquals(listOf("code_block:```\n**a**\n- b\n```", "bold:c"), pieces("```\n**a**\n- b\n```\n**c**"))
        assertEquals(listOf("code_block:```sh\n# x"), pieces("```sh\n# x"))
    }

    @Test
    fun `a dot stands for the sign of an item`() {
        assertEquals(listOf(0, 6, 15), markdownOf("+ a\n  * b\n1. c\n+d\n-e\n*.txt").dots)
        assertEquals(listOf("bold:a"), pieces("- **a** b"))
    }
}
