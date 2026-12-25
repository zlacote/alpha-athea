package iatheiya.ayana.util

import android.os.Handler
import android.os.HandlerThread
import android.view.FrameMetrics
import android.view.Window

/**
 * Notes in the log how smoothly the screen moves: for each stretch of movement with frames that
 * came late, how many did and where their time went. Whether the phone draws in time can only be
 * known on the phone, so a report of stutter comes with its numbers. Android measures every frame
 * anyway; this only adds the figures up, away from the main thread.
 */
class FrameWatch : Window.OnFrameMetricsAvailableListener {
    private var frames = 0
    private var late = 0
    private var worst = 0L
    private var lastEnd = 0L
    private var started = 0L
    /** What the late frames spent, by [PHASES], and on the graphics chip. */
    private val spent = LongArray(PHASES.size)
    private var gpu = 0L

    override fun onFrameMetricsAvailable(window: Window, metrics: FrameMetrics, dropped: Int) {
        // The first frame of a window builds everything: not a measure of movement.
        if (metrics.getMetric(FrameMetrics.FIRST_DRAW_FRAME) == 1L) return
        val begin = metrics.getMetric(FrameMetrics.VSYNC_TIMESTAMP)
        val total = metrics.getMetric(FrameMetrics.TOTAL_DURATION)
        if (frames > 0 && (begin - lastEnd > PAUSE_NANOS || begin - started > STRETCH_NANOS)) report()
        if (frames == 0) started = begin
        lastEnd = begin + total
        frames++
        if (total <= metrics.getMetric(FrameMetrics.DEADLINE)) return
        late++
        worst = maxOf(worst, total)
        for (i in PHASES.indices) spent[i] += metrics.getMetric(PHASES[i].second)
        gpu += metrics.getMetric(FrameMetrics.GPU_DURATION)
    }

    private fun report() {
        if (late >= WORTH_NOTING) {
            val where = PHASES.indices.joinToString(", ") { "${PHASES[it].first} ${millis(spent[it] / late)}" }
            AyanaLog.log("frames", "$late of $frames late, worst ${millis(worst)} ms; a late one on average: $where, gpu ${millis(gpu / late)} ms")
        }
        frames = 0
        late = 0
        worst = 0L
        gpu = 0L
        spent.fill(0L)
    }

    private fun millis(nanos: Long): String = "%.1f".format(java.util.Locale.ROOT, nanos / 1e6)

    companion object {
        private val PHASES = listOf(
            "wait" to FrameMetrics.UNKNOWN_DELAY_DURATION,
            "input" to FrameMetrics.INPUT_HANDLING_DURATION,
            "compose" to FrameMetrics.ANIMATION_DURATION,
            "layout" to FrameMetrics.LAYOUT_MEASURE_DURATION,
            "draw" to FrameMetrics.DRAW_DURATION,
            "sync" to FrameMetrics.SYNC_DURATION,
            "issue" to FrameMetrics.COMMAND_ISSUE_DURATION,
        )
        private const val PAUSE_NANOS = 1_000_000_000L
        private const val STRETCH_NANOS = 20_000_000_000L
        private const val WORTH_NOTING = 3

        private val handler by lazy { Handler(HandlerThread("ayana-frames").apply { start() }.looper) }

        fun on(window: Window) = window.addOnFrameMetricsAvailableListener(FrameWatch(), handler)
    }
}
