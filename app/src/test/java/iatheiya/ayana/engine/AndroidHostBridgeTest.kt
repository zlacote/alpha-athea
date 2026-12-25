package iatheiya.ayana.engine

import java.io.BufferedReader
import java.io.BufferedWriter
import java.io.InputStreamReader
import java.io.OutputStreamWriter
import java.net.Socket
import java.nio.charset.StandardCharsets
import java.util.Base64
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class AndroidHostBridgeTest {

    private data class Reply(
        val stdout: String,
        val stderr: String,
        val exitCode: Int,
    )

    private fun invokeBridge(
        ep: AndroidHostBridge.Endpoint,
        token: String,
        vararg args: String,
    ): Reply {
        Socket(ep.host, ep.port).use { sock ->
            sock.soTimeout = 5000
            val out = BufferedWriter(OutputStreamWriter(sock.getOutputStream(), StandardCharsets.UTF_8))
            val inp = BufferedReader(InputStreamReader(sock.getInputStream(), StandardCharsets.UTF_8))
            out.write("AYANA-BRIDGE 1 $token\n")
            out.write("CMD ${args.size}\n")
            for (a in args) {
                out.write(Base64.getEncoder().encodeToString(a.toByteArray(StandardCharsets.UTF_8)))
                out.write("\n")
            }
            out.flush()

            val stdout = StringBuilder()
            val stderr = StringBuilder()
            var rc = -1
            while (true) {
                val line = inp.readLine() ?: break
                if (line.length < 2 || line[1] != ' ') continue
                val tag = line[0]
                val payload = line.substring(2)
                when (tag) {
                    'O' -> stdout.append(String(Base64.getDecoder().decode(payload), StandardCharsets.UTF_8))
                    'E' -> stderr.append(String(Base64.getDecoder().decode(payload), StandardCharsets.UTF_8))
                    'X' -> {
                        rc = payload.toInt()
                        break
                    }
                }
            }
            return Reply(stdout.toString(), stderr.toString(), rc)
        }
    }

    @Test
    fun `rejects invalid auth token with exit 126`() {
        val bridge = AndroidHostBridge(platformInfoProvider = { emptyList() })
        val ep = bridge.start()
        try {
            val rep = invokeBridge(ep, "wrong-token", "info")
            assertEquals(126, rep.exitCode)
            assertTrue(rep.stderr.contains("unauthorized"))
        } finally {
            bridge.stop()
        }
    }

    @Test
    fun `serves platform info built-in`() {
        val bridge = AndroidHostBridge(
            platformInfoProvider = {
                listOf(
                    "model" to "SM-S911B",
                    "abis32" to "armeabi-v7a",
                    "probe_linker32" to "exit=1",
                )
            },
        )
        val ep = bridge.start()
        try {
            val rep = invokeBridge(ep, ep.token, "info")
            assertEquals(0, rep.exitCode)
            assertTrue(rep.stdout.contains("model=SM-S911B\n"))
            assertTrue(rep.stdout.contains("abis32=armeabi-v7a\n"))
            assertTrue(rep.stdout.contains("probe_linker32=exit=1\n"))
        } finally {
            bridge.stop()
        }
    }

    @Test
    fun `executes command preserving stdout stderr spaces and exit code`() {
        val bridge = AndroidHostBridge(
            platformInfoProvider = { emptyList() },
            searchDirs = listOf("/bin", "/usr/bin"),
        )
        val ep = bridge.start()
        try {
            val rep = invokeBridge(
                ep,
                ep.token,
                "sh",
                "-c",
                "printf 'out:%s\n' \"$1\"; printf 'err_line\n' >&2; exit 7",
                "--",
                "hello world",
            )
            assertEquals(7, rep.exitCode)
            assertEquals("out:hello world\n", rep.stdout)
            assertEquals("err_line\n", rep.stderr)
        } finally {
            bridge.stop()
        }
    }

    @Test
    fun `missing command returns 127 on stderr`() {
        val bridge = AndroidHostBridge(
            platformInfoProvider = { emptyList() },
            searchDirs = listOf("/bin", "/usr/bin"),
        )
        val ep = bridge.start()
        try {
            val rep = invokeBridge(ep, ep.token, "definitely_missing_android_tool_xyz")
            assertEquals(127, rep.exitCode)
            assertTrue(rep.stderr.contains("not found"))
        } finally {
            bridge.stop()
        }
    }

    @Test
    fun `drops oversized pre-auth flood without newline and stays healthy`() {
        val bridge = AndroidHostBridge(
            platformInfoProvider = { listOf("status" to "ok") },
        )
        val ep = bridge.start()
        try {
            Socket(ep.host, ep.port).use { sock ->
                sock.soTimeout = 3000
                val chunk = ByteArray(8192) { 'A'.code.toByte() }
                var writeFailed = false
                try {
                    val out = sock.getOutputStream()
                    for (i in 0 until 128) { // up to 1 MB without newline
                        out.write(chunk)
                        out.flush()
                    }
                } catch (_: Exception) {
                    writeFailed = true
                }
                val eof = try {
                    sock.getInputStream().read() == -1
                } catch (_: Exception) {
                    true
                }
                assertTrue("oversized pre-auth flood must close socket", writeFailed || eof)
            }

            val rep = invokeBridge(ep, ep.token, "info")
            assertEquals(0, rep.exitCode)
            assertEquals("status=ok\n", rep.stdout)
        } finally {
            bridge.stop()
        }
    }

    @Test
    fun `enforces pre-auth connection cap and recovers when slots free`() {
        val bridge = AndroidHostBridge(
            platformInfoProvider = { listOf("cap" to "ok") },
            maxClients = 2,
            maxPreAuth = 2,
        )
        val ep = bridge.start()
        val held = ArrayList<Socket>()
        try {
            repeat(2) {
                val s = Socket(ep.host, ep.port)
                s.soTimeout = 2000
                held.add(s)
            }
            // Give acceptLoop a moment to accept both sockets and acquire permits.
            Thread.sleep(100)

            // 3rd unauthenticated connection must be closed immediately by acceptLoop.
            Socket(ep.host, ep.port).use { s3 ->
                s3.soTimeout = 2000
                val b = try {
                    s3.getInputStream().read()
                } catch (_: Exception) {
                    -1
                }
                assertEquals(-1, b)
            }

            for (s in held) runCatching { s.close() }
            held.clear()
            Thread.sleep(100)

            val rep = invokeBridge(ep, ep.token, "info")
            assertEquals(0, rep.exitCode)
            assertEquals("cap=ok\n", rep.stdout)
        } finally {
            for (s in held) runCatching { s.close() }
            bridge.stop()
        }
    }

    @Test
    fun `rejects absolute paths outside allowed directories and dot-dot traversal`() {
        val bridge = AndroidHostBridge(
            platformInfoProvider = { emptyList() },
            searchDirs = listOf("/bin", "/usr/bin"),
        )
        val ep = bridge.start()
        try {
            val r1 = invokeBridge(ep, ep.token, "/etc/passwd")
            assertEquals(126, r1.exitCode)
            assertTrue(r1.stderr.contains("outside allowed"))

            val r2 = invokeBridge(ep, ep.token, "/bin/../etc/passwd")
            assertEquals(126, r2.exitCode)
            assertTrue(r2.stderr.contains("outside allowed"))

            val r3 = invokeBridge(ep, ep.token, "/bin/echo", "allowed-ok")
            assertEquals(0, r3.exitCode)
            assertEquals("allowed-ok\n", r3.stdout)
        } finally {
            bridge.stop()
        }
    }

    @Test
    fun `probeHostBinary enforces timeout on hanging process`() {
        val t0 = System.nanoTime()
        val res = DeviceSetupChecker.probeHostBinary("/bin/sh", "-c", "sleep 10", timeoutMs = 200L)
        val elapsedMs = (System.nanoTime() - t0) / 1_000_000L
        assertEquals("timeout", res)
        assertTrue("probeHostBinary took too long: ${elapsedMs}ms", elapsedMs < 3000L)

        val ok = DeviceSetupChecker.probeHostBinary("/bin/sh", "-c", "echo probe_ok", timeoutMs = 2000L)
        assertEquals("exit=0 out=probe_ok", ok)
    }

    @Test
    fun `enforces total pre-auth deadline against slowloris byte drip`() {
        val bridge = AndroidHostBridge(
            platformInfoProvider = { listOf("drip" to "ok") },
            preAuthTotalTimeoutMs = 600L,
        )
        val ep = bridge.start()
        try {
            val t0 = System.nanoTime()
            Socket(ep.host, ep.port).use { sock ->
                sock.soTimeout = 2000
                val out = sock.getOutputStream()
                var closed = false
                for (i in 0 until 20) {
                    try {
                        out.write('A'.code)
                        out.flush()
                        Thread.sleep(150)
                    } catch (_: Exception) {
                        closed = true
                        break
                    }
                    if (sock.getInputStream().available() == 0 && (System.nanoTime() - t0) > 1_200_000_000L) {
                        val b = try { sock.getInputStream().read() } catch (_: Exception) { -1 }
                        if (b < 0) {
                            closed = true
                            break
                        }
                    }
                }
                if (!closed) {
                    val b = try { sock.getInputStream().read() } catch (_: Exception) { -1 }
                    closed = (b < 0)
                }
                val elapsedMs = (System.nanoTime() - t0) / 1_000_000L
                assertTrue("slowloris connection must be closed promptly (${elapsedMs}ms)", closed && elapsedMs < 3500L)
            }

            val rep = invokeBridge(ep, ep.token, "info")
            assertEquals(0, rep.exitCode)
            assertEquals("drip=ok\n", rep.stdout)
        } finally {
            bridge.stop()
        }
    }

    @Test
    fun `handles large 256KB stderr stream without deadlock`() {
        val bridge = AndroidHostBridge(
            platformInfoProvider = { emptyList() },
            searchDirs = listOf("/bin", "/usr/bin"),
        )
        val ep = bridge.start()
        try {
            val rep = invokeBridge(
                ep,
                ep.token,
                "sh",
                "-c",
                "dd if=/dev/zero bs=1024 count=256 2>/dev/null | tr '\\0' 'E' >&2; echo stdout_done",
            )
            assertEquals(0, rep.exitCode)
            assertEquals("stdout_done\n", rep.stdout)
            assertEquals(256 * 1024, rep.stderr.length)
        } finally {
            bridge.stop()
        }
    }

    @Test
    fun `returns bridge busy 126 when io helper pool is saturated without deadlock`() {
        val bridge = AndroidHostBridge(
            platformInfoProvider = { listOf("busy_ok" to "yes") },
            searchDirs = listOf("/bin", "/usr/bin"),
            maxClients = 2,
            maxIoHelpers = 1,
        )
        val ep = bridge.start()
        try {
            val rep = invokeBridge(
                ep,
                ep.token,
                "sh",
                "-c",
                "dd if=/dev/zero bs=1024 count=200 2>/dev/null | tr '\\0' 'E' >&2; echo done",
            )
            assertEquals(126, rep.exitCode)
            assertTrue("expected bridge busy error, got: ${rep.stderr}", rep.stderr.contains("bridge busy"))

            // Bridge remains healthy and serves follow-up requests after saturation rejection.
            val rep2 = invokeBridge(ep, ep.token, "info")
            assertEquals(0, rep2.exitCode)
            assertEquals("busy_ok=yes\n", rep2.stdout)
        } finally {
            bridge.stop()
        }
    }

    @Test
    fun `the list holds well-known commands though a directory cannot be read`() {
        val dir = java.nio.file.Files.createTempDirectory("bin").toFile()
        for (name in listOf("getprop", "am", "own-tool")) java.io.File(dir, name).writeText("")
        val bridge = AndroidHostBridge(platformInfoProvider = { emptyList() }, searchDirs = listOf(dir.path))
        val ep = bridge.start()
        try {
            assertEquals("am\ngetprop\ninfo\nown-tool\n", invokeBridge(ep, ep.token, "--list").stdout)
            // Execute and enter, but no list: as Android has it. The one who may read all is not held by it.
            dir.setReadable(false)
            if (dir.list() == null) {
                assertEquals("am\ngetprop\ninfo\n", invokeBridge(ep, ep.token, "--list").stdout)
            }
        } finally {
            bridge.stop()
            dir.setReadable(true)
            dir.deleteRecursively()
        }
    }
}
