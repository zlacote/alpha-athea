package iatheiya.ayana.core.journal

import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.ByteArrayInputStream
import java.io.DataInputStream
import java.io.DataOutputStream
import java.io.EOFException
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import iatheiya.ayana.util.AyanaLog
import kotlinx.serialization.json.Json

/**
 * Disk-backed append-only log for one session.
 *
 * Format: a stream of length-prefixed binary records
 * `[tag:1][len:4][payload:len]`, one record per event. Raw output bytes
 * are stored verbatim - no base64, no escaping - so journals are ~25%
 * smaller and replay needs zero decoding.
 *
 * Legacy JSONL journals (first byte `{`) are detected automatically and
 * migrated once to the binary format; a torn tail from a mid-write kill
 * is dropped instead of poisoning the history.
 */
class SessionJournal(private val file: File) {

    private val lock = Any()
    private val json = Json { ignoreUnknownKeys = true }

    private var formatChecked = false

    /** The file is still in the old text format: converting it failed, so it is read the old way. */
    private var legacyKept = false

    // Persistent output stream: opened on first append, reused for all
    // subsequent writes. Opening/closing a file per append is the single
    // biggest I/O bottleneck for heavy terminal output.
    private var writer: DataOutputStream? = null

    /**
     * Writes one record. Commands, ends and clears reach the disk at once; output is left in the
     * buffer, because heavy output arrives in many pieces a second and a disk write for each was
     * the cost. The owner calls [flush] on a short timer, so at most that much output is lost if
     * the process is killed.
     */
    fun append(event: JournalEvent) {
        synchronized(lock) {
            ensureFormat()
            if (legacyKept) {
                // The old file could not be converted (the disk is full or failing). A binary
                // record written after JSON lines would make the whole file unreadable, so this
                // record is given up instead, and the history so far stays readable.
                AyanaLog.error("journal", "could not convert ${file.name}; a record was not saved")
                return
            }
            file.parentFile?.mkdirs()
            val out = writer ?: DataOutputStream(BufferedOutputStream(FileOutputStream(file, true), JOURNAL_BUFFER_BYTES)).also {
                writer = it
            }
            writeRecord(out, event)
            if (event !is JournalEvent.OutputArrived) out.flush()
        }
    }

    fun flush() {
        synchronized(lock) { runCatching { writer?.flush() } }
    }

    /** How long the file is, with everything written so far counted. */
    fun length(): Long = synchronized(lock) {
        runCatching { writer?.flush() }
        if (file.exists()) file.length() else 0L
    }

    fun close() {
        synchronized(lock) { closeWriter() }
    }

    private fun closeWriter() {
        writer?.let { runCatching { it.close() } }
        writer = null
    }

    fun readAll(): List<JournalEvent> {
        val events = ArrayList<JournalEvent>()
        read { events.add(it) }
        return events
    }

    /**
     * Hands every saved event to [consumer] in order, one at a time, so a long history is never
     * held in memory as a whole list.
     */
    fun read(consumer: (JournalEvent) -> Unit) {
        synchronized(lock) {
            ensureFormat()
            closeWriter() // Flush buffered data before reading.
            if (!file.exists() || file.length() == 0L) return
            if (legacyKept) {
                readLegacy().forEach(consumer)
                return
            }
            try {
                DataInputStream(BufferedInputStream(file.inputStream())).use { input ->
                    readBinary(input, file.length(), consumer)
                }
            } catch (e: IOException) {
                AyanaLog.error("journal", "could not read ${file.name} to the end", e)
            }
        }
    }

    /**
     * Goes over the saved events without reading any output: each command, end and clear is handed
     * to [consumer] with where its record starts and ends in the file. Output records, nearly all of
     * a long history, are skipped over unread, so this costs little even for a huge journal.
     * A journal still in the old text format reports everything at the start of the file, so it is
     * only ever read whole.
     */
    fun skim(consumer: (mark: JournalMark) -> Unit) {
        synchronized(lock) {
            ensureFormat()
            closeWriter()
            if (!file.exists() || file.length() == 0L) return
            if (legacyKept) {
                for (event in readLegacy()) {
                    if (event is JournalEvent.CommandSubmitted) consumer(JournalMark(0L, 0L, event))
                }
                return
            }
            val fileSize = file.length()
            try {
                DataInputStream(BufferedInputStream(file.inputStream())).use { input ->
                    var at = 0L
                    while (true) {
                        val tag = input.read()
                        if (tag == -1) break
                        val len = input.readInt()
                        if (len < 0 || at + 5 + len > fileSize) break
                        val end = at + 5 + len
                        when (tag) {
                            TAG_CMD -> {
                                val payload = readBytes(input, len)
                                DataInputStream(ByteArrayInputStream(payload)).use { p ->
                                    val seq = p.readLong()
                                    val timestampMs = p.readLong()
                                    val text = readBytes(p, p.readInt())
                                    consumer(JournalMark(at, end, JournalEvent.CommandSubmitted(seq, text.decodeToString(), timestampMs)))
                                }
                            }

                            TAG_FIN -> {
                                val payload = readBytes(input, len)
                                DataInputStream(ByteArrayInputStream(payload)).use { p ->
                                    val code = if (p.readBoolean()) p.readInt() else null
                                    consumer(JournalMark(at, end, JournalEvent.CommandFinished(code)))
                                }
                            }

                            TAG_ANSWER_END -> {
                                skipBytes(input, len.toLong())
                                consumer(JournalMark(at, end, JournalEvent.AnswerEnded))
                            }

                            TAG_CLEAR -> {
                                val payload = readBytes(input, len)
                                DataInputStream(ByteArrayInputStream(payload)).use { p ->
                                    consumer(JournalMark(at, end, JournalEvent.ScreenCleared(p.readLong())))
                                }
                            }

                            else -> skipBytes(input, len.toLong())
                        }
                        at = end
                    }
                }
            } catch (_: EOFException) {
                // Torn tail: what was skimmed cleanly stands.
            } catch (e: IOException) {
                AyanaLog.error("journal", "could not skim ${file.name} to the end", e)
            }
        }
    }

    /**
     * Hands the events whose records start at or after [from] and before [until] to [consumer], in
     * order. [from] must be where a record starts, as [skim] reports it. The old text format is
     * read whole, and only from the start.
     */
    fun read(from: Long, until: Long, consumer: (JournalEvent) -> Unit) {
        synchronized(lock) {
            ensureFormat()
            closeWriter()
            if (!file.exists() || file.length() == 0L || from >= until) return
            if (legacyKept) {
                if (from == 0L) readLegacy().forEach(consumer)
                return
            }
            val fileSize = minOf(file.length(), until)
            try {
                DataInputStream(BufferedInputStream(file.inputStream())).use { input ->
                    skipBytes(input, from)
                    readBinary(input, fileSize - from, consumer)
                }
            } catch (e: IOException) {
                AyanaLog.error("journal", "could not read ${file.name} to the end", e)
            }
        }
    }

    private fun skipBytes(input: DataInputStream, count: Long) {
        var left = count
        while (left > 0) {
            val skipped = input.skip(left)
            if (skipped <= 0) {
                if (input.read() == -1) throw EOFException("journal ended early")
                left -= 1
            } else {
                left -= skipped
            }
        }
    }

    /** Highest submitted-command sequence number; 0 when the journal is fresh. */
    fun nextCommandSeq(): Long {
        var highest = 0L
        skim { mark -> (mark.event as? JournalEvent.CommandSubmitted)?.let { if (it.seq > highest) highest = it.seq } }
        return highest
    }

    // -------------------------------------------------------------- format

    private fun ensureFormat() {
        if (formatChecked && !legacyKept) return
        formatChecked = true
        legacyKept = false
        if (file.exists() && file.length() > 0) {
            val first = file.inputStream().use { it.read() }
            if (first == '{'.code) {
                // Legacy JSONL: convert once, in place.
                val events = readLegacy()
                val tmp = File(file.parentFile, file.name + ".tmp")
                try {
                    DataOutputStream(BufferedOutputStream(FileOutputStream(tmp))).use { out ->
                        for (event in events) writeRecord(out, event)
                    }
                    if (!tmp.renameTo(file)) {
                        tmp.delete()
                        legacyKept = true
                    }
                } catch (e: IOException) {
                    tmp.delete()
                    // The old file stays and is read the old way; the next access tries again.
                    legacyKept = true
                    AyanaLog.error("journal", "could not convert ${file.name}", e)
                }
            }
        }
    }

    /** Mirror of the retired JSONL format, used only for one-time migration. */
    @kotlinx.serialization.Serializable
    private sealed class LegacyEvent {
        @kotlinx.serialization.Serializable
        @kotlinx.serialization.SerialName("cmd")
        data class Cmd(
            val seq: Long,
            val text: String,
            val timestampMs: Long,
        ) : LegacyEvent()

        @kotlinx.serialization.Serializable
        @kotlinx.serialization.SerialName("out")
        data class Out(
            val base64: String,
        ) : LegacyEvent()

        @kotlinx.serialization.Serializable
        @kotlinx.serialization.SerialName("fin")
        data class Fin(
            val exitCode: Int? = null,
        ) : LegacyEvent()
    }

    private fun readLegacy(): List<JournalEvent> {
        if (!file.exists()) return emptyList()
        return file.readLines().mapNotNull { line ->
            if (line.isBlank()) {
                null
            } else {
                runCatching {
                    when (val legacy = json.decodeFromString(LegacyEvent.serializer(), line)) {
                        is LegacyEvent.Cmd -> JournalEvent.CommandSubmitted(
                            legacy.seq,
                            legacy.text,
                            legacy.timestampMs,
                        )

                        is LegacyEvent.Out -> JournalEvent.OutputArrived(
                            java.util.Base64.getDecoder().decode(legacy.base64)
                        )

                        is LegacyEvent.Fin -> JournalEvent.CommandFinished(legacy.exitCode)
                    }
                }.getOrNull()
            }
        }
    }

    // -------------------------------------------------------------- writing

    private fun writeRecord(out: DataOutputStream, event: JournalEvent) {
        when (event) {
            is JournalEvent.CommandSubmitted -> {
                val text = event.text.toByteArray(Charsets.UTF_8)
                out.writeByte(TAG_CMD)
                out.writeInt(8 + 8 + 4 + text.size)
                out.writeLong(event.seq)
                out.writeLong(event.timestampMs)
                out.writeInt(text.size)
                out.write(text)
            }

            is JournalEvent.OutputArrived -> {
                out.writeByte(TAG_OUT)
                out.writeInt(event.bytes.size)
                out.write(event.bytes)
            }

            is JournalEvent.AnswerEnded -> {
                out.writeByte(TAG_ANSWER_END)
                out.writeInt(0)
            }

            is JournalEvent.ScreenCleared -> {
                out.writeByte(TAG_CLEAR)
                out.writeInt(8)
                out.writeLong(event.timestampMs)
            }

            is JournalEvent.CommandFinished -> {
                out.writeByte(TAG_FIN)
                if (event.exitCode != null) {
                    out.writeInt(5)
                    out.writeBoolean(true)
                    out.writeInt(event.exitCode)
                } else {
                    out.writeInt(1)
                    out.writeBoolean(false)
                }
            }
        }
    }

    // -------------------------------------------------------------- reading

    private fun readBinary(input: DataInputStream, fileSize: Long, events: (JournalEvent) -> Unit) {
        var consumed = 0L
        try {
            while (consumed < fileSize) {
                val tag = input.read()
                if (tag == -1) break // clean end
                val len = input.readInt()
                consumed += 5
                // A declared payload larger than the file itself means the
                // stream is corrupt (foreign bytes, not a torn tail): keep
                // the clean prefix and stop.
                if (len < 0 || consumed + len > fileSize) throw EOFException("corrupt record")
                val payload = readBytes(input, len)
                consumed += len
                when (tag) {
                    TAG_CMD -> DataInputStream(ByteArrayInputStream(payload)).use { p ->
                        val seq = p.readLong()
                        val timestampMs = p.readLong()
                        val text = readBytes(p, p.readInt())
                        events(
                            JournalEvent.CommandSubmitted(seq, text.decodeToString(), timestampMs)
                        )
                    }

                    TAG_OUT -> events(JournalEvent.OutputArrived(payload))

                    TAG_FIN -> DataInputStream(ByteArrayInputStream(payload)).use { p ->
                        val hasCode = p.readBoolean()
                        val code = if (hasCode) p.readInt() else null
                        events(JournalEvent.CommandFinished(code))
                    }

                    TAG_ANSWER_END -> events(JournalEvent.AnswerEnded)

                    TAG_CLEAR -> DataInputStream(ByteArrayInputStream(payload)).use { p ->
                        events(JournalEvent.ScreenCleared(p.readLong()))
                    }

                    else -> Unit // unknown future tag: payload already consumed
                }
            }
        } catch (_: EOFException) {
            // Torn tail from a mid-write kill: keep what parsed cleanly.
        }
    }

    private fun readBytes(input: DataInputStream, length: Int): ByteArray {
        val bytes = ByteArray(length)
        input.readFully(bytes)
        return bytes
    }

    private companion object {
        const val JOURNAL_BUFFER_BYTES = 32 * 1024
        const val TAG_CMD = 1
        const val TAG_OUT = 2
        const val TAG_FIN = 3
        const val TAG_CLEAR = 4
        const val TAG_ANSWER_END = 5
    }
}

/** A command or a clear found by [SessionJournal.skim], with where its record lies in the file. */
class JournalMark(val start: Long, val end: Long, val event: JournalEvent)
