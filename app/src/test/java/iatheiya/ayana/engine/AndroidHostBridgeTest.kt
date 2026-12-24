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
}
