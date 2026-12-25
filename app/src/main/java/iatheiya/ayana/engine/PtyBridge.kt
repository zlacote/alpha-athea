package iatheiya.ayana.engine

/**
 * Thin JNI bridge to the native PTY pair. All methods are blocking and
 * must stay in sync with src/main/cpp/pty.c.
 */
internal object PtyBridge {

    init {
        System.loadLibrary("ayana")
    }

    /**
     * Spawns [execPath] attached to a new PTY with explicit [argv], [envp], and
     * initial [workDir]. Returns [masterFd, childPid], or null on failure.
     */
    external fun spawnPty(
        rows: Int,
        cols: Int,
        execPath: String,
        argv: Array<String>,
        envp: Array<String>,
        workDir: String,
    ): IntArray?

    external fun writePty(fd: Int, data: ByteArray): Boolean

    /** Blocking read. Returns the number of bytes, or -1 on EOF/error. */
    external fun readPty(fd: Int, buffer: ByteArray): Int

    /** 1 while the terminal hands input over in whole lines, 0 while key by key, -1 when unknown. */
    external fun readsLines(fd: Int): Int

    external fun resizePty(fd: Int, pid: Int, rows: Int, cols: Int)

    /** The process group that has the terminal now, or -1. */
    external fun foregroundGroup(fd: Int): Int

    external fun killProcessGroup(pid: Int, sig: Int)

    external fun closePty(fd: Int)

    /** Blocking reap; returns exit code, or -signal when killed. */
    external fun waitPid(pid: Int): Int
}
