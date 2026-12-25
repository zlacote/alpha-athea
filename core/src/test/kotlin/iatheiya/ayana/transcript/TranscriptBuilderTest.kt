package iatheiya.ayana.transcript

import iatheiya.ayana.text.Rgb
import iatheiya.ayana.text.Span
import iatheiya.ayana.text.Style
import iatheiya.ayana.text.StyledText
import iatheiya.ayana.core.journal.JournalEvent
import iatheiya.ayana.core.model.CommandBlock
import iatheiya.ayana.core.model.OutputBlock
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class TranscriptBuilderTest {

    private fun outputEvent(text: String) =
        JournalEvent.OutputArrived(bytes = text.toByteArray(Charsets.UTF_8))

    private fun TranscriptBuilder.out(text: String) = applyOutput(StyledText(text))

    @Test
    fun `a failing command that printed nothing still shows its exit code`() {
        val builder = TranscriptBuilder.replay(
            listOf(
                JournalEvent.CommandSubmitted(1, "false", 0),
                outputEvent("\u001B]133;C\u0007\u001B]133;D;1\u0007"),
                JournalEvent.CommandSubmitted(2, "true", 0),
                outputEvent("\u001B]133;C\u0007\u001B]133;D;0\u0007"),
            ),
        )

        val blocks = builder.snapshot().blocks.map { it.block }
        assertEquals(3, blocks.size)
        assertEquals(1, (blocks[1] as OutputBlock).exitCode)
        assertTrue(blocks[2] is CommandBlock)
    }

    @Test
    fun `command and marked output produce closed block with exit code`() {
        val builder = TranscriptBuilder.replay(
            listOf(
                JournalEvent.CommandSubmitted(1, "ls", 0),
                outputEvent("\u001B]133;C\u0007total\n"),
                JournalEvent.CommandFinished(0),
            ),
        )

        val snapshot = builder.snapshot()
        assertEquals(2, snapshot.blocks.size)
        assertFalse(snapshot.running)

        val command = snapshot.blocks[0].block as CommandBlock
        assertEquals("cmd-1", command.id)
        assertEquals("ls", command.text)
        // Folded until opened; the view shows a message this short in full anyway.
        assertTrue(snapshot.blocks[0].collapsed)

        val output = snapshot.blocks[1].block as OutputBlock
        assertEquals("total\n", output.text)
        assertEquals(0, output.exitCode)
        assertFalse(output.running)
        assertFalse(snapshot.blocks[1].collapsed)
    }

    @Test
    fun `a message sent meanwhile ends the answer so far`() {
        val builder = TranscriptBuilder.replay(
            listOf(
                JournalEvent.CommandSubmitted(1, "a", 0),
                outputEvent("out1\n"),
                JournalEvent.CommandSubmitted(2, "b", 0),
            ),
        )

        val snapshot = builder.snapshot()
        val firstOutput = snapshot.blocks[1].block as OutputBlock
        assertFalse(firstOutput.running)
        assertNull(firstOutput.exitCode)
        assertEquals("out1\n", firstOutput.text)
    }

    @Test
    fun `older outputs collapse when a new command arrives`() {
        val builder = TranscriptBuilder()
        builder.applyCommandSubmitted(1, "a")
        builder.out("first\n")
        builder.applyCommandEnd(0)

        var snapshot = builder.snapshot()
        assertFalse(snapshot.blocks[1].collapsed) // newest → expanded

        builder.applyCommandSubmitted(2, "b")
        snapshot = builder.snapshot()
        assertTrue(snapshot.blocks[1].collapsed) // older → auto-collapsed
    }

    @Test
    fun `manual toggle overrides the default`() {
        val builder = TranscriptBuilder()
        val longCommand = (1..5).joinToString("\n") { "line$it" }
        builder.applyCommandSubmitted(1, longCommand)

        var view = builder.snapshot().blocks.first()
        assertTrue(view.collapsed) // folded by default

        builder.toggleExpanded(view.block.id)
        view = builder.snapshot().blocks.first()
        assertFalse(view.collapsed)

        builder.toggleExpanded(view.block.id)
        view = builder.snapshot().blocks.first()
        assertTrue(view.collapsed)
    }

    @Test
    fun `reveal forces a block open`() {
        val builder = TranscriptBuilder()
        builder.applyCommandSubmitted(1, "a")
        builder.out("x")
        builder.applyCommandEnd(0)
        builder.applyCommandSubmitted(2, "b")

        assertTrue(builder.snapshot().blocks[1].collapsed)

        builder.reveal("out-1")
        val view = builder.snapshot().blocks[1]
        assertFalse(view.collapsed)
    }

    @Test
    fun `an answer goes on below a message sent while it was running`() {
        val builder = TranscriptBuilder()
        builder.applyCommandSubmitted(1, "sleep 100")
        builder.out("started\n")
        // Typed while the first command is still executing: the shell buffers
        // these bytes, the bubble shows immediately, the first command is not
        // cancelled.
        builder.applyCommandSubmitted(2, "ls")
        builder.out("still sleeping\n")
        builder.applyCommandEnd(0)
        builder.out("file-a\n")

        val blocks = builder.snapshot().blocks.map { it.block }
        assertEquals(listOf("cmd-1", "out-1", "cmd-2", "out-2", "out-3"), blocks.map { it.id })
        assertEquals("started\n", (blocks[1] as OutputBlock).text)
        val rest = blocks[3] as OutputBlock
        assertEquals("still sleeping\n", rest.text)
        // The late exit code goes to the last part of its own answer.
        assertEquals(0, rest.exitCode)
        assertEquals("file-a\n", (blocks[4] as OutputBlock).text)
    }

    @Test
    fun `a command silent after a message still gets its exit code`() {
        val builder = TranscriptBuilder()
        builder.applyCommandSubmitted(1, "apt install x")
        builder.out("Continue? [Y/n] ")
        builder.applyCommandSubmitted(2, "n")
        builder.applyCommandEnd(1)

        val blocks = builder.snapshot().blocks.map { it.block }
        assertEquals(3, blocks.size)
        assertEquals(1, (blocks[1] as OutputBlock).exitCode)
    }

    @Test
    fun `long running output keeps its colors after trimming`() {
        val builder = TranscriptBuilder()
        builder.applyCommandSubmitted(1, "flood")
        val red = Rgb(0xFFFF0000)
        val chunk = StyledText(
            text = "x".repeat(700_000),
            spans = listOf(Span(0, 700_000, Style(foreground = red))),
        )
        builder.applyOutput(chunk)
        builder.applyOutput(chunk) // 1.4M chars, over MAX_RUNNING_CHARS

        val block = builder.snapshot().blocks.last().block as OutputBlock
        assertTrue(block.running)
        assertTrue(
            "trimming the running buffer must not drop colour spans",
            block.styled.spans.isNotEmpty(),
        )
        assertEquals(red, block.styled.spans.first().style.foreground)
    }

    @Test
    fun `blank stray output never creates a ghost block`() {
        val builder = TranscriptBuilder()
        builder.out("\n")
        builder.out("   \n")

        val snapshot = builder.snapshot()
        assertTrue(snapshot.blocks.isEmpty())
        assertFalse(snapshot.running)
    }

    @Test
    fun `replay from journal equals live building`() {
        val live = TranscriptBuilder()
        live.applyCommandSubmitted(7, "echo hi")
        live.out("hi\n")
        live.applyCommandEnd(0)

        val events = listOf(
            JournalEvent.CommandSubmitted(7, "echo hi", 42),
            outputEvent("hi\n"),
            JournalEvent.CommandFinished(0),
        )
        val replayed = TranscriptBuilder.replay(events)

        assertEquals(
            live.snapshot(),
            replayed.snapshot(),
        )
    }
}
