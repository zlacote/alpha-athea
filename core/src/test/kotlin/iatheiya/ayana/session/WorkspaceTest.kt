package iatheiya.ayana.session

import iatheiya.ayana.screen.MouseButton
import iatheiya.ayana.core.model.CommandBlock
import iatheiya.ayana.core.model.OutputBlock
import iatheiya.ayana.core.terminal.EngineEvent
import iatheiya.ayana.core.terminal.SessionSnapshots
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
import org.junit.Assert.assertFalse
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
        snapshots: SessionSnapshots? = null,
    ): Workspace =
        Workspace(
            storage = storage,
            scope = backgroundScope,
            engines = { FakeEngine(reportsCommandEnds = !markless).also { started += it } },
            defaultSessionName = { "Session $it" },
            dispatcher = StandardTestDispatcher(testScheduler),
            snapshots = snapshots,
            clock = { testScheduler.currentTime },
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
    fun `a prepared command waits in the composer set apart`() = runTest {
        val ws = workspace()
        ws.updateDraft("Something")
        ws.placeCommand("cp '/x/a.txt' ./")

        assertEquals("Something\n\ncp '/x/a.txt' ./", ws.composer.value.draft)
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
    fun `the arrows walk what was sent unless a program chooses with them`() = runTest {
        val ws = workspace()
        val shell = started.single()
        suspend fun prints(text: String) {
            shell.printOutput(text)
            advanceTimeBy(200)
            runCurrent()
        }
        shell.readsLines = true
        assertTrue(ws.arrowsAreComposers())
        // A program that reads every key and waits for a line, its cursor in sight.
        shell.readsLines = false
        prints(">>> ")
        assertTrue(ws.arrowsAreComposers())
        // One that lets the user choose.
        prints("\u001B[?25l")
        assertTrue(!ws.arrowsAreComposers())
        ws.updateDraft("half a word")
        assertTrue(ws.arrowsAreComposers())
        ws.updateDraft("")
        prints("\u001B[?25h\u001B[?1049h")
        assertTrue(!ws.arrowsAreComposers())
        // What was sent to it is there to bring back.
        ws.updateDraft("a question")
        ws.sendDraft()
        assertEquals("a question", ws.commandHistory().last())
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
        // It was open: it is open again.
        assertEquals(2L, ws.state.value.currentSessionId)

        // One put away from the list, another open: that one stays open.
        ws.putAwaySession(1L)
        ws.bringBackSession(1L)
        assertEquals(2L, ws.state.value.currentSessionId)

        ws.putAwaySession(2L)
        ws.deleteSession(2L)
        ws.bringBackSession(2L)
        assertEquals(listOf(1L, 3L), ws.state.value.sessions.map { it.id })
    }

    @Test
    fun `the only session put away comes back without the new one in its place`() = runTest {
        val ws = workspace()
        ws.putAwaySession(1L)
        assertEquals(listOf(2L), ws.state.value.sessions.map { it.id })
        ws.bringBackSession(1L)
        assertEquals(listOf(1L), ws.state.value.sessions.map { it.id })
        assertEquals(1L, ws.state.value.currentSessionId)
    }

    @Test
    fun `a command that prints nothing shows as running until it ends`() = runTest {
        val ws = workspace()
        ws.updateDraft("sleep 5")
        ws.sendDraft()
        assertTrue(!ws.state.value.sessions.single().running)
        advanceTimeBy(500)
        assertTrue(ws.state.value.sessions.single().running)
        started.single().printOutput("\u001B]133;D;0\u0007")
        runCurrent()
        advanceTimeBy(200)
        assertTrue(!ws.state.value.sessions.single().running)
    }

    @Test
    fun `keys go to the shell only while something reads them`() = runTest {
        val ws = workspace()
        started.single().readsLines = true
        assertTrue(!ws.takesKeys())
        started.single().readsLines = false
        assertTrue(ws.takesKeys())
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
    fun `commands typed while another runs part its answer the same after a restart`() = runTest {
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
        assertEquals("part one\n", (blocks[slow + 1] as OutputBlock).text)
        assertEquals("part two\n", (blocks.last() as OutputBlock).text)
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
    fun `a favourite is set apart from what is written`() = runTest {
        val ws = workspace()
        ws.insertApart("ls")
        assertEquals("ls", ws.composer.value.draft)
        ws.insertApart("pwd")
        assertEquals("ls\n\npwd", ws.composer.value.draft)
        ws.updateDraft("echo\n")
        ws.insertApart("date")
        assertEquals("echo\n\ndate", ws.composer.value.draft)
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

    /** Snapshots that only count, with some chats in the last one. */
    private class FakeSnapshots(private val saved: Set<Long> = emptySet()) : SessionSnapshots {
        val asked = mutableListOf<Boolean>()
        override fun savedSessions(): Set<Long> = saved
        override fun save(ifUsed: Boolean): SessionSnapshots.Result {
            asked += ifUsed
            return if (ifUsed) SessionSnapshots.Result.Same else SessionSnapshots.Result.Saved(0L)
        }
    }

    private fun TestScope.workspaceWith(snapshots: FakeSnapshots, storage: AyanaStorage = AyanaStorage(tmp.root), goneOn: MutableList<Long> = mutableListOf()) =
        Workspace(
            storage = storage,
            scope = backgroundScope,
            engines = { FakeEngine() },
            defaultSessionName = { "Session $it" },
            dispatcher = StandardTestDispatcher(testScheduler),
            sessionEngines = { id, _, _, goOn ->
                if (goOn) goneOn += id
                FakeEngine().also { started += it }
            },
            snapshots = snapshots,
        ).also { runCurrent() }

    @Test
    fun `a snapshot is taken on leaving only after something was done`() = runTest {
        val snapshots = FakeSnapshots()
        val ws = workspaceWith(snapshots)
        ws.updateDraft("cd /etc")
        ws.sendDraft()
        started.single().printOutput("\u001B]133;D;0\u0007")
        runCurrent()
        ws.leftScreen()
        runCurrent()
        assertEquals(listOf(false), snapshots.asked)
        // Nothing done since: whether anything ran on its own is the keeper's to say.
        ws.leftScreen()
        runCurrent()
        assertEquals(listOf(false, true), snapshots.asked)
        advanceTimeBy(60 * 60_000L)
        assertEquals(2, snapshots.asked.size)
    }

    @Test
    fun `long work is saved while it goes on and when it is done`() = runTest {
        val snapshots = FakeSnapshots()
        val ws = workspaceWith(snapshots)
        ws.updateDraft("build")
        ws.sendDraft()
        advanceTimeBy(11 * 60_000L)
        assertEquals(2, snapshots.asked.size)
        started.single().printOutput("\u001B]133;D;0\u0007")
        advanceTimeBy(60 * 60_000L)
        // How long it took is told by the real clock, which stood still here.
        assertEquals(2, snapshots.asked.size)
    }

    @Test
    fun `chats of the last snapshot come back at once, the others when opened`() = runTest {
        val storage = AyanaStorage(tmp.newFolder("back"))
        val before = workspaceWith(FakeSnapshots(), storage)
        repeat(3) { before.newSession() }
        before.selectSession(4L)
        before.persistTransientState()
        before.close()
        started.clear()

        val back = mutableListOf<Long>()
        val ws = workspaceWith(FakeSnapshots(setOf(2L, 4L)), storage, back)
        assertEquals(setOf(2L, 4L), back.toSet())
        assertEquals(2, started.size)
        ws.selectSession(1L)
        assertEquals(3, started.size)
        assertEquals(2, back.size)
    }

    @Test
    fun `a program that had the screen at the snapshot has it again`() = runTest {
        val storage = AyanaStorage(tmp.newFolder("nano"))
        val before = workspaceWith(FakeSnapshots(), storage)
        before.updateDraft("nano x")
        before.sendDraft()
        started.single().printOutput("\u001B[?2004h\u001B[?1049h\u001B[?1hGNU nano")
        runCurrent()
        before.leftScreen()
        runCurrent()
        before.close()
        started.clear()

        val ws = workspaceWith(FakeSnapshots(setOf(1L)), storage)
        advanceTimeBy(200)
        val shown = ws.state.value.sessions.single()
        assertTrue(shown.running)
        assertNotNull(shown.fullScreen)
        ws.sendRaw("\u001B[A")
        assertEquals("\u001BOA", started.single().written.last())
        // It is made to draw everything again once it is there to do so.
        val rows = started.single().sizes
        rows.clear()
        advanceTimeBy(1_000)
        assertEquals(2, rows.size)
        assertEquals(rows[0] + 1, rows[1])
        advanceTimeBy(800)
        assertEquals(3, rows.size)
        started.single().printOutput("GNU nano")
        advanceTimeBy(60_000)
        assertEquals(4, rows.size)
        // It ends as it would have.
        started.single().printOutput("\u001B[?1049l\u001B]133;D;0\u0007")
        advanceTimeBy(200)
        assertNull(ws.state.value.sessions.single().fullScreen)
        assertFalse(ws.state.value.sessions.single().running)
    }

    @Test
    fun `a shell killed by the system goes on from the last snapshot`() = runTest {
        val back = mutableListOf<Long>()
        workspaceWith(FakeSnapshots(), goneOn = back)
        Thread.sleep(3_100)
        started.single().exit(-9)
        runCurrent()
        assertEquals(listOf(1L), back)
    }

    /** Terminal backend that only records what was written and lets the test push output. */
    private class FakeEngine(override val reportsCommandEnds: Boolean = true) : TerminalEngine {
        private val output = MutableSharedFlow<EngineEvent>(extraBufferCapacity = 64)
        override val events: SharedFlow<EngineEvent> = output

        private val alive = MutableStateFlow(false)
        override val isAlive: StateFlow<Boolean> = alive

        val written = mutableListOf<String>()

        override var readsLines: Boolean? = null
        var programs: List<List<String>> = emptyList()

        override fun foregroundPrograms(): List<List<String>> = programs

        override fun start(initialRows: Int, initialCols: Int): Boolean {
            alive.value = true
            return true
        }

        override fun write(data: ByteArray) {
            written += data.decodeToString()
        }

        val sizes = mutableListOf<Int>()
        override fun resize(rows: Int, cols: Int) {
            sizes += rows
        }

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
            sessionEngines = { _, _, initialDir, _ ->
                restoredDirs.add(initialDir)
                FakeEngine()
            },
        ).also { runCurrent() }
        assertEquals(listOf("/etc/apt"), restoredDirs)
        ws2.close()
    }

    @Test
    fun `a program's frames come in their own flow and change nothing else`() = runTest {
        val ws = workspace()
        started.single().printOutput("\u001B[?1049hone")
        runCurrent()
        val program = ws.state.value.sessions.single().fullScreen!!
        assertEquals("one", program.frames.value.rows[0])

        advanceTimeBy(200)
        val before = ws.state.value
        started.single().printOutput("\rtwo")
        advanceTimeBy(10)
        assertEquals("two", program.frames.value.rows[0])
        assertSame(before, ws.state.value)
    }

    @Test
    fun `the first output after a pause shows at once`() = runTest {
        val ws = workspace()
        advanceTimeBy(1_000)
        started.single().printOutput("hi\n")
        runCurrent()
        assertEquals("hi\n", (ws.state.value.sessions.single().blocks.last().block as OutputBlock).text)

        started.single().printOutput("again\n")
        runCurrent()
        assertEquals("hi\n", (ws.state.value.sessions.single().blocks.last().block as OutputBlock).text)
        advanceTimeBy(101)
        assertEquals("hi\nagain\n", (ws.state.value.sessions.single().blocks.last().block as OutputBlock).text)
    }

    @Test
    fun `text of several lines goes to a program as a paste when it knows one`() = runTest {
        val ws = workspace()
        // As nano does: the marks are asked for before the screen is taken.
        started.single().printOutput("\u001B[?2004h\u001B[?1049h")
        runCurrent()
        ws.updateDraft("one\ntwo")
        ws.sendDraft()
        ws.updateDraft("three")
        ws.sendDraft()

        assertEquals(listOf("\u001B[200~one\rtwo\u001B[201~\r", "three\r"), started.single().written)
    }

    @Test
    fun `the arrows and the answers go to the program in the form it wants`() = runTest {
        val ws = workspace()
        // Nobody reads single keys yet: the answer would become the start of the next command.
        started.single().printOutput("\u001B[6n")
        runCurrent()
        assertTrue(started.single().written.isEmpty())

        started.single().printOutput("\u001B[?1049h\u001B[?1h\u001B[6n")
        runCurrent()
        ws.sendRaw("\u001B[A")
        assertEquals(listOf("\u001B[1;1R", "\u001BOA"), started.single().written)
    }

    @Test
    fun `the search of the program itself is opened`() = runTest {
        val ws = workspace()
        ws.updateDraft("cd /etc; sudo vim hosts")
        ws.sendDraft()
        started.single().printOutput("\u001B[?1049h")
        runCurrent()
        assertNotNull(ws.state.value.sessions.single().fullScreen?.search)

        // What runs there counts for more than what was typed.
        started.single().programs = listOf(listOf("less", "x"), listOf("git", "log"))
        started.single().written.clear()
        ws.searchInProgram()
        runCurrent()
        assertEquals(listOf("/"), started.single().written)
    }

    @Test
    fun `vim is taken out of insert mode before its search`() = runTest {
        val ws = workspace()
        started.single().programs = listOf(listOf("/usr/bin/vim.basic", "x"))
        started.single().printOutput("\u001B[?1049h")
        runCurrent()
        ws.searchInProgram()
        runCurrent()
        assertEquals(listOf("\u001B"), started.single().written)
        advanceTimeBy(100)
        assertEquals(listOf("\u001B", "/"), started.single().written)
    }

    @Test
    fun `a tap and a drag reach a program that uses the mouse`() = runTest {
        val ws = workspace()
        started.single().printOutput("\u001B[?1049h")
        runCurrent()
        ws.tapProgram(MouseButton.LEFT, 2, 4)
        assertTrue(started.single().written.isEmpty())
        ws.scrollProgram(2, 4, 2)
        assertEquals(listOf("\u001B[B\u001B[B"), started.single().written)

        started.single().written.clear()
        started.single().printOutput("\u001B[?1002h\u001B[?1006h")
        runCurrent()
        ws.tapProgram(MouseButton.LEFT, 2, 4)
        ws.scrollProgram(2, 4, -6)
        assertEquals(
            listOf("\u001B[<0;5;3M\u001B[<0;5;3m", "\u001B[<64;5;3M\u001B[<64;5;3M"),
            started.single().written,
        )
    }

    @Test
    fun `a bare Enter goes to the shell and to what runs, and shows no message`() = runTest {
        val ws = workspace()
        assertTrue(ws.sendDraft())
        assertEquals(listOf("\r"), started.single().written)
        assertTrue(ws.state.value.sessions.single().blocks.isEmpty())
        ws.updateDraft("read x")
        ws.sendDraft()
        // The shell's answer to the Enter is not the end of the command after it.
        started.single().printOutput("\u001B]133;D;0\u0007")
        started.single().written.clear()
        advanceTimeBy(1_000)
        assertTrue(ws.state.value.sessions.single().takesBareKeys)
        assertTrue(ws.sendDraft())
        assertEquals(listOf("\r"), started.single().written)
        assertEquals(1, ws.state.value.sessions.single().blocks.count { it.block is CommandBlock })
    }

    @Test
    fun `a full-screen program is at work while it draws by itself`() = runTest {
        val ws = workspace()
        fun session() = ws.state.value.sessions.single()
        ws.updateDraft("agent")
        ws.sendDraft()
        started.single().printOutput("\u001B[?1049hready")
        advanceTimeBy(1_000)
        assertTrue(session().running)
        assertFalse(session().atWork)

        for (step in 0 until 20) {
            started.single().printOutput("\r" + "-/|\\"[step % 4])
            advanceTimeBy(100)
        }
        assertTrue(session().atWork)
        advanceTimeBy(2_000)
        assertFalse(session().atWork)

        // Its own word for it.
        started.single().printOutput("\u001B]9;4;3\u0007")
        advanceTimeBy(100)
        assertTrue(session().atWork)
        started.single().printOutput("\u001B]9;4;0\u0007")
        advanceTimeBy(100)
        assertFalse(session().atWork)
        started.single().printOutput("\u001B[?1049l")
        advanceTimeBy(200)
        assertTrue(session().atWork)
    }

    @Test
    fun `leaving the screen saves at once, though a command has just ended`() = runTest {
        val saves = mutableListOf<Long>()
        val ws = workspace(
            snapshots = object : SessionSnapshots {
                override fun savedSessions(): Set<Long> = emptySet()
                override fun save(ifUsed: Boolean): SessionSnapshots.Result {
                    saves += testScheduler.currentTime
                    return SessionSnapshots.Result.Same
                }
            },
        )
        val schedule = SnapshotSchedule({ saves += testScheduler.currentTime; SessionSnapshots.Result.Same }, backgroundScope, StandardTestDispatcher(testScheduler), { false }, 0L) { testScheduler.currentTime }
        runCurrent()
        val at = testScheduler.currentTime
        schedule.left()
        schedule.ended(60_000L)
        advanceTimeBy(1)
        assertEquals(listOf(at), saves)
        assertNotNull(ws)
    }

    @Test
    fun `big programs are saved less often`() = runTest {
        val saves = mutableListOf<Long>()
        val schedule = SnapshotSchedule({ saves += testScheduler.currentTime / 60_000L; SessionSnapshots.Result.Saved(200_000_000L) }, backgroundScope, StandardTestDispatcher(testScheduler), { true }, 0L) { testScheduler.currentTime }
        advanceTimeBy(61 * 60_000L)
        assertEquals(listOf(5L, 35L), saves)
        schedule.left()
        advanceTimeBy(30_000L)
        assertEquals(3, saves.size)
        // Back and away again at once: not before five minutes have passed.
        schedule.left()
        advanceTimeBy(4 * 60_000L)
        assertEquals(3, saves.size)
        advanceTimeBy(2 * 60_000L)
        assertEquals(4, saves.size)
    }

    @Test
    fun `one long command after another is saved, not put off by the next`() = runTest {
        val saves = mutableListOf<Long>()
        val schedule = SnapshotSchedule({ saves += testScheduler.currentTime; SessionSnapshots.Result.Same }, backgroundScope, StandardTestDispatcher(testScheduler), { false }, 0L) { testScheduler.currentTime }
        runCurrent()
        val at = testScheduler.currentTime
        repeat(6) {
            schedule.ended(60_000L)
            advanceTimeBy(500)
        }
        // Two seconds after the first; what ended after that is saved once more, together.
        assertEquals(listOf(at + 2_000L), saves)
        advanceTimeBy(10_000)
        assertEquals(2, saves.size)
    }
}
