package iatheiya.ayana.ui.main

import android.graphics.Typeface
import androidx.compose.animation.core.AnimationState
import androidx.compose.animation.core.animateDecay
import androidx.compose.animation.splineBasedDecay
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.gestures.calculateCentroidSize
import androidx.compose.foundation.gestures.calculateZoom
import androidx.compose.foundation.gestures.verticalDrag
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.ime
import androidx.compose.foundation.layout.imeAnimationTarget
import androidx.compose.foundation.layout.navigationBars
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.derivedStateOf
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.runtime.snapshotFlow
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clipToBounds
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.TransformOrigin
import androidx.compose.ui.graphics.drawscope.drawIntoCanvas
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.graphics.nativeCanvas
import androidx.compose.ui.graphics.toArgb
import androidx.compose.ui.hapticfeedback.HapticFeedbackType
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.PointerInputChange
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.input.pointer.positionChange
import androidx.compose.ui.input.pointer.util.VelocityTracker
import androidx.compose.ui.input.pointer.util.addPointerInputChange
import androidx.compose.ui.layout.layout
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalFontFamilyResolver
import androidx.compose.ui.platform.LocalHapticFeedback
import iatheiya.ayana.screen.MouseButton
import iatheiya.ayana.screen.PointerMove
import androidx.compose.ui.text.font.FontStyle
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.Constraints
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.sp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import iatheiya.ayana.data.MAX_PROGRAM_FONT_SP
import iatheiya.ayana.data.MIN_PROGRAM_FONT_SP
import iatheiya.ayana.session.ProgramScreen
import iatheiya.ayana.ui.theme.codeStyle
import kotlin.math.abs
import kotlin.math.roundToInt
import kotlin.math.sign
import kotlinx.coroutines.Job
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.flow.filterNotNull
import kotlinx.coroutines.launch

/**
 * The screen of a full-screen program (vim, top, less), drawn in place of the transcript. The
 * program is told how many rows and columns fit here, and lays itself out to them.
 *
 * Its text has a size of its own: such programs are made for wide windows, so unless the user has
 * chosen a size (by a pinch, kept as [fontSizeSp]), it is small enough for [FITTING_COLUMNS]
 * columns. A new frame is only drawn: nothing is composed or laid out for it.
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun FullScreenView(
    program: ProgramScreen,
    /** The chosen text size; 0 leaves it to the width of the screen. */
    fontSizeSp: Float,
    pinchZoomEnabled: Boolean,
    onFontSizeChange: (Float) -> Unit,
    contentTopPadding: Dp,
    contentBottomPadding: Dp,
    onAreaResized: (rows: Int, cols: Int) -> Unit,
    /** A tap on a cell: with one finger the left button, with two the right one, with three the middle one. */
    onTap: (button: MouseButton, row: Int, col: Int) -> Unit,
    /** Fingers held on a cell keep that button down; false when the program has no use for it. */
    onHold: (move: PointerMove, button: MouseButton, row: Int, col: Int) -> Boolean,
    /** A finger on a cell moved the text by so many lines, towards its end if positive. */
    onScroll: (row: Int, col: Int, lines: Int) -> Unit,
    modifier: Modifier = Modifier,
) {
    val density = LocalDensity.current
    val look = rememberLook()
    val frame = program.frames.collectAsStateWithLifecycle()

    // The size as the fingers leave it counts at once; the setting follows a moment later.
    val chosenSp = remember(fontSizeSp) { mutableFloatStateOf(fontSizeSp) }
    val zoom = remember { mutableFloatStateOf(1f) }
    var width by remember { mutableIntStateOf(0) }
    // The height the area would have with nothing at the bottom of the screen: the keyboard
    // sliding in or out does not change it.
    var openHeight by remember { mutableIntStateOf(0) }

    val largest = with(density) { codeStyle().fontSize.toPx() }
    val painter = remember(look, density, chosenSp.floatValue, width, largest) {
        if (width == 0) return@remember null
        val chosen = chosenSp.floatValue
        val cell = if (chosen > 0f) {
            (with(density) { chosen.sp.toPx() } * look.advance).roundToInt()
        } else {
            minOf(largest * look.advance, width / FITTING_COLUMNS.toFloat()).toInt()
        }
        ProgramPainter(look, cell.coerceAtLeast(1))
    }
    val currentPainter = rememberUpdatedState(painter)

    val ime = WindowInsets.ime
    val imeTarget = WindowInsets.imeAnimationTarget
    val bars = WindowInsets.navigationBars
    val report = rememberUpdatedState(onAreaResized)
    LaunchedEffect(density, ime, imeTarget, bars) {
        var lastTarget = -1
        snapshotFlow {
            val cells = currentPainter.value
            if (cells == null || openHeight == 0) return@snapshotFlow null
            // Where the keyboard is going, not where it is.
            val target = imeTarget.getBottom(density)
            val height = openHeight - maxOf(target, bars.getBottom(density))
            Area(height / cells.cellHeight, width / cells.cellWidth, target)
        }.filterNotNull().collectLatest { area ->
            // The program hears of the keyboard as it starts to move, so that it has drawn itself
            // anew by the time the keyboard is there. Any other change has to stand first.
            if (area.imeTarget == lastTarget) delay(AREA_SETTLE_MS)
            lastTarget = area.imeTarget
            if (area.rows > 0 && area.cols > 0) report.value(area.rows, area.cols)
        }
    }

    /** While a button of the mouse is held, two fingers moving apart are not a pinch. */
    val holding = remember { booleanArrayOf(false) }
    val resized = rememberUpdatedState(onFontSizeChange)
    val pinch = if (!pinchZoomEnabled) Modifier else Modifier.pointerInput(chosenSp, density) {
        awaitEachGesture {
            awaitFirstDown(requireUnconsumed = false, pass = PointerEventPass.Initial)
            var pinched = false
            var apart = 1f
            try {
                do {
                    val event = awaitPointerEvent(PointerEventPass.Initial)
                    val size = currentPainter.value?.textSize
                    val fingers = event.changes.count { it.pressed }
                    if (size != null && fingers >= 2 && !holding[0] && !pinched) {
                        // Two fingers that come down and stay where they are is the right button.
                        apart *= event.calculateZoom()
                        val moved = abs(apart - 1f) * event.calculateCentroidSize(useCurrent = false)
                        pinched = moved > viewConfiguration.touchSlop / 2
                    } else if (size != null && fingers >= 2 && pinched) {
                        zoom.floatValue = (zoom.floatValue * event.calculateZoom())
                            .coerceIn(MIN_PROGRAM_FONT_SP.sp.toPx() / size, MAX_PROGRAM_FONT_SP.sp.toPx() / size)
                    }
                    if (pinched) event.changes.forEach { it.consume() }
                } while (event.changes.any { it.pressed })
                val size = currentPainter.value?.textSize
                if (pinched && size != null) {
                    val sp = (size * zoom.floatValue).toSp().value.coerceIn(MIN_PROGRAM_FONT_SP, MAX_PROGRAM_FONT_SP)
                    chosenSp.floatValue = sp
                    resized.value(sp)
                }
            } finally {
                zoom.floatValue = 1f
            }
        }
    }

    val tap = rememberUpdatedState(onTap)
    val hold = rememberUpdatedState(onHold)
    val haptic = LocalHapticFeedback.current
    val scroll = rememberUpdatedState(onScroll)
    val touch = Modifier.pointerInput(program.frames) {
        coroutineScope {
            var glide: Job? = null
            awaitEachGesture {
                val down = awaitFirstDown(requireUnconsumed = false)
                val stopped = glide?.isActive == true
                glide?.cancel()
                val cells = currentPainter.value ?: return@awaitEachGesture
                val left = ((size.width - frame.value.cols * cells.cellWidth) / 2).coerceAtLeast(0)
                val shown = frame.value
                if (shown.cols == 0 || shown.lines.isEmpty()) return@awaitEachGesture
                // Beside the grid, which seldom fills the room exactly, counts as the cell next to it.
                fun cellAt(at: Offset) = (at.y / cells.cellHeight).toInt().coerceIn(0, shown.lines.size - 1) to
                    ((at.x - left) / cells.cellWidth).toInt().coerceIn(0, shown.cols - 1)
                val (row, col) = cellAt(down.position)

                var rest = 0f
                fun moved(by: Float) {
                    rest -= by
                    val lines = (rest / cells.cellHeight).toInt()
                    if (lines != 0) scroll.value(row, col, lines)
                    rest -= lines * cells.cellHeight
                }

                val speed = VelocityTracker()
                speed.addPointerInputChange(down)
                // What the touch is: a move of one finger scrolls, and fingers that come down and stay
                // are a button of the mouse, as many as they are; the first says where it is.
                var fingers = 1
                fun button() = BUTTONS[minOf(fingers, BUTTONS.size) - 1]
                val from = hashMapOf(down.id to down.position)
                var last = down.uptimeMillis
                // No button any more, only a scroll: a finger that moved aside, or that has nothing to press.
                var scrollOnly = stopped
                var dragged: PointerInputChange? = null
                while (dragged == null) {
                    val changes = if (scrollOnly) {
                        awaitPointerEvent().changes
                    } else {
                        val left = down.uptimeMillis + viewConfiguration.longPressTimeoutMillis - last
                        withTimeoutOrNull(left.coerceAtLeast(1)) { awaitPointerEvent().changes }
                    }
                    if (changes == null) {
                        if (hold.value(PointerMove.DOWN, button(), row, col)) break
                        scrollOnly = true
                        continue
                    }
                    if (changes.any { it.isConsumed }) return@awaitEachGesture
                    if (changes.none { it.pressed }) {
                        if (!scrollOnly) {
                            changes.forEach { it.consume() }
                            tap.value(button(), row, col)
                        }
                        return@awaitEachGesture
                    }
                    last = changes.first().uptimeMillis
                    val touching = changes.filter { it.pressed }
                    fingers = maxOf(fingers, touching.size)
                    val strayed = touching.filter {
                        (it.position - from.getOrPut(it.id) { it.position }).getDistance() > viewConfiguration.touchSlop
                    }
                    if (strayed.isEmpty()) continue
                    if (fingers > 1) return@awaitEachGesture
                    scrollOnly = true
                    val by = strayed.first().position.y - down.position.y
                    if (abs(by) > viewConfiguration.touchSlop) {
                        dragged = strayed.first()
                        dragged.consume()
                        moved(by - sign(by) * viewConfiguration.touchSlop)
                    }
                }
                if (dragged == null) {
                    haptic.performHapticFeedback(HapticFeedbackType.LongPress)
                    val button = button()
                    var at = row to col
                    holding[0] = true
                    try {
                        do {
                            val changes = awaitPointerEvent().changes
                            changes.forEach { it.consume() }
                            val now = changes.firstOrNull { it.id == down.id && it.pressed }?.let { cellAt(it.position) } ?: at
                            if (now != at) hold.value(PointerMove.HELD, button, now.first, now.second)
                            at = now
                        } while (changes.any { it.pressed })
                    } finally {
                        holding[0] = false
                        // However the touch ends, the program is not left with a button down.
                        hold.value(PointerMove.UP, button, at.first, at.second)
                    }
                    return@awaitEachGesture
                }
                val whole = verticalDrag(dragged.id) { change ->
                    speed.addPointerInputChange(change)
                    moved(change.positionChange().y)
                    change.consume()
                }
                val velocity = speed.calculateVelocity().y
                if (whole && abs(velocity) > viewConfiguration.touchSlop * GLIDE_FROM) {
                    glide = launch {
                        var at = 0f
                        AnimationState(0f, velocity).animateDecay(splineBasedDecay(density)) {
                            moved(value - at)
                            at = value
                        }
                    }
                }
            }
        }
    }

    // How large the drawing is, apart from the frames: most of them leave it as it was.
    val gridSize = remember(program.frames, painter) {
        derivedStateOf {
            val shown = frame.value
            val cells = painter
            if (cells == null) 0 to 0 else shown.cols * cells.cellWidth to shown.lines.size * cells.cellHeight
        }
    }
    Box(
        modifier
            .background(MaterialTheme.colorScheme.background)
            .then(pinch)
            .padding(top = contentTopPadding, bottom = contentBottomPadding)
            .onSizeChanged {
                width = it.width
                // Taken with the insets it was laid out with, so the two always belong together.
                openHeight = it.height + maxOf(ime.getBottom(density), bars.getBottom(density))
            }
            .clipToBounds()
            .then(touch),
    ) {
        if (painter == null) return@Box
        Spacer(
            Modifier
                .fillMaxSize()
                // The drawing has its own size, whatever room there is: the keyboard sliding over
                // it moves the edge it is cut at and draws nothing anew.
                .layout { measurable, constraints ->
                    val (gridWidth, gridHeight) = gridSize.value
                    val placeable = measurable.measure(Constraints.fixed(gridWidth, gridHeight))
                    layout(constraints.maxWidth, constraints.maxHeight) {
                        placeable.place(((constraints.maxWidth - gridWidth) / 2).coerceAtLeast(0), 0)
                    }
                }
                .graphicsLayer {
                    // While the fingers move, the picture as it is grows and shrinks; from the
                    // corner that stays in place when the program lays itself out again.
                    transformOrigin = TransformOrigin(0f, 0f)
                    scaleX = zoom.floatValue
                    scaleY = zoom.floatValue
                }
                .drawBehind { drawIntoCanvas { painter.draw(it.nativeCanvas, frame.value) } },
        )
    }
}

/** What fits, and the height of the keyboard it was reckoned for. */
private data class Area(val rows: Int, val cols: Int, val imeTarget: Int)

/** The font of the transcript's output in the four faces a program can ask for. */
@Composable
private fun rememberLook(): ProgramLook {
    val family = codeStyle().fontFamily
    val resolver = LocalFontFamilyResolver.current
    val faces = remember(family, resolver) {
        List(4) { face ->
            resolver.resolve(
                family,
                if (face and 1 != 0) FontWeight.Bold else FontWeight.Normal,
                if (face and 2 != 0) FontStyle.Italic else FontStyle.Normal,
            )
        }
    }
    val (regular, bold, italic, boldItalic) = faces.map { it.value as Typeface }
    val foreground = MaterialTheme.colorScheme.onBackground.toArgb()
    val background = MaterialTheme.colorScheme.background.toArgb()
    return remember(regular, bold, italic, boldItalic, foreground, background) {
        ProgramLook(regular, bold, italic, boldItalic, foreground, background)
    }
}

/** The buttons of the mouse by how many fingers they take. */
private val BUTTONS = listOf(MouseButton.LEFT, MouseButton.RIGHT, MouseButton.MIDDLE)

/** As many columns fit unless the user chose a size: opencode and the like need about that many. */
private const val FITTING_COLUMNS = 64

/** A finger leaving faster than this many slops a second lets the text glide on. */
private const val GLIDE_FROM = 20

/** How long the area must stay as it is before the program hears of it. */
private const val AREA_SETTLE_MS = 80L
