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
}
