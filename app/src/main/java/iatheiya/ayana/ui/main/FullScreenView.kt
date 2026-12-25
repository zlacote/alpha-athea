package iatheiya.ayana.ui.main

import android.graphics.Typeface
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.gestures.calculateZoom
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
import androidx.compose.ui.graphics.TransformOrigin
import androidx.compose.ui.graphics.drawscope.drawIntoCanvas
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.graphics.nativeCanvas
import androidx.compose.ui.graphics.toArgb
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.layout
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalFontFamilyResolver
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
import kotlin.math.roundToInt
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.flow.filterNotNull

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

    val resized = rememberUpdatedState(onFontSizeChange)
    val pinch = if (!pinchZoomEnabled) Modifier else Modifier.pointerInput(chosenSp, density) {
        awaitEachGesture {
            awaitFirstDown(requireUnconsumed = false, pass = PointerEventPass.Initial)
            var pinched = false
            try {
                do {
                    val event = awaitPointerEvent(PointerEventPass.Initial)
                    val size = currentPainter.value?.textSize
                    if (size != null && event.changes.count { it.pressed } >= 2) {
                        pinched = true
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
            .clipToBounds(),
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

/** As many columns fit unless the user chose a size: opencode and the like need about that many. */
private const val FITTING_COLUMNS = 64

/** How long the area must stay as it is before the program hears of it. */
private const val AREA_SETTLE_MS = 80L
