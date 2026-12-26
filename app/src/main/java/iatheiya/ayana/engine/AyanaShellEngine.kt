package iatheiya.ayana.engine

import android.os.ParcelFileDescriptor
import android.system.OsConstants
import iatheiya.ayana.core.terminal.EngineEvent
import iatheiya.ayana.core.terminal.TerminalEngine
import iatheiya.ayana.data.DEFAULT_SHELL_PATH
import iatheiya.ayana.util.AyanaLog
import iatheiya.ayana.util.dropOldestSharedFlow
import java.io.File
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.atomic.AtomicBoolean
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow

/**
 * Container-backed [TerminalEngine] running unmodified Debian bash inside
 * Ayana's freestanding arm64 runtime (libayanart.so + libayanakeeper.so).
 *
 * First-run rootfs preparation runs off the caller thread; any early input or
 * resize events are queued and flushed as soon as the PTY is live.
 */
internal class AyanaShellEngine(
    private val runtime: AyanaContainerRuntime,
    requestedShellPath: String = DEFAULT_SHELL_PATH,
    private val initialDir: String? = null,
    /** The chat it is the shell of. */
    private val tab: Long = 0L,
    /** Go on from where the chat's programs were at the last snapshot, if they can. */
    private val goOn: Boolean = false,
) : TerminalEngine {

    private val shellPath: String =
        if (requestedShellPath.isBlank() || requestedShellPath == LEGACY_ANDROID_SHELL) {
            DEFAULT_SHELL_PATH
        } else {
            requestedShellPath
        }

    private val _events = dropOldestSharedFlow<EngineEvent>(extraBufferCapacity = EVENT_BUFFER)
    override val events: SharedFlow<EngineEvent> = _events

    private val _isAlive = MutableStateFlow(false)
    override val isAlive: StateFlow<Boolean> = _isAlive

    override val readsLines: Boolean?
        get() = synchronized(ioLock) {
            when (if (masterFd >= 0) PtyBridge.readsLines(masterFd) else -1) {
                1 -> true
                0 -> false
                else -> null
            }
        }

    private val started = AtomicBoolean(false)
    private val terminated = AtomicBoolean(false)
    private val exitReported = AtomicBoolean(false)

    private val ioLock = Any()

    /**
     * What is still to be written. One thread writes it, in order, once the shell is there: a
     * program that does not read holds up that thread alone, never the one who typed.
     */
    private val toWrite = LinkedBlockingQueue<ByteArray>()
    private var lastRows: Int = 24
    private var lastCols: Int = 80

    @Volatile private var masterFd: Int = -1
    @Volatile private var childPid: Int = -1

    override fun start(initialRows: Int, initialCols: Int): Boolean {
        if (!started.compareAndSet(false, true)) return isAlive.value
        synchronized(ioLock) {
            lastRows = initialRows.coerceAtLeast(1)
            lastCols = initialCols.coerceAtLeast(1)
        }
        _isAlive.value = true
        Thread({ bootSession() }, "ayana-session-boot").start()
        return true
    }

    override fun write(data: ByteArray) {
        if (data.isEmpty() || !_isAlive.value || terminated.get()) return
        toWrite.put(data)
    }

    override fun resize(rows: Int, cols: Int) {
        val r = rows.coerceAtLeast(1)
        val c = cols.coerceAtLeast(1)
        val fd: Int
        val pid: Int
        synchronized(ioLock) {
            lastRows = r
            lastCols = c
            fd = masterFd
            pid = childPid
        }
        if (fd >= 0) {
            runCatching { PtyBridge.resizePty(fd, pid, r, c) }
        }
    }

    /**
     * Read from /proc. A container's program is started by the runtime with its own arguments, so
     * they are the program's there, while its name and its file are the runtime's.
     */
    override fun foregroundPrograms(): List<List<String>> {
        val group = synchronized(ioLock) { if (masterFd >= 0) PtyBridge.foregroundGroup(masterFd) else -1 }
        if (group <= 0) return emptyList()
        val members = File("/proc").list().orEmpty().mapNotNull { name ->
            val pid = name.toIntOrNull() ?: return@mapNotNull null
            val stat = readProc(pid, "stat") ?: return@mapNotNull null
            // After the name, which may hold anything: state, parent, group, and later the start.
            val fields = stat.substringAfterLast(") ").split(' ')
            if (fields.getOrNull(2)?.toIntOrNull() != group) return@mapNotNull null
            pid to (fields.getOrNull(19)?.toLongOrNull() ?: 0L)
        }
        return members.sortedWith(compareByDescending<Pair<Int, Long>> { it.second }.thenByDescending { it.first })
            .mapNotNull { (pid, _) -> readProc(pid, "cmdline")?.split('\u0000')?.dropLastWhile { it.isEmpty() } }
            .filter { it.isNotEmpty() }
    }

    private fun readProc(pid: Int, name: String): String? = runCatching { File("/proc/$pid/$name").readText() }.getOrNull()

    override fun terminate() {
        terminated.set(true)
        val pid = childPid
        if (pid > 0 && _isAlive.value) {
            runCatching { PtyBridge.killProcessGroup(pid, OsConstants.SIGKILL) }
        }
    }

    private fun bootSession() {
        try {
            val spec = runtime.ensureReady()
            if (terminated.get()) {
                reportExit(-OsConstants.SIGKILL)
                return
            }

            val (rows, cols) = synchronized(ioLock) { lastRows to lastCols }
            val argv = buildArgv(spec)
            val envp = buildEnvp(spec)
            val workDir = resolveInitialWorkDir(spec)

            AyanaLog.log("shell", "launching $shellPath inside container (${cols}x$rows)")
            val handle = PtyBridge.spawnPty(rows, cols, spec.rtExecPath, argv, envp, workDir)
            if (handle == null || handle.size < 2) {
                AyanaLog.error("shell", "spawnPty returned null")
                reportExit(-1)
                return
            }

            val fd = handle[0]
            val pid = handle[1]
            val curRows: Int
            val curCols: Int
            synchronized(ioLock) {
                masterFd = fd
                childPid = pid
                curRows = lastRows
                curCols = lastCols
            }

            if (terminated.get()) {
                runCatching { PtyBridge.killProcessGroup(pid, OsConstants.SIGKILL) }
            } else {
                if (curRows != rows || curCols != cols) {
                    runCatching { PtyBridge.resizePty(fd, pid, curRows, curCols) }
                }
                val own = ParcelFileDescriptor.fromFd(fd)
                Thread({ own.use(::writeLoop) }, "ayana-pty-writer").start()
            }

            AyanaLog.log("shell", "container shell running, pid $pid")
            runtime.tabStarted(tab, pid)
            Thread({ readLoop(fd) }, "ayana-pty-reader").start()
            Thread({ waitLoop(pid) }, "ayana-pty-waiter").start()
        } catch (e: Exception) {
            AyanaLog.error("shell", "container shell failed to start", e)
            reportExit(-1)
        }
    }

    private fun resolveInitialWorkDir(spec: ContainerLaunchSpec): String {
        val fallback = spec.containerHomeDir.apply { mkdirs() }.absolutePath
        val raw = initialDir?.trim() ?: return fallback
        if (!raw.startsWith("/")) return fallback
        val rel = raw.trimStart('/')
        val rootCanonical = runCatching { spec.rootfsDir.canonicalPath }.getOrNull() ?: return fallback
        val candidate = if (rel.isEmpty()) spec.rootfsDir else File(spec.rootfsDir, rel)
        val candCanonical = runCatching { candidate.canonicalPath }.getOrNull() ?: return fallback
        val insideRoot = candCanonical == rootCanonical || candCanonical.startsWith("$rootCanonical/")
        return if (insideRoot && candidate.isDirectory) candCanonical else fallback
    }

    private fun buildArgv(spec: ContainerLaunchSpec): Array<String> {
        val args = ArrayList<String>(16)
        args.add(spec.rtExecPath)
        args.add("--root")
        args.add(spec.rootfsDir.absolutePath)
        args.add("--pid1")
        args.add("--hostname")
        args.add(spec.hostname)
        if (spec.stateFile.length() > 0L) {
            args.add("--state")
            args.add(spec.stateFile.absolutePath)
            args.add("--keeper")
            args.add(spec.keeperSock)
            val place = if (goOn) runtime.savedPlace(tab) else null
            if (place != null) {
                args.add("--restore")
                args.add("latest")
                args.add("--restore-root")
                args.add(place.toString())
            }
        }
        if (spec.censusCsv.isNotEmpty()) {
            args.add("--census")
            args.add(spec.censusCsv)
        }
        args.add("--")
        args.add(shellPath)
        if (shellPath.endsWith("/bash")) {
            args.add("--noediting")
            args.add("--rcfile")
            args.add(CONTAINER_BASHRC)
            args.add("-i")
        } else {
            args.add("-i")
        }
        return args.toTypedArray()
    }

    private fun buildEnvp(spec: ContainerLaunchSpec): Array<String> = arrayOf(
        "HOME=$CONTAINER_HOME",
        "USER=root",
        "LOGNAME=root",
        "SHELL=$shellPath",
        "TERM=xterm-256color",
        "COLORTERM=truecolor",
        "LANG=C.UTF-8",
        "DEBIAN_FRONTEND=noninteractive",
        "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
        "TMPDIR=/tmp",
        "BROWSER=xdg-open",
        "ENV=$CONTAINER_BASHRC",
    )

    /** [master] is this thread's own, so that it stays the terminal while a write is waiting. */
    private fun writeLoop(master: ParcelFileDescriptor) {
        while (true) {
            val data = toWrite.take()
            if (data === NO_MORE || exitReported.get()) return
            try {
                PtyBridge.writePty(master.fd, data)
            } catch (e: Exception) {
                AyanaLog.error("shell", "could not send input to the shell", e)
            }
        }
    }

    private fun readLoop(fd: Int) {
        val buffer = ByteArray(READ_BUFFER_SIZE)
        var total = 0L
        while (true) {
            val n = try {
                PtyBridge.readPty(fd, buffer)
            } catch (e: Exception) {
                AyanaLog.error("shell", "could not read shell output", e)
                -1
            }
            if (n <= 0) {
                AyanaLog.log("shell", "output closed after $total bytes")
                break
            }
            total += n
            _events.tryEmit(EngineEvent.Output(buffer.copyOf(n)))
        }
    }

    private fun waitLoop(pid: Int) {
        var code = -1
        try {
            code = PtyBridge.waitPid(pid)
        } catch (_: Exception) {
        }
        runtime.tabEnded(tab, pid)
        reportExit(code)
    }

    private fun reportExit(code: Int) {
        if (exitReported.compareAndSet(false, true)) {
            _isAlive.value = false
            AyanaLog.log("shell", "container shell exited with code $code")
            _events.tryEmit(EngineEvent.Exited(code))
            val fd = synchronized(ioLock) {
                val f = masterFd
                masterFd = -1
                f
            }
            if (fd >= 0) {
                toWrite.put(NO_MORE)
                runCatching { PtyBridge.closePty(fd) }
            }
        }
    }

    private companion object {
        const val LEGACY_ANDROID_SHELL = "/system/bin/sh"
        const val CONTAINER_HOME = "/root"
        const val CONTAINER_BASHRC = "/etc/ayana/bashrc"
        const val READ_BUFFER_SIZE = 8192
        const val EVENT_BUFFER = 256
        val NO_MORE = ByteArray(0)
    }
}
