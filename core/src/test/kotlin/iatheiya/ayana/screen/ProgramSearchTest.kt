package iatheiya.ayana.screen

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class ProgramSearchTest {

    private fun keys(vararg arguments: String) = ProgramSearch.of(arguments.toList())?.keys

    @Test
    fun `each program has its own keys`() {
        assertEquals(listOf("\u0017"), keys("nano", "a.txt"))
        assertEquals(listOf("\u001B", "/"), keys("/usr/bin/vim.tiny"))
        assertEquals(listOf("/"), keys("pager"))
        assertEquals(listOf("/"), keys("htop"))
        assertEquals(listOf("\u001B[18~"), keys("mcedit", "a"))
    }

    @Test
    fun `the program behind another one is found`() {
        assertEquals(listOf("\u0017"), keys("sudo", "-E", "nano", "a.txt"))
        assertEquals(listOf("/"), keys("python3.11", "/usr/bin/ranger"))
        assertEquals(listOf("/"), keys("env", "LANG=C", "less"))
        assertNull(keys("node", "/usr/bin/opencode"))
        assertNull(keys("bash"))
        assertNull(keys())
    }

    @Test
    fun `of a command line the last command counts`() {
        assertEquals(listOf("/"), ProgramSearch.ofCommand("cat a | less")?.keys)
        assertEquals(listOf("\u0017"), ProgramSearch.ofCommand("vim a && EDITOR=x nano  b\n")?.keys)
        assertNull(ProgramSearch.ofCommand("nano a; opencode"))
        assertNull(ProgramSearch.ofCommand(""))
    }
}
