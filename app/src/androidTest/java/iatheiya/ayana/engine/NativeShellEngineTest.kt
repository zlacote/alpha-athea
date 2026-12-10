package iatheiya.ayana.engine

import androidx.test.ext.junit.runners.AndroidJUnit4
import androidx.test.platform.app.InstrumentationRegistry
import iatheiya.ayana.core.terminal.EngineEvent
import java.io.File
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.async
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeoutOrNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith

/** The real shell on a real terminal: it starts, takes a command and answers. Runs on the emulator in CI. */
@RunWith(AndroidJUnit4::class)
class NativeShellEngineTest {

    @Test
    fun shellStartsAndRespondsToEcho() = runBlocking {
        val ctx = InstrumentationRegistry.getInstrumentation().targetContext
        val home = File(ctx.filesDir, "test_home_${System.currentTimeMillis()}").apply { mkdirs() }
        val rc = File(home, "mkshrc").apply { writeText("PS1=''") }
        val engine = NativeShellEngine(home.absolutePath, rc.absolutePath, "/system/bin/sh")
        assertTrue("engine should start", engine.start(24, 80))
        assertTrue(engine.isAlive.value)

        // Listening starts before the command is written, so the answer cannot slip past.
        val collected = StringBuilder()
        val answer = async(start = CoroutineStart.UNDISPATCHED) {
            withTimeoutOrNull(ANSWER_TIMEOUT_MS) {
                engine.events.first { event ->
                    if (event is EngineEvent.Output) collected.append(event.data.decodeToString())
                    collected.contains("hello_test_answer")
                }
            }
        }
        // Written in two parts, so the typed command echoed back cannot pass for the answer.
        engine.write("echo hello_test_\"answer\"\n".toByteArray())
        val got = answer.await()
        engine.terminate()
        home.deleteRecursively()

        assertTrue("no answer from the shell; it sent: $collected", got != null)
    }

    private companion object {
        const val ANSWER_TIMEOUT_MS = 10_000L
    }
}
