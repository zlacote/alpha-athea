package iatheiya.ayana.engine

import iatheiya.ayana.util.AyanaLog
import java.io.BufferedReader
import java.io.BufferedWriter
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.io.InputStreamReader
import java.io.OutputStreamWriter
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.nio.charset.StandardCharsets
import java.security.MessageDigest
import java.security.SecureRandom
import java.util.Base64
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Authenticated loopback bridge running inside the Android app process.
 *
 * Allows container clients (`/usr/local/bin/android`) to invoke Android system
 * commands via kernel `ProcessBuilder` (bypassing userspace O_RDONLY ELF load
 * restrictions such as execute-only /system/bin/getprop) and query Android
 * platform facts (`android info`) directly from the app process.
 */
internal class AndroidHostBridge(
    private val platformInfoProvider: () -> List<Pair<String, String>>,
    private val searchDirs: List<String> = DEFAULT_SEARCH_DIRS,
) {

    data class Endpoint(
        val host: String,
        val port: Int,
        val token: String,
    )

    private val running = AtomicBoolean(false)
    private var serverSocket: ServerSocket? = null
    private var workers: ExecutorService? = null
    @Volatile private var activeEndpoint: Endpoint? = null

    @Synchronized
    fun start(): Endpoint {
        activeEndpoint?.let { if (running.get()) return it }

        val sock = ServerSocket(0, 16, InetAddress.getByName(LOOPBACK_HOST))
        val token = generateToken()
        val pool = Executors.newCachedThreadPool { r ->
            Thread(r, "ayana-host-bridge-worker").apply { isDaemon = true }
        }
        serverSocket = sock
        workers = pool
        running.set(true)

        val ep = Endpoint(host = LOOPBACK_HOST, port = sock.localPort, token = token)
        activeEndpoint = ep
        AyanaLog.log("bridge", "host bridge listening on ${ep.host}:${ep.port}")

        Thread({ acceptLoop(sock, token, pool) }, "ayana-host-bridge-accept").apply {
            isDaemon = true
            start()
        }
        return ep
    }

    @Synchronized
    fun stop() {
        running.set(false)
        activeEndpoint = null
        runCatching { serverSocket?.close() }
        serverSocket = null
        workers?.shutdownNow()
        workers = null
    }

    private fun acceptLoop(sock: ServerSocket, token: String, pool: ExecutorService) {
        while (running.get()) {
            val client = try {
                sock.accept()
            } catch (_: IOException) {
                break
            }
            pool.execute { handleClient(client, token, pool) }
        }
    }

    private fun handleClient(client: Socket, expectedToken: String, pool: ExecutorService) {
        client.use { sock ->
            sock.soTimeout = HEADER_TIMEOUT_MS
            val reader = BufferedReader(InputStreamReader(sock.getInputStream(), StandardCharsets.UTF_8))
            val writer = BufferedWriter(OutputStreamWriter(sock.getOutputStream(), StandardCharsets.UTF_8))
            val writeLock = Any()

            fun sendFrame(tag: Char, payload: String): Boolean = synchronized(writeLock) {
                try {
                    writer.write(tag.code)
                    writer.write(' '.code)
                    writer.write(payload)
                    writer.write('\n'.code)
                    writer.flush()
                    true
                } catch (_: IOException) {
                    false
                }
            }

            fun sendBytes(tag: Char, bytes: ByteArray, len: Int): Boolean {
                if (len <= 0) return true
                val slice = if (len == bytes.size) bytes else bytes.copyOf(len)
                val b64 = Base64.getEncoder().encodeToString(slice)
                return sendFrame(tag, b64)
            }

            fun sendErrorText(msg: String, exitCode: Int) {
                val b = msg.toByteArray(StandardCharsets.UTF_8)
                sendBytes('E', b, b.size)
                sendFrame('X', exitCode.toString())
            }

            val hello = try {
                reader.readLine()
            } catch (_: IOException) {
                return
            } ?: return

            if (!verifyHello(hello, expectedToken)) {
                sendErrorText("android: unauthorized\n", 126)
                return
            }

            val cmdLine = try {
                reader.readLine()
            } catch (_: IOException) {
                return
            } ?: return

            val argc = parseArgCount(cmdLine)
            if (argc == null || argc <= 0 || argc > MAX_ARGS) {
                sendErrorText("android: invalid bridge request\n", 2)
                return
            }

            val argv = ArrayList<String>(argc)
            for (i in 0 until argc) {
                val line = try {
                    reader.readLine()
                } catch (_: IOException) {
                    return
                } ?: return
                val decoded = try {
                    String(Base64.getDecoder().decode(line), StandardCharsets.UTF_8)
                } catch (_: IllegalArgumentException) {
                    sendErrorText("android: malformed argument encoding\n", 2)
                    return
                }
                argv.add(decoded)
            }

            sock.soTimeout = 0

            val cmd = argv[0]
            if ((cmd == "info" || cmd == "--probe") && argv.size == 1) {
                val sb = StringBuilder()
                for ((k, v) in platformInfoProvider()) {
                    sb.append(k).append('=').append(v).append('\n')
                }
                val outBytes = sb.toString().toByteArray(StandardCharsets.UTF_8)
                sendBytes('O', outBytes, outBytes.size)
                sendFrame('X', "0")
                return
            }

            if (cmd == "--list" && argv.size == 1) {
                val names = collectCommandList()
                val sb = StringBuilder()
                for (name in names) {
                    sb.append(name).append('\n')
                }
                val outBytes = sb.toString().toByteArray(StandardCharsets.UTF_8)
                sendBytes('O', outBytes, outBytes.size)
                sendFrame('X', "0")
                return
            }

            val resolved = resolveCommand(cmd)
            if (resolved == null) {
                val dirs = searchDirs.joinToString(":")
                sendErrorText("android: $cmd: not found in $dirs\n", 127)
                return
            }

            val fullCmd = ArrayList<String>(argv.size)
            fullCmd.add(resolved)
            for (i in 1 until argv.size) fullCmd.add(argv[i])

            val proc = try {
                val pb = ProcessBuilder(fullCmd)
                val env = pb.environment()
                env.remove("LD_LIBRARY_PATH")
                env.remove("LD_PRELOAD")
                env.remove("LD_AUDIT")
                env["PATH"] = searchDirs.joinToString(":")
                env["ANDROID_ROOT"] = "/system"
                env["ANDROID_DATA"] = "/data"
                env["ANDROID_STORAGE"] = "/storage"
                pb.start()
            } catch (e: IOException) {
                sendErrorText("android: exec $resolved: ${e.message ?: "failed"}\n", 126)
                return
            }

            runCatching { proc.outputStream.close() }

            val clientGone = AtomicBoolean(false)
            val watcher = pool.submit {
                try {
                    while (!clientGone.get() && proc.isAlive) {
                        val b = sock.getInputStream().read()
                        if (b < 0) {
                            clientGone.set(true)
                            proc.destroyForcibly()
                            break
                        }
                    }
                } catch (_: IOException) {
                    clientGone.set(true)
                    proc.destroyForcibly()
                }
            }

            fun pumpStream(stream: InputStream, tag: Char) {
                val buf = ByteArray(STREAM_CHUNK_BYTES)
                try {
                    while (true) {
                        val n = stream.read(buf)
                        if (n <= 0) break
                        if (!sendBytes(tag, buf, n)) {
                            clientGone.set(true)
                            proc.destroyForcibly()
                            break
                        }
                    }
                } catch (_: IOException) {
                    // Process exited or stream closed.
                }
            }

            val errFuture = pool.submit { pumpStream(proc.errorStream, 'E') }
            pumpStream(proc.inputStream, 'O')
            runCatching { errFuture.get() }

            val exitCode = try {
                proc.waitFor()
            } catch (_: InterruptedException) {
                proc.destroyForcibly()
                130
            }
            clientGone.set(true)
            watcher.cancel(true)
            sendFrame('X', exitCode.toString())
        }
    }

    private fun collectCommandList(): List<String> {
        val found = sortedSetOf("info")
        for (dirPath in searchDirs) {
            val dir = File(dirPath)
            val children = runCatching { dir.listFiles() }.getOrNull() ?: continue
            for (f in children) {
                if (!f.isDirectory && (f.canExecute() || f.isFile)) {
                    found.add(f.name)
                }
            }
        }
        return found.toList()
    }

    private fun resolveCommand(cmd: String): String? {
        if (cmd.contains('/')) {
            val f = File(cmd)
            return if (f.exists() && !f.isDirectory) cmd else null
        }
        for (dirPath in searchDirs) {
            val f = File(dirPath, cmd)
            if (f.exists() && !f.isDirectory) {
                return f.path
            }
        }
        return null
    }

    companion object {
        const val LOOPBACK_HOST = "127.0.0.1"
        private const val PROTOCOL_PREFIX = "AYANA-BRIDGE 1 "
        private const val HEADER_TIMEOUT_MS = 5000
        private const val MAX_ARGS = 256
        private const val STREAM_CHUNK_BYTES = 32768

        val DEFAULT_SEARCH_DIRS = listOf(
            "/system/bin",
            "/system/xbin",
            "/vendor/bin",
            "/product/bin",
            "/system_ext/bin",
        )

        internal fun verifyHello(line: String, expectedToken: String): Boolean {
            if (!line.startsWith(PROTOCOL_PREFIX)) return false
            val got = line.substring(PROTOCOL_PREFIX.length)
            return MessageDigest.isEqual(
                got.toByteArray(StandardCharsets.UTF_8),
                expectedToken.toByteArray(StandardCharsets.UTF_8),
            )
        }

        internal fun parseArgCount(line: String): Int? {
            if (!line.startsWith("CMD ")) return null
            return line.substring(4).trim().toIntOrNull()
        }

        private fun generateToken(): String {
            val bytes = ByteArray(16)
            SecureRandom().nextBytes(bytes)
            val hex = CharArray(bytes.size * 2)
            val digits = "0123456789abcdef"
            for (i in bytes.indices) {
                val v = bytes[i].toInt() and 0xff
                hex[i * 2] = digits[v ushr 4]
                hex[i * 2 + 1] = digits[v and 0x0f]
            }
            return String(hex)
        }
    }
}
