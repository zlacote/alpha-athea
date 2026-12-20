package iatheiya.ayana.session

import iatheiya.ayana.core.model.CommandBlock
import iatheiya.ayana.core.model.OutputBlock
import iatheiya.ayana.core.terminal.EngineEvent
import iatheiya.ayana.core.terminal.TerminalEngine
import iatheiya.ayana.data.AyanaStorage
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.TestScope
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import kotlinx.coroutines.flow.first
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

@OptIn(ExperimentalCoroutinesApi::class)
class WorkspaceTest {

    @get:Rule
    val tmp = TemporaryFolder()

    private val started = mutableListOf<FakeEngine>()

    private fun TestScope.workspace(
        storage: AyanaStorage = AyanaStorage(tmp.root),
        markless: Boolean = false,
    ): Workspace =
        Workspace(
            storage = storage,
            scope = backgroundScope,
            engines = { FakeEngine(reportsCommandEnds = !markless).also { started += it } },
            defaultSessionName = { "Session $it" },
            dispatcher = StandardTestDispatcher(testScheduler),
        ).also { runCurrent() }

    @Test
    fun `submitted command reaches the shell and the transcript`() = runTest {
        val ws = workspace()
        ws.updateDraft("ls -la")
        assertTrue(ws.sendDraft())

        assertEquals(listOf("ls -la\n"), started.single().written)
        val session = ws.state.value.sessions.single()
        assertEquals("", ws.composer.value.draft)
        assertEquals("ls -la", (session.blocks.single().block as CommandBlock).text)
    }

    @Test
    fun `history suggests the newest command that extends the draft`() = runTest {
        val ws = workspace()
        ws.updateDraft("git status")
        ws.sendDraft()
        ws.updateDraft("git log")
        ws.sendDraft()

        ws.updateDraft("git")
        assertEquals("git log", ws.composer.value.suggestion)
        ws.acceptSuggestion()
        assertEquals("git log", ws.composer.value.draft)
    }

    @Test
    fun `a prepared command waits in the composer on its own line`() = runTest {
        val ws = workspace()
        ws.updateDraft("Something")
        ws.placeCommand("cp '/x/a.txt' ./")

        assertEquals("Something\ncp '/x/a.txt' ./", ws.composer.value.draft)
        assertTrue(started.single().written.isEmpty())
    }

    @Test
    fun `a prepared command runs at once when the setting says so`() = runTest {
        val ws = workspace()
        ws.updateSettings { it.copy(attachSendsNow = true) }
        ws.updateDraft("Something")
        ws.placeCommand("cp '/x/a.txt' ./")

        assertEquals(listOf("cp '/x/a.txt' ./\n"), started.single().written)
        assertEquals("Something", ws.composer.value.draft)
    }

    @Test
    fun `a path goes after a space on the same line`() = runTest {
        val ws = workspace()
        ws.updateDraft("ls")
        ws.placePath("'/data/a b.txt'")

        assertEquals("ls '/data/a b.txt'", ws.composer.value.draft)
    }

    @Test
    fun `shell output reaches the transcript after the refresh tick`() = runTest {
        val ws = workspace()
        ws.updateDraft("echo hi")
        ws.sendDraft()

        started.single().printOutput("hi\n")
        runCurrent() // the batch worker takes the output
        advanceTimeBy(200) // the refresh loop publishes it (100 ms tick)

        val output = ws.state.value.sessions.single().blocks.last().block as OutputBlock
        assertEquals("hi\n", output.text)
    }

    @Test
    fun `without command marks each submission opens its own output below it`() = runTest {
        val ws = workspace(markless = true)
        ws.updateDraft("pkg")
        ws.sendDraft()
        started.single().printOutput("first\n")
        runCurrent()
        advanceTimeBy(200)

        ws.updateDraft("ls")
        ws.sendDraft()
        started.single().printOutput("second\n")
        runCurrent()
        advanceTimeBy(200)

        val texts = ws.state.value.sessions.single().blocks.map { view ->
            when (val block = view.block) {
                is CommandBlock -> block.text
                is OutputBlock -> block.text
                else -> error("unexpected block $block")
            }
        }
        assertEquals(listOf("pkg", "first\n", "ls", "second\n"), texts)
    }

    @Test
    fun `a full-screen program takes the session and gets typed text as raw input`() = runTest {
        val ws = workspace(markless = true)
        started.single().printOutput("\u001B[?1049h")
        runCurrent()
        advanceTimeBy(200)

        assertNotNull(ws.state.value.sessions.single().fullScreen)
        ws.updateDraft("ihi")
        assertTrue(ws.sendDraft())

        assertEquals(listOf("ihi\r"), started.single().written)
        assertTrue(ws.state.value.sessions.single().blocks.isEmpty())
    }

    @Test
    fun `the full screen ends when the program leaves the alternate screen`() = runTest {
        val ws = workspace(markless = true)
        started.single().printOutput("\u001B[?1049h")
        runCurrent()
        advanceTimeBy(200)
        started.single().printOutput("\u001B[?1049l")
        runCurrent()
        advanceTimeBy(200)

        assertNull(ws.state.value.sessions.single().fullScreen)
    }

    @Test
    fun `a full-screen program works with a shell that reports command ends`() = runTest {
        val ws = workspace()
        started.single().printOutput("before\n\u001B[?1049hdrawn\u001B[?1049lafter\n")
        runCurrent()
        advanceTimeBy(200)

        val text = ws.state.value.sessions.single().blocks
            .mapNotNull { (it.block as? OutputBlock)?.text }.joinToString("")
        assertEquals("before\nafter\n", text)
        assertNull(ws.state.value.sessions.single().fullScreen)
    }

    @Test
    fun `restored chats start their shells only when opened`() = runTest {
        val storage = AyanaStorage(tmp.root)
        val first = workspace(storage)
        first.newSession()
        first.persistTransientState()
        first.close()
        started.clear()

        val ws = workspace(storage)
        assertEquals(1, started.size)
        val current = ws.state.value.currentSessionId
        val other = ws.state.value.sessions.first { it.id != current }.id
        ws.selectSession(other)
        assertEquals(2, started.size)
    }

    @Test
    fun `favourites are unique by text and survive a restart`() = runTest {
        val storage = AyanaStorage(tmp.root)
        val ws = workspace(storage)
        ws.addFavorite("ls -la")
        ws.addFavorite("ls -la")
        ws.addFavorite("pwd")
        assertEquals(listOf("ls -la", "pwd"), ws.state.value.favorites.map { it.text })
        ws.persistTransientState()

        val reopened = workspace(storage)
        assertEquals(listOf("ls -la", "pwd"), reopened.state.value.favorites.map { it.text })
    }

    @Test
    fun `the shell directory shows as the prompt and survives a restart`() = runTest {
        val storage = AyanaStorage(tmp.root)
        val ws = workspace(storage)
        ws.updateDraft("cd sub")
        ws.sendDraft()
        val home = storage.shellHome().canonicalPath
        started.single().printOutput("\u001B]133;D;0\u0007\u001B]7;$home/sub\u0007")
        runCurrent()
        advanceTimeBy(200)
        assertEquals("~/sub", ws.state.value.sessions.single().directory)
        ws.close()

        // The stored session is projected while the new workspace is being built.
        val reopened = workspace(storage)
        assertEquals("~/sub", reopened.state.value.sessions.single().directory)
    }

    @Test
    fun `deleting the current session selects its neighbour`() = runTest {
        val ws = workspace()
        ws.newSession()
        ws.newSession()
        assertEquals(listOf(1L, 2L, 3L), ws.state.value.sessions.map { it.id })

        ws.selectSession(2L)
        ws.deleteSession(2L)

        assertEquals(3L, ws.state.value.currentSessionId)
        assertEquals(listOf(1L, 3L), ws.state.value.sessions.map { it.id })
    }

    @Test
    fun `a session put away comes back where it was, or goes for good`() = runTest {
        val ws = workspace()
        ws.newSession()
        ws.newSession()
        ws.selectSession(2L)

        ws.putAwaySession(2L)
        assertEquals(3L, ws.state.value.currentSessionId)
        assertEquals(listOf(1L, 3L), ws.state.value.sessions.map { it.id })

        ws.bringBackSession(2L)
        assertEquals(listOf(1L, 2L, 3L), ws.state.value.sessions.map { it.id })

        ws.putAwaySession(2L)
        ws.deleteSession(2L)
        ws.bringBackSession(2L)
        assertEquals(listOf(1L, 3L), ws.state.value.sessions.map { it.id })
    }

    @Test
    fun `a long chat opens with its last stretch and reads the rest upward`() = runTest {
        val storage = AyanaStorage(tmp.root)
        val first = workspace(storage, markless = true)
        repeat(100) { n ->
            first.updateDraft("echo $n")
            first.sendDraft()
        }
        first.persistTransientState()
        first.close()

        val ws = workspace(storage, markless = true)
        val opened = ws.state.value.sessions.single()
        assertEquals(40, opened.blocks.size)
        assertEquals("echo 60", (opened.blocks.first().block as CommandBlock).text)
        assertTrue(opened.hasEarlier)

        ws.loadEarlier()
        runCurrent()
        val more = ws.state.value.sessions.single()
        assertEquals(80, more.blocks.size)
        assertEquals("echo 20", (more.blocks.first().block as CommandBlock).text)

        ws.loadEarlier()
        runCurrent()
        val all = ws.state.value.sessions.single()
        assertEquals((0 until 100).map { "echo $it" }, all.blocks.map { (it.block as CommandBlock).text })
        assertTrue(!all.hasEarlier)
        // Sending goes on below everything, numbered after the last command ever sent.
        ws.updateDraft("echo next")
        assertTrue(ws.sendDraft())
        assertEquals("cmd-101", ws.state.value.sessions.single().blocks.last().block.id)
    }

    /** A chat of 62 commands, two of them with "needle" (the first and the last), reopened. */
    private fun TestScope.reopenedChatWithNeedles(): Workspace {
        val storage = AyanaStorage(tmp.root)
        val first = workspace(storage, markless = true)
        first.updateDraft("needle")
        first.sendDraft()
        repeat(60) { n ->
            first.updateDraft("echo $n")
            first.sendDraft()
        }
        first.updateDraft("echo needle again")
        first.sendDraft()
        first.persistTransientState()
        first.close()
        val ws = workspace(storage, markless = true)
        assertTrue(ws.state.value.sessions.single().hasEarlier)
        ws.enterSearch()
        return ws
    }

    @Test
    fun `up from the oldest message read reads back for an older one, then goes round`() = runTest {
        val ws = reopenedChatWithNeedles()
        // What is read holds only the newer message: it is shown first.
        assertEquals("cmd-62", ws.setSearchQuery("needle")?.blockId)
        // Up from it: the older one is found by reading back.
        assertEquals(null, ws.previousSearchMatch())
        runCurrent()
        val search = ws.state.value.search!!
        assertEquals(listOf("cmd-1", "cmd-62"), search.matchBlockIds)
        assertEquals("cmd-1", search.current?.blockId)
        assertTrue(!ws.state.value.sessions.single().searchingBack)
        // At the oldest, with nothing left to read, up goes round to the newest, and down round back.
        assertEquals("cmd-62", ws.previousSearchMatch()?.blockId)
        assertEquals("cmd-1", ws.nextSearchMatch()?.blockId)
    }

    @Test
    fun `down from the newest message goes round to the oldest, reading the history to its start`() = runTest {
        val ws = reopenedChatWithNeedles()
        assertEquals("cmd-62", ws.setSearchQuery("needle")?.blockId)
        assertEquals(null, ws.nextSearchMatch())
        runCurrent()
        assertEquals("cmd-1", ws.state.value.search?.current?.blockId)
        assertTrue(!ws.state.value.sessions.single().hasEarlier)
    }

    @Test
    fun `a command typed while another runs stays below all of that answer after a restart`() = runTest {
        val storage = AyanaStorage(tmp.root)
        val first = workspace(storage)
        val shell = started.single()
        repeat(45) { n ->
            first.updateDraft("echo $n")
            first.sendDraft()
            shell.printOutput("\u001B]133;D;0\u0007")
            runCurrent()
        }
        // A long command, a second one typed while it runs, then the rest of the first answer.
        first.updateDraft("slow")
        first.sendDraft()
        shell.printOutput("part one\n")
        runCurrent()
        repeat(45) { n ->
            first.updateDraft("ahead $n")
            first.sendDraft()
        }
        shell.printOutput("part two\n")
        runCurrent()
        advanceTimeBy(200)
        first.persistTransientState()
        first.close()

        val ws = workspace(storage)
        ws.loadEarlier()
        runCurrent()
        val blocks = ws.state.value.sessions.single().blocks.map { it.block }
        val slow = blocks.indexOfFirst { it is CommandBlock && it.text == "slow" }
        val answer = blocks[slow + 1] as OutputBlock
        assertTrue(answer.text.contains("part one") && answer.text.contains("part two"))
    }

    @Test
    fun `nothing above a clear is read back`() = runTest {
        val storage = AyanaStorage(tmp.root)
        val first = workspace(storage, markless = true)
        repeat(50) { n ->
            first.updateDraft("echo $n")
            first.sendDraft()
        }
        first.clearScreen()
        first.updateDraft("after")
        first.sendDraft()
        first.persistTransientState()
        first.close()

        val ws = workspace(storage, markless = true)
        val session = ws.state.value.sessions.single()
        assertEquals(listOf("after"), session.blocks.map { (it.block as CommandBlock).text })
        assertTrue(!session.hasEarlier)
    }

    @Test
    fun `search goes from the newest message up to the oldest, and round`() = runTest {
        val ws = workspace()
        ws.updateDraft("alpha one")
        ws.sendDraft()
        ws.updateDraft("beta")
        ws.sendDraft()
        ws.updateDraft("alpha two")
        ws.sendDraft()

        ws.enterSearch()
        val first = ws.setSearchQuery("ALPHA")

        assertEquals(listOf("cmd-1", "cmd-3"), ws.state.value.search?.matchBlockIds)
        assertEquals(SearchHit("cmd-3"), first)
        assertEquals(SearchHit("cmd-1"), ws.previousSearchMatch())
        // Round from either end to the other.
        assertEquals(SearchHit("cmd-3"), ws.previousSearchMatch())
        assertEquals(SearchHit("cmd-1"), ws.nextSearchMatch())
    }

    @Test
    fun `search counts a message once, however many matches it holds`() = runTest {
        val ws = workspace()
        ws.updateDraft("echo ab; echo AB")
        ws.sendDraft()

        ws.enterSearch()
        val first = ws.setSearchQuery("ab")

        assertEquals(1, ws.state.value.search?.hits?.size)
        assertEquals(SearchHit("cmd-1"), first)
        assertEquals(SearchHit("cmd-1"), ws.nextSearchMatch())
    }

    @Test
    fun `settings are bounded and persisted with the shell path intact`() = runTest {
        val storage = AyanaStorage(tmp.root)
        val ws = workspace(storage)
        ws.updateSettings { it.copy(previewLines = 50, outputFontSizeSp = 99, shellPath = "/bin/custom") }
        ws.updateSettings { it.copy(rawStream = true) }

        val settings = ws.state.value.settings
        assertEquals(10, settings.previewLines)
        assertEquals(22, settings.outputFontSizeSp)
        assertTrue(settings.rawStream)

        // Written a moment later, off the caller's thread; at once when the app pauses.
        ws.persistTransientState()
        val reloaded = storage.loadSettings()
        assertEquals("/bin/custom", reloaded.shellPath)
        assertEquals(10, reloaded.previewLines)
    }

    @Test
    fun `a favourite goes on a line of its own`() = runTest {
        val ws = workspace()
        ws.insertOnNewLine("ls")
        assertEquals("ls", ws.composer.value.draft)
        ws.insertOnNewLine("pwd")
        assertEquals("ls\npwd", ws.composer.value.draft)
        ws.updateDraft("echo\n")
        ws.insertOnNewLine("date")
        assertEquals("echo\ndate", ws.composer.value.draft)
    }

    @Test
    fun `typing a draft keeps the transcript block list`() = runTest {
        val ws = workspace()
        ws.updateDraft("ls -la")
        ws.sendDraft()
        val before = ws.state.value.sessions.single().blocks

        val whole = ws.state.value
        ws.updateDraft("ls -la /tmp")

        assertSame(before, ws.state.value.sessions.single().blocks)
        // Nothing but the composer's own text changes as a letter is typed.
        assertSame(whole, ws.state.value)
        assertEquals("ls -la /tmp", ws.composer.value.draft)
    }

    @Test
    fun `shell exit waits in the queue until someone collects it`() = runTest {
        val ws = workspace()
        started.single().exit(3)
        runCurrent()

        assertEquals(WorkspaceEvent.ShellExited(3), ws.events.first())
    }

    /** Terminal backend that only records what was written and lets the test push output. */
    private class FakeEngine(override val reportsCommandEnds: Boolean = true) : TerminalEngine {
        private val output = MutableSharedFlow<EngineEvent>(extraBufferCapacity = 64)
        override val events: SharedFlow<EngineEvent> = output

        private val alive = MutableStateFlow(false)
        override val isAlive: StateFlow<Boolean> = alive

        val written = mutableListOf<String>()

        override fun start(initialRows: Int, initialCols: Int): Boolean {
            alive.value = true
            return true
        }

        override fun write(data: ByteArray) {
            written += data.decodeToString()
        }

        override fun resize(rows: Int, cols: Int) = Unit

        override fun terminate() {
            alive.value = false
        }

        suspend fun printOutput(text: String) {
            output.emit(EngineEvent.Output(text.toByteArray()))
        }

        suspend fun exit(code: Int) {
            output.emit(EngineEvent.Exited(code))
        }
    }

    @Test
    fun `last working directory persists and is passed back on restore`() = runTest {
        val storage = AyanaStorage(tmp.newFolder("cwd-restore"))
        val firstEngines = ArrayList<FakeEngine>()
        val ws1 = Workspace(
            storage = storage,
            scope = backgroundScope,
            engines = EngineFactory { FakeEngine().also(firstEngines::add) },
            defaultSessionName = { "Session $it" },
            dispatcher = StandardTestDispatcher(testScheduler),
            virtualHome = "/root",
        ).also { runCurrent() } // the shell's event collector subscribes
        firstEngines.single().printOutput("\u001B]133;D;0\u0007\u001B]7;/etc/apt\u0007")
        runCurrent() // the batch worker takes the output and records the directory
        advanceTimeBy(200) // the refresh loop publishes it
        ws1.persistTransientState()
        ws1.close()

        val restoredDirs = ArrayList<String?>()
        val ws2 = Workspace(
            storage = storage,
            scope = backgroundScope,
            engines = EngineFactory { FakeEngine() },
            defaultSessionName = { "Session $it" },
            dispatcher = StandardTestDispatcher(testScheduler),
            virtualHome = "/root",
            sessionEngines = { _, initialDir ->
                restoredDirs.add(initialDir)
                FakeEngine()
            },
        ).also { runCurrent() }
        assertEquals(listOf("/etc/apt"), restoredDirs)
        ws2.close()
    }
}
