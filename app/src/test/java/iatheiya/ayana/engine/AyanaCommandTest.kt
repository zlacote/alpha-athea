package iatheiya.ayana.engine

import java.io.File
import java.util.concurrent.TimeUnit
import org.junit.After
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

/** The command `ayana` with the bridge of the app: what is typed on one side, what arrives on the other. */
class AyanaCommandTest {
    @get:Rule val dir = TemporaryFolder()

    private val asked = ArrayList<List<String>>()
    private var answer = AndroidHostBridge.Answer(0, "")
    private val bridge = AndroidHostBridge(
        platformInfoProvider = { emptyList() },
        phone = { words -> answer.also { asked += words } },
    )
    private lateinit var command: File

    @Before
    fun start() {
        val at = bridge.start()
        val address = dir.newFile("bridge").apply { writeText("${at.port}\n${at.token}\n") }
        val script = File("src/main/assets/ayana").readText()
        command = dir.newFile("ayana").apply {
            writeText(script.replace("BRIDGE=/etc/ayana/bridge", "BRIDGE=${address.path}"))
            setExecutable(true)
        }
    }

    @After
    fun stop() = bridge.stop()

    private class Ran(val code: Int, val out: String, val err: String)

    private fun run(vararg words: String, input: String = "", name: String = "ayana"): Ran {
        val file = File(dir.root, name)
        if (!file.exists()) java.nio.file.Files.createSymbolicLink(file.toPath(), command.toPath())
        val err = dir.newFile()
        val builder = ProcessBuilder(listOf("bash", file.path) + words).directory(dir.root).redirectError(err)
        builder.environment().run { remove("DISPLAY"); remove("WAYLAND_DISPLAY") }
        val process = builder.start()
        process.outputStream.use { it.write(input.toByteArray()) }
        val out = process.inputStream.readBytes().decodeToString()
        assertTrue(process.waitFor(20, TimeUnit.SECONDS))
        return Ran(process.exitValue(), out, err.readText())
    }

    private fun assertAsked(vararg words: String) = assertArrayEquals(words, asked.removeAt(asked.lastIndex).toTypedArray())

    @Test
    fun `a file is looked for in the container alone`() {
        val top = dir.newFolder("app")
        val root = File(top, "rootfs").apply { mkdirs() }
        File(top, "secret").writeText("s")
        File(root, "root").mkdirs()
        val note = File(root, "root/note").apply { writeText("n") }
        File(root, ".ayana/hl").mkdirs()
        val kept = File(root, ".ayana/hl/7").apply { writeText("k") }
        fun link(name: String, to: String) = java.nio.file.Files.createSymbolicLink(File(root, "root/$name").toPath(), File(to).toPath())
        link("second", "/.ayana/hl/7")
        link("out", "../../secret")
        val real = root.canonicalFile
        assertEquals(File(real, "root/note"), PhoneFunctions.place(root, "/root/note"))
        assertEquals(kept.canonicalFile, PhoneFunctions.place(root, "/root/second"))
        assertEquals(File("/system/bin/sh"), PhoneFunctions.place(root, "/system/bin/sh"))
        for (named in listOf("/root/out", "/root/../../secret", "/../secret", "/system/../data/x", "/.ayana/hl/7", "//.ayana/hl/7", "root/note")) {
            assertEquals(named, null, PhoneFunctions.place(root, named))
        }
        assertTrue(note.isFile)
    }

    @Test
    fun `words arrive as they are`() {
        assertEquals(0, run("phone", "copy", "two  words", "*").code)
        assertAsked("copy", "two  words *")
        run("phone", "notify", "The build is done", "in 3 s")
        assertAsked("notify", "The build is done", "in 3 s")
        run("phone", "vibrate")
        assertAsked("vibrate")
        run("phone", "open", "https://example.org/?a=1&b=2")
        assertAsked("open-link", "https://example.org/?a=1&b=2")
        run("phone", "share", "no such file")
        assertAsked("share-text", "no such file")
    }

    @Test
    fun `what comes in is copied to the last byte`() {
        val text = "\u043f\u0440\u0438\u0432\u0435\u0442 %s \\n\n".repeat(20_000) + "\n\n"
        assertEquals(0, run("phone", "copy", input = text).code)
        assertAsked("copy", text)
    }

    @Test
    fun `a file is named by where it is`() {
        val file = File(dir.newFolder("a folder"), "photo 1.jpg").apply { writeText("x") }
        java.nio.file.Files.createSymbolicLink(File(dir.root, "link").toPath(), file.toPath())
        run("phone", "open", "link")
        assertAsked("open-file", file.canonicalPath)
        run("phone", "share", "a folder/photo 1.jpg")
        assertAsked("share-file", file.canonicalPath)
        run("phone", "pick")
        assertAsked("pick", dir.root.canonicalPath)
        val missing = run("phone", "open", "nothing")
        assertEquals(1, missing.code)
        assertEquals("ayana: there is no 'nothing'\n", missing.err)
        assertTrue(asked.isEmpty())
    }

    @Test
    fun `the answer and a refusal come back`() {
        answer = AndroidHostBridge.Answer(0, "on the clipboard, no newline")
        assertEquals("on the clipboard, no newline", run("phone", "paste").out)
        answer = AndroidHostBridge.Answer(1, "ayana: not now\n")
        val refused = run("phone", "light", "on")
        assertEquals(1, refused.code)
        assertEquals("", refused.out)
        assertEquals("ayana: not now\n", refused.err)
    }

    @Test
    fun `programs find it under the names they know`() {
        run("-selection", "clipboard", input = "from a program", name = "xclip")
        assertAsked("copy", "from a program")
        answer = AndroidHostBridge.Answer(0, "text")
        assertEquals("text", run("-selection", "clipboard", "-o", name = "xclip").out)
        assertAsked("paste")
        assertEquals(1, run("-selection", "clipboard", "-t", "image/png", "-o", name = "xclip").code)
        run("-u", "critical", "-t", "5000", "--hint=int:x:1", "Title", "Body text", name = "notify-send")
        assertAsked("notify", "Title", "Body text")
        run("https://example.org", name = "xdg-open")
        assertAsked("open-link", "https://example.org")
        assertTrue(asked.isEmpty())
    }
}
