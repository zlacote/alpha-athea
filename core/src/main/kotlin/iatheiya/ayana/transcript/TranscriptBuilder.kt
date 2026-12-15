package iatheiya.ayana.transcript

import iatheiya.ayana.core.journal.JournalEvent
import iatheiya.ayana.core.model.Block
import iatheiya.ayana.core.model.CommandBlock
import iatheiya.ayana.core.model.OutputBlock
import iatheiya.ayana.core.model.PREVIEW_LINES
import iatheiya.ayana.parse.StreamParser
import iatheiya.ayana.parse.applyTo
import iatheiya.ayana.text.StyledText
import iatheiya.ayana.text.StyledTextBuilder
import iatheiya.ayana.util.AyanaLog

/** A block plus its presentation-time collapse state. */
data class BlockView(
    val block: Block,
    val collapsed: Boolean,
)

/** Immutable view of what the transcript currently looks like. */
data class TranscriptSnapshot(
    val blocks: List<BlockView>,
    val running: Boolean,
    val rawText: String,
)

/**
 * Builds the block projection and the raw-stream projection from journal
 * events. Pure Kotlin and deterministic: replaying the same events always
 * produces the same transcript, which is how sessions survive restarts.
 *
 * Collapse rules (the manual override always wins):
 *  - a command bubble is folded until opened (the view shows one that fits in full);
 *  - an output block stays open while it runs or is the newest output;
 *    older outputs auto-collapse when the next command is submitted.
 */
class TranscriptBuilder(
    private val rawCapChars: Int = DEFAULT_RAW_CAP,
    previewLines: Int = PREVIEW_LINES,
    /** Set apart the answers of an earlier piece of history, read later, from those already shown. */
    private val outputIdTag: String = "",
) {

    private val blocks = ArrayList<Block>()
    private val expandedOverrides = HashMap<String, Boolean>()
    private var runningOutputId: String? = null
    private var runningOutputIndex: Int = -1
    private val runningText = StyledTextBuilder()
    /** Characters already dropped from the head of [runningText], so its window keeps its place. */
    private var runningDropped = 0L
    private var outputCounter = 0

    // Raw projection kept as chunks: trimming drops whole head chunks in
    // O(1) instead of copying the surviving megabyte on every overflow.
    private val rawChunks = ArrayDeque<String>()
    private var rawSize = 0

    /** Lines shown in a collapsed command bubble; live-tunable in settings. */
    var previewLines: Int = previewLines
        private set

    /** The shell's working directory as of its last prompt; null until the shell reports one. */
    var workingDirectory: String? = null
        private set

    fun applyWorkingDirectory(path: String) {
        workingDirectory = path
    }

    fun applyPreviewLines(lines: Int) {
        previewLines = lines.coerceIn(1, 10)
    }

    // ---------------------------------------------------------------- input

    fun applyCommandSubmitted(seq: Long, text: String) {
        // A still-running output block is deliberately NOT closed here: the
        // shell buffers the typed bytes and the running command's OSC 133;D
        // still arrives later. Closing eagerly would drop its exit code and
        // open a new block below the newer bubble.
        if (expandedOverrides.isNotEmpty()) {
            expandedOverrides.keys.removeIf { it.startsWith("out-") }
        }
        blocks.add(CommandBlock(id = cmdId(seq), text = text))
        appendRaw("$text\n")
    }

    fun applyOutput(styled: StyledText) {
        val text = styled.text
        if (text.isEmpty()) return
        if (runningOutputId == null) {
            if (text.isBlank()) return
            val id = nextOutputId()
            runningText.clear()
        runningDropped = 0L
            runningText.append(styled)
            blocks.add(OutputBlock(id = id, styled = styled, running = true))
            runningOutputId = id
            runningOutputIndex = blocks.lastIndex
        } else {
            runningText.append(styled)
            trimRunningText()
        }
        appendRaw(text)
    }

    /** Takes back the last [count] characters of the running output, which is redrawing a line. */
    fun applyRewound(count: Int) {
        if (runningOutputId == null) return
        val taken = minOf(count, runningText.length)
        repeat(taken) { runningText.removeLast() }
        dropRawTail(taken)
    }

    private fun dropRawTail(count: Int) {
        var left = count
        while (left > 0 && rawChunks.isNotEmpty()) {
            val last = rawChunks.removeLast()
            rawSize -= last.length
            if (last.length > left) {
                val kept = last.substring(0, last.length - left)
                rawChunks.addLast(kept)
                rawSize += kept.length
                left = 0
            } else {
                left -= last.length
            }
        }
    }

    fun applyCommandEnd(exitCode: Int?) {
        finishRunning(exitCode)
    }

    /**
     * Clears the screen: everything shown so far leaves the projections. A command that is still
     * streaming keeps running; its later output opens a new block below the cleared screen.
     */
    fun applyScreenCleared() {
        blocks.clear()
        expandedOverrides.clear()
        rawChunks.clear()
        rawSize = 0
        runningOutputId = null
        runningOutputIndex = -1
        runningText.clear()
        runningDropped = 0L
    }

    // --------------------------------------------------------------- history

    /** Whether anything is shown. */
    val isEmpty: Boolean get() = blocks.isEmpty()

    /**
     * Ends this piece of history and hands over its blocks: an answer still open at the cut is
     * finished as it stands, since the rest of it is in the piece after.
     */
    fun takeBlocks(): List<Block> {
        if (runningOutputId != null) finishRunning(null)
        return blocks.toList()
    }

    /** Puts blocks read from earlier in the history above everything shown. */
    fun prepend(earlier: List<Block>) {
        if (earlier.isEmpty()) return
        blocks.addAll(0, earlier)
        if (runningOutputIndex >= 0) runningOutputIndex += earlier.size
    }

    // ---------------------------------------------------------- interaction

    /** Flips the manual expand/collapse override for one block. */
    fun toggleExpanded(blockId: String) {
        val index = indexOfBlock(blockId)
        if (index < 0) return
        val current = computeCollapsed(blocks[index], expandedOutputId())
        expandedOverrides[blockId] = !current
    }

    /** Forces one block open (search navigation), touching nothing else. */
    fun reveal(blockId: String) {
        if (indexOfBlock(blockId) >= 0) {
            expandedOverrides[blockId] = false
        }
    }

    // ------------------------------------------------------------- snapshot

    fun snapshot(displayRaw: Boolean): TranscriptSnapshot {
        val expandedOutput = expandedOutputId()
        val views = ArrayList<BlockView>(blocks.size)
        for (block in blocks) {
            val shown = if (block is OutputBlock && block.running) {
                block.copy(styled = runningWindow())
            } else {
                block
            }
            views.add(BlockView(shown, computeCollapsed(shown, expandedOutput)))
        }
        return TranscriptSnapshot(
            blocks = views,
            running = runningOutputId != null,
            rawText = if (displayRaw) rawTail(RAW_RENDER_CAP) else "",
        )
    }

    private fun computeCollapsed(block: Block, expandedOutputId: String?): Boolean {
        expandedOverrides[block.id]?.let { return it }
        return when (block) {
            // Folded until opened. Whether there is anything to fold depends on how many lines the
            // message takes on screen, which only the view knows: a message that fits is shown
            // whole either way.
            is CommandBlock -> true
            is OutputBlock -> !(block.running || block.id == expandedOutputId)
        }
    }

    // -------------------------------------------------------------- helpers

    private fun trimRunningText() {
        // Trim in batches: dropping the excess on every append would copy the
        // buffer once per chunk once the cap is reached.
        if (runningText.length > MAX_RUNNING_CHARS + RUNNING_TRIM_SLACK) {
            val drop = runningText.length - MAX_RUNNING_CHARS
            runningText.dropHead(drop)
            runningDropped += drop
        }
    }

    /**
     * What a running output shows: its last stretch, starting on a line. The start moves in large
     * steps, not with every new line, so text a reader is looking at stays in place, and the view
     * can keep the pieces it already laid out instead of all of them shifting at every update.
     */
    private fun runningWindow(): StyledText {
        val end = runningDropped + runningText.length
        val wanted = (end - STREAM_RENDER_TAIL).coerceAtLeast(0L)
        val stepped = (wanted + STREAM_RENDER_STEP - 1) / STREAM_RENDER_STEP * STREAM_RENDER_STEP
        val from = (stepped - runningDropped).coerceIn(0L, runningText.length.toLong()).toInt()
        // On a line when there is one ahead; output with no line breaks starts where it is.
        val line = runningText.lineStartAtOrAfter(from)
        return runningText.from(if (line < runningText.length) line else from)
    }

    private fun finishRunning(exitCode: Int?) {
        val id = runningOutputId
        if (id == null) {
            // A command that printed nothing and failed still shows its code: without an output
            // block there was nothing to carry it, and `false` looked the same as `true`.
            if (exitCode != null && exitCode != 0 && blocks.lastOrNull() is CommandBlock) {
                blocks.add(OutputBlock(id = nextOutputId(), styled = StyledText(""), exitCode = exitCode))
            }
            return
        }
        val index = if (blocks.getOrNull(runningOutputIndex)?.id == id) runningOutputIndex else indexOfBlock(id)
        runningOutputId = null
        runningOutputIndex = -1
        if (index >= 0) {
            val current = blocks[index] as OutputBlock
            blocks[index] = current.copy(styled = runningText.build(), running = false, exitCode = exitCode)
        }
        runningText.clear()
        runningDropped = 0L
    }

    private fun indexOfBlock(id: String): Int =
        blocks.indexOfFirst { it.id == id }

    private fun nextOutputId(): String = "out-$outputIdTag${++outputCounter}"

    /**
     * The output stays expanded only while it is the newest transcript
     * element. A newly submitted command lands after it, so every older
     * answer collapses automatically without extra bookkeeping.
     */
    private fun expandedOutputId(): String? {
        val lastCommandIndex = blocks.indexOfLast { it is CommandBlock }
        val lastOutputIndex = blocks.indexOfLast { it is OutputBlock }
        return if (lastOutputIndex > lastCommandIndex) blocks[lastOutputIndex].id else null
    }

    private fun appendRaw(text: String) {
        rawChunks.addLast(text)
        rawSize += text.length
        if (rawSize > rawCapChars + RAW_TRIM_SLACK) {
            // Drop head chunks only while the remainder still stays above
            // the cap: the buffer lands in [cap, cap + chunk) after a trim.
            while (rawChunks.size > 1 && rawSize - rawChunks.first().length >= rawCapChars) {
                rawSize -= rawChunks.removeFirst().length
            }
        }
    }

    /** The last [maxChars] characters of the raw projection, read from the newest chunks backwards. */
    private fun rawTail(maxChars: Int): String {
        val picked = ArrayList<String>()
        var budget = maxChars
        for (i in rawChunks.indices.reversed()) {
            val chunk = rawChunks[i]
            if (chunk.length >= budget) {
                picked.add(chunk.takeLast(budget))
                break
            }
            picked.add(chunk)
            budget -= chunk.length
        }
        return picked.asReversed().joinToString("")
    }

    companion object {
        const val DEFAULT_RAW_CAP = 1 shl 20
        private const val RAW_TRIM_SLACK = 1 shl 16
        private const val RUNNING_TRIM_SLACK = 64 * 1024

        /** Chars shown in the UI while a command is streaming. */
        const val STREAM_RENDER_TAIL = 200_000L

        /** How far the start of a running output's window moves at once. */
        const val STREAM_RENDER_STEP = 50_000L

        /** Max chars rendered in raw view / finished block UI. */
        const val RAW_RENDER_CAP = 50_000

        /** Cap for the in-memory running buffer, to avoid OOM on huge streams. */
        const val MAX_RUNNING_CHARS = 1_200_000

        fun cmdId(seq: Long): String = "cmd-$seq"

        /**
         * Rebuilds a builder from persisted journal events. Raw output is
         * routed through a fresh parser so stored bytes are interpreted
         * with the current parsing rules.
         */
        fun replay(
            events: Iterable<JournalEvent>,
            rawCapChars: Int = DEFAULT_RAW_CAP,
            previewLines: Int = PREVIEW_LINES,
        ): TranscriptBuilder {
            val replay = Replay(rawCapChars, previewLines)
            events.forEach(replay::accept)
            return replay.builder
        }
    }

    /** Rebuilds a transcript from saved events handed over one at a time, as they are read from disk. */
    class Replay(
        rawCapChars: Int = DEFAULT_RAW_CAP,
        previewLines: Int = PREVIEW_LINES,
        outputIdTag: String = "",
    ) {
        val builder = TranscriptBuilder(rawCapChars, previewLines, outputIdTag)
        private val parser = StreamParser()

        fun accept(event: JournalEvent) {
            when (event) {
                is JournalEvent.CommandSubmitted ->
                    builder.applyCommandSubmitted(event.seq, event.text)

                is JournalEvent.OutputArrived -> {
                    val parsed = try {
                        parser.feed(event.bytes)
                    } catch (e: RuntimeException) {
                        AyanaLog.error("replay", "could not read back a saved piece of output", e)
                        emptyList()
                    }
                    for (item in parsed) item.applyTo(builder)
                }

                is JournalEvent.CommandFinished ->
                    builder.applyCommandEnd(event.exitCode)

                is JournalEvent.ScreenCleared -> builder.applyScreenCleared()
            }
        }
    }
}
