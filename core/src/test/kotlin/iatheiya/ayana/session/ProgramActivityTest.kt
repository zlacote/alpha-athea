package iatheiya.ayana.session

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class ProgramActivityTest {
    private val activity = ProgramActivity()

    private fun draw(times: LongProgression) = times.map { activity.drawn(it); activity.working }

    @Test
    fun `a spinner is work until it stops`() {
        val seen = draw(0L..5_000L step 120)
        assertFalse(seen.first())
        assertTrue(seen.last())
        assertEquals(4_920L + 1_500L, activity.look(5_000L))
        assertNull(activity.look(6_420L))
        assertFalse(activity.working)
    }

    @Test
    fun `a blinking cursor and a clock are not`() {
        assertFalse(draw(0L..20_000L step 530).any { it })
        assertFalse(draw(30_000L..60_000L step 1_000).any { it })
    }

    @Test
    fun `what answers the keys is not, however long they are pressed`() {
        for (now in 0L..6_000L step 50) {
            activity.touched(now)
            activity.drawn(now + 10)
            assertFalse(activity.working)
        }
    }

    @Test
    fun `typing into a program at work does not stop it`() {
        draw(0L..2_000L step 100)
        activity.touched(2_050L)
        activity.drawn(2_100L)
        assertTrue(activity.working)
    }

    @Test
    fun `work goes on over a short pause`() {
        draw(0L..2_000L step 100)
        assertTrue(draw(3_200L..3_200L step 1).single())
    }
}
