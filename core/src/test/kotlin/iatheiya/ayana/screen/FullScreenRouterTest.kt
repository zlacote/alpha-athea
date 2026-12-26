package iatheiya.ayana.screen

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class FullScreenRouterTest {

    private fun router() = FullScreenRouter(TerminalScreen(24, 80))

    @Test
    fun `ordinary output goes to the chat untouched`() {
        val router = router()
        assertEquals("ls\n\u001B[1mbold\u001B[0m\n", router.route("ls\n\u001B[1mbold\u001B[0m\n".toByteArray()).decodeToString())
        assertFalse(router.screen.altActive)
    }

    @Test
    fun `a switch split across two pieces is still found`() {
        val router = router()
        val first = router.route("text\u001B[?10".toByteArray()).decodeToString()
        val second = router.route("49hdrawn".toByteArray()).decodeToString()
        assertEquals("text", first + second)
        assertTrue(router.screen.altActive)

        val back = router.route("more\u001B[?1049lafter".toByteArray()).decodeToString()
        assertEquals("after", back)
        assertFalse(router.screen.altActive)
    }

    @Test
    fun `what a program sets and asks before it takes the screen counts`() {
        val router = router()
        val sent = "\u001B[?2004h\u001B[?1h\u001B]11;?\u0007\u001B[6n\u001BP+q4d73\u001B\\"
        assertEquals(sent, router.route((sent + "\u001B[?1049h").toByteArray()).decodeToString())

        assertTrue(router.screen.bracketedPaste)
        assertTrue(router.screen.applicationCursorKeys)
        assertEquals(
            "\u001B]11;rgb:0000/0000/0000\u0007\u001B[1;1R\u001BP0+r\u001B\\",
            router.screen.takeReplies()?.decodeToString(),
        )
    }

    @Test
    fun `chat text never reaches the program's screen`() {
        val router = router()
        router.route("one\u001B[2;2Htwo\u001B[?1049h\u001B[1;1Hx".toByteArray())
        assertEquals("x", router.screen.snapshot().rows[0])
        assertEquals("", router.screen.snapshot().rows[1])
    }

    @Test
    fun `one after another in one piece`() {
        val router = router()
        val chat = router.route("a\u001B[?1049hX\u001B[?1049lb\u001B[?1049hY\u001B[?1049lc".toByteArray()).decodeToString()
        assertEquals("abc", chat)
        assertFalse(router.screen.altActive)
    }

    @Test
    fun `a killed program loses the screen when the shell is back`() {
        val router = router()
        router.route("\u001B[?1049h\u001B[?1hdrawn".toByteArray())
        val chat = router.route("more\u001B]133;D;137\u0007\u001B]7;/root\u0007".toByteArray()).decodeToString()

        assertEquals("\u001B]133;D;137\u0007\u001B]7;/root\u0007", chat)
        assertFalse(router.screen.altActive)
        assertFalse(router.screen.applicationCursorKeys)
    }

    @Test
    fun `however the output is cut, the chat gets all of its own and the program all of its`() {
        val whole = "start\u001B[31m\u4F60\u001B]7;/a/b\u001B\\\u001B[?1h\u001B[?1049h\u001B[2;3Hdrawn\u001B[?1l\u001B[?1049lend\u001B[0m\n".toByteArray()
        for (size in 1..whole.size) {
            val router = router()
            val chat = java.io.ByteArrayOutputStream()
            var drawn = false
            for (at in whole.indices step size) {
                chat.write(router.route(whole.copyOfRange(at, minOf(at + size, whole.size))))
                drawn = drawn || router.screen.snapshot().rows[1] == "  drawn"
            }
            assertEquals("start\u001B[31m\u4F60\u001B]7;/a/b\u001B\\\u001B[?1hend\u001B[0m\n", chat.toByteArray().decodeToString())
            assertFalse(router.screen.altActive)
            if (size < 6) assertTrue(drawn)
        }
    }

    @Test
    fun `a program on the screen copies, however long the text is, and is not told what is on the clipboard`() {
        fun code(text: String) = java.util.Base64.getEncoder().encodeToString(text.toByteArray())
        val router = router()
        router.route("\u001B]52;c;${code("from the chat")}\u0007".toByteArray())
        assertEquals(null, router.screen.copied)

        val long = "line \u00e9\n".repeat(5000)
        router.route("\u001B[?1049h\u001B]52;c;${code(long)}\u001B\\shown".toByteArray())
        assertEquals(long, router.screen.copied)
        assertEquals("shown", router.screen.snapshot().rows[0])

        router.screen.copied = null
        router.route("\u001B]52;c;?\u0007\u001B]52;c;not base64!\u0007".toByteArray())
        assertEquals(null, router.screen.copied)
        assertEquals(null, router.screen.takeReplies())
    }
}
