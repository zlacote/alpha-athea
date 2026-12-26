package iatheiya.ayana.engine

import iatheiya.ayana.util.AyanaLog
import java.io.BufferedInputStream
import java.io.BufferedWriter
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.io.OutputStreamWriter
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.nio.charset.StandardCharsets
import java.security.MessageDigest
import java.security.SecureRandom
import java.util.Base64
import java.util.concurrent.ExecutorService
import java.util.concurrent.RejectedExecutionException
import java.util.concurrent.Semaphore
import java.util.concurrent.SynchronousQueue
import java.util.concurrent.ThreadPoolExecutor
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Authenticated loopback bridge running inside the Android app process.
 *
 * Allows container clients (`ayana android`) to invoke Android system
 * commands via kernel `ProcessBuilder` (bypassing userspace O_RDONLY ELF load
 * restrictions such as execute-only /system/bin/getprop), query Android
 * platform facts (`ayana android info`) and have the app itself do something
 * (`ayana phone`) directly from the app process.
 *
 * Security & resource bounds:
 * - Bounded line reading before and after authentication (prevents OOM floods).
 * - Bounded client worker pool and separate pre-auth concurrency cap.
 * - Command paths restricted to [searchDirs] with `..` traversal rejected.
 */
internal class AndroidHostBridge(
    private val platformInfoProvider: () -> List<Pair<String, String>>,
    private val searchDirs: List<String> = DEFAULT_SEARCH_DIRS,
    private val maxClients: Int = DEFAULT_MAX_CLIENTS,
    private val maxPreAuth: Int = DEFAULT_MAX_PRE_AUTH,
    private val preAuthTotalTimeoutMs: Long = PRE_AUTH_TOTAL_TIMEOUT_MS,
    private val maxIoHelpers: Int = -1,
    /** What the app itself does for a program (`ayana phone`), from the words of the command. */
    private val phone: (List<String>) -> Answer = { Answer(1, "ayana: not here\n") },
) {

    /** What was said, and whether it was done; what is said of a failure goes to the error output. */
    class Answer(val exitCode: Int, val text: String)

    data class Endpoint(
        val host: String,
        val port: Int,
        val token: String,
    )

    private class LineTooLongException : IOException("line exceeds maximum length")

    private val running = AtomicBoolean(false)
    private var serverSocket: ServerSocket? = null
    private var workers: ExecutorService? = null
    private var ioHelpers: ExecutorService? = null
    private var preAuthPermits: Semaphore? = null
    @Volatile private var activeEndpoint: Endpoint? = null

    @Synchronized
    fun start(): Endpoint {
        activeEndpoint?.let { if (running.get()) return it }

        val clientCap = maxClients.coerceAtLeast(1)
        val preAuthCap = maxPreAuth.coerceIn(1, clientCap)
        val sock = ServerSocket(0, clientCap, InetAddress.getByName(LOOPBACK_HOST))
        val token = generateToken()
        val clientPool = ThreadPoolExecutor(
            0,
            clientCap,
            30L,
            TimeUnit.SECONDS,
            SynchronousQueue(),
            { r -> Thread(r, "ayana-host-bridge-worker").apply { isDaemon = true } },
        )
        val helperPool = ThreadPoolExecutor(
            0,
            if (maxIoHelpers > 0) maxIoHelpers else clientCap * 3,
            30L,
            TimeUnit.SECONDS,
            SynchronousQueue(),
            { r -> Thread(r, "ayana-host-bridge-io").apply { isDaemon = true } },
        )
        val permits = Semaphore(preAuthCap)

        serverSocket = sock
        workers = clientPool
        ioHelpers = helperPool
        preAuthPermits = permits
        running.set(true)

        val ep = Endpoint(host = LOOPBACK_HOST, port = sock.localPort, token = token)
        activeEndpoint = ep
        AyanaLog.log("bridge", "host bridge listening on ${ep.host}:${ep.port}")

        Thread({ acceptLoop(sock, token, clientPool, helperPool, permits) }, "ayana-host-bridge-accept").apply {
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
        ioHelpers?.shutdownNow()
        ioHelpers = null
        preAuthPermits = null
    }

    private fun acceptLoop(
        sock: ServerSocket,
        token: String,
        clientPool: ExecutorService,
        helperPool: ExecutorService,
        permits: Semaphore,
    ) {
        while (running.get()) {
            val client = try {
                sock.accept()
            } catch (_: IOException) {
                break
            }
            if (!permits.tryAcquire()) {
                runCatching { client.close() }
                continue
            }
            try {
                clientPool.execute { handleClient(client, token, helperPool, permits) }
            } catch (_: RejectedExecutionException) {
                permits.release()
                runCatching { client.close() }
            }
        }
    }

    private fun handleClient(
        client: Socket,
        expectedToken: String,
        helperPool: ExecutorService,
        permits: Semaphore,
    ) {
        var preAuthHeld = true
        fun releasePreAuth() {
            if (preAuthHeld) {
                preAuthHeld = false
                permits.release()
            }
        }

        try {
            client.use { sock ->
                val helloTimeoutMs = preAuthTotalTimeoutMs.coerceAtLeast(100L)
                val helloDeadlineNs = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(helloTimeoutMs)
                sock.soTimeout = helloTimeoutMs.toInt()
                val input = BufferedInputStream(sock.getInputStream(), 4096)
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
                    readBoundedLine(input, MAX_HELLO_LINE_BYTES, sock, helloDeadlineNs)
                } catch (_: IOException) {
                    return
                } ?: return

                if (!verifyHello(hello, expectedToken)) {
                    sendErrorText("android: unauthorized\n", 126)
                    return
                }

                // Authentication succeeded; free the pre-auth handshake slot immediately.
                releasePreAuth()
                sock.soTimeout = HEADER_TIMEOUT_MS

                val cmdLine = try {
                    readBoundedLine(input, MAX_CMD_LINE_BYTES)
                } catch (_: IOException) {
                    return
                } ?: return

                val argc = parseArgCount(cmdLine)
                if (argc == null || argc <= 0 || argc > MAX_ARGS) {
                    sendErrorText("android: invalid bridge request\n", 2)
                    return
                }

                val argv = ArrayList<String>(argc)
                var room = MAX_REQUEST_B64_BYTES
                for (i in 0 until argc) {
                    val line = try {
                        readBoundedLine(input, room)
                    } catch (_: LineTooLongException) {
                        sendErrorText("android: the arguments are too large\n", 2)
                        return
                    } catch (_: IOException) {
                        return
                    } ?: return
                    room -= line.length
                    val decoded = try {
                        String(Base64.getDecoder().decode(line), StandardCharsets.UTF_8)
                    } catch (_: IllegalArgumentException) {
                        sendErrorText("android: malformed argument encoding\n", 2)
                        return
                    }
                    argv.add(decoded)
                }

                // Disable read timeout once the request is parsed so long commands stream freely.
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

                if (cmd == "--phone") {
                    val answer = phone(argv.drop(1))
                    val said = answer.text.toByteArray(StandardCharsets.UTF_8)
                    sendBytes(if (answer.exitCode == 0) 'O' else 'E', said, said.size)
                    sendFrame('X', answer.exitCode.toString())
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

                val res = resolveCommand(cmd)
                if (res.error != null) {
                    sendErrorText(res.error, res.exitCode)
                    return
                }
                val resolved = res.path!!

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
                val watcher = try {
                    helperPool.submit {
                        try {
                            while (!clientGone.get() && proc.isAlive) {
                                val b = input.read()
                                if (b < 0) {
                                    clientGone.set(true)
                                    proc.destroyForcibly()
                                    break
                                }
                            }
                        } catch (_: IOException) {
                            if (!clientGone.get()) {
                                clientGone.set(true)
                                proc.destroyForcibly()
                            }
                        }
                    }
                } catch (_: RejectedExecutionException) {
                    null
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

                val errFuture = try {
                    helperPool.submit { pumpStream(proc.errorStream, 'E') }
                } catch (_: RejectedExecutionException) {
                    clientGone.set(true)
                    proc.destroyForcibly()
                    watcher?.cancel(true)
                    sendErrorText("android: bridge busy\n", 126)
                    runCatching { sock.close() }
                    return
                }
                pumpStream(proc.inputStream, 'O')
                runCatching { errFuture.get() }

                val exitCode = try {
                    proc.waitFor()
                } catch (_: InterruptedException) {
                    proc.destroyForcibly()
                    130
                }
                clientGone.set(true)
                sendFrame('X', exitCode.toString())
                // Explicitly close socket so any blocking read in watcher exits immediately.
                runCatching { sock.close() }
                watcher?.cancel(true)
            }
        } finally {
            releasePreAuth()
        }
    }

    /**
     * Android does not let an app read the list of its command directory, only ask whether one file is
     * there. So the names are those the directories do show, those the toolbox says it has, and the
     * well-known ones, as far as they exist.
     */
    private fun collectCommandList(): List<String> {
        val found = sortedSetOf("info")
        for (name in KNOWN_COMMANDS + toyboxCommands) {
            if (searchDirs.any { File(it, name).run { exists() && !isDirectory } }) found.add(name)
        }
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

    /** The toolbox is a part of the system, so it says the same as long as the app runs. */
    private val toyboxCommands: List<String> by lazy {
        val toybox = searchDirs.map { File(it, "toybox") }.firstOrNull { it.exists() } ?: return@lazy emptyList()
        runCatching {
            val proc = ProcessBuilder(toybox.path).redirectErrorStream(true).start()
            proc.outputStream.close()
            // Its list fits the pipe, so it can be waited for before it is read.
            if (!proc.waitFor(TOYBOX_WAIT_S, TimeUnit.SECONDS)) proc.destroyForcibly()
            proc.inputStream.bufferedReader().use { it.readText() }.split(Regex("\\s+")).filter { it.isNotEmpty() && '/' !in it }
        }.getOrDefault(emptyList())
    }

    private data class ResolveResult(
        val path: String? = null,
        val error: String? = null,
        val exitCode: Int = 0,
    )

    private fun resolveCommand(cmd: String): ResolveResult {
        if (cmd.isEmpty() || cmd.indexOf('\u0000') >= 0) {
            return ResolveResult(error = "android: invalid command name\n", exitCode = 126)
        }
        if (cmd.contains('/')) {
            val norm = normalizeAllowedAbsolutePath(cmd, searchDirs)
                ?: return ResolveResult(
                    error = "android: $cmd: path outside allowed Android system directories\n",
                    exitCode = 126,
                )
            val f = File(norm)
            return if (f.exists() && !f.isDirectory) {
                ResolveResult(path = norm)
            } else {
                ResolveResult(error = "android: $cmd: not found\n", exitCode = 127)
            }
        }
        if (cmd == "." || cmd == "..") {
            return ResolveResult(error = "android: invalid command name\n", exitCode = 126)
        }
        for (dirPath in searchDirs) {
            val f = File(dirPath, cmd)
            if (f.exists() && !f.isDirectory) {
                return ResolveResult(path = f.path)
            }
        }
        val dirs = searchDirs.joinToString(":")
        return ResolveResult(error = "android: $cmd: not found in $dirs\n", exitCode = 127)
    }

    companion object {
        const val LOOPBACK_HOST = "127.0.0.1"
        private const val PROTOCOL_PREFIX = "AYANA-BRIDGE 1 "
        private const val HEADER_TIMEOUT_MS = 5000
        private const val PRE_AUTH_TOTAL_TIMEOUT_MS = 2000L
        private const val DEFAULT_MAX_CLIENTS = 16
        private const val DEFAULT_MAX_PRE_AUTH = 8
        private const val MAX_HELLO_LINE_BYTES = 128
        private const val MAX_CMD_LINE_BYTES = 32
        /** All arguments of one request together. */
        private const val MAX_REQUEST_B64_BYTES = 2 shl 20
        private const val MAX_ARGS = 256
        private const val STREAM_CHUNK_BYTES = 32768
        private const val TOYBOX_WAIT_S = 5L

        private val KNOWN_COMMANDS = (
            "am app_process appops awk bc bmgr bugreport bzip2 cmd content curl dalvikvm device_config dex2oat " +
                "dpm dumpsys gzip idmap2 ime input iotop ip iptables keystore_cli_v2 ld.mc linker linker64 locksettings " +
                "log logcat logwrapper lshal media monkey nc ndc newfs_msdos perfetto ping ping6 pm reboot requestsync " +
                "run-as schedtest screencap screenrecord sdcard secilc sensorservice service servicemanager settings sh " +
                "simpleperf sm ss svc tc telecom toolbox toybox tracepath traceroute6 traceroute uiautomator uinput " +
                "vdc viewcompiler wm atrace getevent getprop setprop start stop"
            ).split(" ")

        val DEFAULT_SEARCH_DIRS = listOf(
            "/system/bin",
            "/system/xbin",
            "/vendor/bin",
            "/product/bin",
            "/system_ext/bin",
        )

        /**
         * Reads a single LF-terminated line directly from [input] without
         * buffering ahead, throwing [LineTooLongException] as soon as more than
         * [maxBytes] bytes arrive without a newline.
         */
        @Throws(IOException::class)
        internal fun readBoundedLine(
            input: InputStream,
            maxBytes: Int,
            sock: Socket? = null,
            deadlineNanos: Long = 0L,
        ): String? {
            val out = ByteArrayOutputStream(minOf(maxBytes, 128))
            var count = 0
            while (true) {
                if (deadlineNanos != 0L) {
                    val remNs = deadlineNanos - System.nanoTime()
                    if (remNs <= 0L) throw IOException("pre-auth deadline exceeded")
                    if (sock != null) {
                        val remMs = ((remNs + 999_999L) / 1_000_000L).coerceIn(1L, Int.MAX_VALUE.toLong()).toInt()
                        sock.soTimeout = remMs
                    }
                }
                val b = input.read()
                if (b < 0) {
                    return if (count == 0) null else String(out.toByteArray(), StandardCharsets.UTF_8)
                }
                if (b == '\n'.code) {
                    val bytes = out.toByteArray()
                    val len = if (bytes.isNotEmpty() && bytes[bytes.size - 1] == '\r'.code.toByte()) {
                        bytes.size - 1
                    } else {
                        bytes.size
                    }
                    return String(bytes, 0, len, StandardCharsets.UTF_8)
                }
                count++
                if (count > maxBytes) {
                    throw LineTooLongException()
                }
                out.write(b)
            }
        }

        /**
         * Normalizes an absolute path lexically and returns it only if it has
         * no `.`/`..` traversal segments and lies strictly inside one of [allowedDirs].
         */
        internal fun normalizeAllowedAbsolutePath(rawPath: String, allowedDirs: List<String>): String? {
            if (!rawPath.startsWith("/")) return null
            val parts = rawPath.split('/')
            val clean = ArrayList<String>(parts.size)
            for (part in parts) {
                if (part.isEmpty()) continue
                if (part == "." || part == "..") return null
                clean.add(part)
            }
            if (clean.isEmpty()) return null
            val norm = "/" + clean.joinToString("/")
            for (dir in allowedDirs) {
                val cleanDir = dir.trimEnd('/')
                if (cleanDir.isNotEmpty() && norm.startsWith("$cleanDir/")) {
                    return norm
                }
            }
            return null
        }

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
