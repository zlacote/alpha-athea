package iatheiya.ayana.engine

import android.system.Os
import android.system.OsConstants
import iatheiya.ayana.core.terminal.EngineEvent
import iatheiya.ayana.core.terminal.TerminalEngine
import iatheiya.ayana.data.DEFAULT_SHELL_PATH
import iatheiya.ayana.util.AyanaLog
import iatheiya.ayana.util.dropOldestSharedFlow
import java.util.concurrent.atomic.AtomicBoolean
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow

/**
 * First concrete backend: the system shell attached to a PTY.
 * Deliberately invisible to the UI, which sees only [TerminalEngine].
 *
 * [rcPath] points at the app-provided shell rc file (passed to the child
 * through ENV) that installs OSC 133 integration marks.
 */
internal class NativeShellEngine(
    private val homeDir: String,
    private val rcPath: String,
    private val shellPath: String = DEFAULT_SHELL_PATH,
) : TerminalEngine {

    private val _events = dropOldestSharedFlow<EngineEvent>(extraBufferCapacity = EVENT_BUFFER)
    override val events: SharedFlow<EngineEvent> = _events

    private val _isAlive = MutableStateFlow(false)
    override val isAlive: StateFlow<Boolean> = _isAlive

    private val started = AtomicBoolean(false)
    private val exitReported = AtomicBoolean(false)

    @Volatile private var masterFd: Int = -1
    @Volatile private var childPid: Int = -1

    override fun start(initialRows: Int, initialCols: Int): Boolean {
        if (!started.compareAndSet(false, true)) return isAlive.value
        return try {
            AyanaLog.log(
                "shell",
                "starting the shell, ${initialCols}x$initialRows, home $homeDir",
            )
            val handle = PtyBridge.createPty(initialRows, initialCols, homeDir, rcPath, shellPath)
            if (handle == null) {
                AyanaLog.error("shell", "could not open a terminal for the shell")
                return false
            }
            masterFd = handle[0]
            childPid = handle[1]
            _isAlive.value = true
            AyanaLog.log("shell", "shell running, process $childPid")
            Thread({ readLoop(masterFd) }, "ayana-pty-reader").start()
            Thread({ waitLoop(childPid) }, "ayana-pty-waiter").start()
            true
        } catch (e: Exception) {
            AyanaLog.error("shell", "the shell did not start", e)
            _isAlive.value = false
            false
        }
    }

    override fun write(data: ByteArray) {
        val fd = masterFd
        if (fd < 0 || !_isAlive.value || data.isEmpty()) {
            AyanaLog.log(
                "shell",
                "input of ${data.size} bytes dropped: the shell is not running",
            )
            return
        }
        try {
            AyanaLog.log(
                "shell",
                "sent ${data.size} bytes: " + data.decodeToString().take(80),
            )
            PtyBridge.writePty(fd, data)
        } catch (e: Exception) {
            AyanaLog.error("shell", "could not send input to the shell", e)
            // Process died mid-write; the waiter thread will report the exit.
        }
    }

    override fun resize(rows: Int, cols: Int) {
        val fd = masterFd
        if (fd < 0) return
        try {
            PtyBridge.resizePty(fd, childPid, rows, cols)
        } catch (_: Exception) {
        }
    }

    override fun terminate() {
        val pid = childPid
        if (pid > 0 && _isAlive.value) {
            try {
                Os.kill(pid, OsConstants.SIGKILL)
            } catch (_: Exception) {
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
                AyanaLog.error("shell", "could not read the shell output", e)
                -1
            }
            if (n <= 0) {
                AyanaLog.log("shell", "output closed after $total bytes")
                break
            }
            total += n
            if (total <= READ_BUFFER_SIZE * 2L) {
                // Log only the first chunks in detail; heavy output would
                // drown the ring buffer otherwise.
                AyanaLog.log(
                    "shell",
                    "got $n bytes: " + buffer.copyOf(n).decodeToString().take(80),
                )
            }
            _events.tryEmit(EngineEvent.Output(buffer.copyOf(n)))
        }
    }

    private fun waitLoop(pid: Int) {
        var code = -1
        try {
            code = PtyBridge.waitPid(pid)
        } catch (_: Exception) {
        }
        if (exitReported.compareAndSet(false, true)) {
            _isAlive.value = false
            AyanaLog.log("shell", "shell exited with code $code")
            _events.tryEmit(EngineEvent.Exited(code))
            val fd = masterFd
            if (fd >= 0) {
                try {
                    PtyBridge.closePty(fd)
                } catch (_: Exception) {
                }
            }
        }
    }

    private companion object {
        const val READ_BUFFER_SIZE = 8192
        const val EVENT_BUFFER = 256
    }
}
