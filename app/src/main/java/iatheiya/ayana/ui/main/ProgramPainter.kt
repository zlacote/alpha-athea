package iatheiya.ayana.ui.main

import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.Path
import android.graphics.Typeface
import android.util.SparseIntArray
import iatheiya.ayana.screen.BoxDrawing
import iatheiya.ayana.screen.CellStyle
import iatheiya.ayana.screen.CursorShape
import iatheiya.ayana.screen.ScreenRow
import iatheiya.ayana.screen.ScreenSnapshot
import kotlin.math.abs
import kotlin.math.roundToInt

/** The faces a program's text is drawn in, and the terminal's own two colours. */
internal class ProgramLook(
    val regular: Typeface,
    val bold: Typeface,
    val italic: Typeface,
    val boldItalic: Typeface,
    val foreground: Int,
    val background: Int,
) {
    /** The width of a cell for each pixel of text size. */
    val advance: Float = Paint().run {
        typeface = regular
        textSize = MEASURED_SIZE
        isSubpixelText = true
        (measureText("M") / MEASURED_SIZE).coerceAtLeast(0.1f)
    }

    private companion object {
        const val MEASURED_SIZE = 100f
    }
}

/**
 * Draws a program's screen, each character exactly in its cell. A cell is a whole number of pixels
 * wide and high, and the text is sized to it: so neighbouring backgrounds and lines join without
 * seams, and a row of plain characters can be drawn in one go and still stand in its cells.
 *
 * It keeps its paints and its measurements: drawing a frame allocates nothing worth speaking of.
 */
internal class ProgramPainter(private val look: ProgramLook, val cellWidth: Int) {

    val textSize: Float = cellWidth / look.advance

    private val paint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        isSubpixelText = true
        hinting = Paint.HINTING_OFF
        // Ligatures would draw several cells as one.
        fontFeatureSettings = "'liga' 0, 'clig' 0, 'calt' 0"
        textSize = this@ProgramPainter.textSize
        typeface = look.regular
    }

    val cellHeight: Int
    private val baseline: Float

    init {
        val metrics = paint.fontMetrics
        val height = metrics.descent - metrics.ascent
        cellHeight = height.coerceIn(textSize, textSize * MAX_LINE_HEIGHT).roundToInt().coerceAtLeast(1)
        baseline = (cellHeight - height) / 2 - metrics.ascent
    }

    /** Fills of whole pixels: with smoothing, two that touch would show a seam. */
    private val fill = Paint()
    private val stroke = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE }
    private val path = Path()
    private val light = (cellWidth / 8f).roundToInt().coerceAtLeast(1)

    private val faces = arrayOf(look.regular, look.bold, look.italic, look.boldItalic)

    /** How wide each character is in each face, as the bits of a float; measured once. */
    private val widths = Array(faces.size) { SparseIntArray() }
    private var face = 0
    private var run = CharArray(256)

    fun draw(canvas: Canvas, screen: ScreenSnapshot) {
        for (row in screen.lines.indices) {
            val line = screen.lines[row]
            val top = row * cellHeight
            drawBackgrounds(canvas, line, top)
            drawText(canvas, line, top)
        }
        if (screen.cursorVisible && screen.cursorRow in screen.lines.indices) drawCursor(canvas, screen)
    }

    // ------------------------------------------------------------- colours

    private fun ink(style: CellStyle): Int {
        val ink = if (style.inverse) ownBackground(style) else ownForeground(style)
        return if (style.dim) mix(ink, paper(style)) else ink
    }

    private fun paper(style: CellStyle): Int = if (style.inverse) ownForeground(style) else ownBackground(style)

    private fun ownForeground(style: CellStyle): Int =
        style.foreground.let { if (it < 0) look.foreground else it or OPAQUE }

    private fun ownBackground(style: CellStyle): Int =
        style.background.let { if (it < 0) look.background else it or OPAQUE }

    /** Halfway from one colour to the other. */
    private fun mix(a: Int, b: Int): Int = OPAQUE or (((a and 0xFEFEFE) ushr 1) + ((b and 0xFEFEFE) ushr 1))

    // ---------------------------------------------------------------- rows

    private fun drawBackgrounds(canvas: Canvas, line: ScreenRow, top: Int) {
        var from = 0
        while (from < line.cols) {
            val paper = paper(line.style(from))
            var to = from + 1
            while (to < line.cols && paper(line.style(to)) == paper) to++
            if (paper != look.background) {
                fill.color = paper
                rect(canvas, from * cellWidth, top, to * cellWidth, top + cellHeight)
            }
            from = to
        }
    }

    private fun drawText(canvas: Canvas, line: ScreenRow, top: Int) {
        if (run.size < line.cols) run = CharArray(line.cols)
        var col = 0
        while (col < line.cols) {
            val style = line.style(col)
            var end = col + 1
            while (end < line.cols && line.style(end) == style) end++
            if (!style.hidden) drawStretch(canvas, line, col, end, style, top)
            col = end
        }
    }

    /** The cells from [from] to [to], which all look the same. */
    private fun drawStretch(canvas: Canvas, line: ScreenRow, from: Int, to: Int, style: CellStyle, top: Int) {
        val color = ink(style)
        var ready = false
        var col = from
        while (col < to) {
            val code = line.code(col)
            if (code == ScreenRow.BLANK || code == ScreenRow.TAIL) {
                col++
                continue
            }
            if (!ready) {
                use(style, color)
                ready = true
            }
            if (!isPlain(line, col)) {
                drawSingle(canvas, line, col, top, color)
                col++
                continue
            }
            // As many as follow, the blanks between them with them.
            var count = 0
            var length = 0
            while (col + count < to) {
                val next = line.code(col + count)
                if (next != ScreenRow.BLANK && !isPlain(line, col + count)) break
                run[count++] = next.toChar()
                if (next != ScreenRow.BLANK) length = count
            }
            canvas.drawText(run, 0, length, (col * cellWidth).toFloat(), top + baseline, paint)
            col += count
        }
        if (style.underline || style.strikethrough) {
            fill.color = color
            val left = from * cellWidth
            val right = to * cellWidth
            if (style.underline) {
                val y = (top + baseline.roundToInt() + light).coerceAtMost(top + cellHeight - light)
                rect(canvas, left, y, right, y + light)
            }
            if (style.strikethrough) {
                val y = top + (baseline - textSize * STRIKE_HEIGHT).roundToInt()
                rect(canvas, left, y, right, y + light)
            }
        }
    }

    private fun use(style: CellStyle, color: Int) {
        paint.color = color
        face = (if (style.bold) 1 else 0) + (if (style.italic) 2 else 0)
        paint.typeface = faces[face]
    }

    /**
     * Whether the character can be drawn in one go with its neighbours: a letter of the alphabets
     * that need no joining, and exactly a cell wide in this font.
     */
    private fun isPlain(line: ScreenRow, col: Int): Boolean {
        val code = line.code(col)
        return code in 0x21 until FIRST_COMPLEX && line.marks(col) == null && abs(width(code) - cellWidth) < SAME_WIDTH
    }

    private fun width(code: Int): Float {
        val known = widths[face]
        val at = known.indexOfKey(code)
        if (at >= 0) return Float.fromBits(known.valueAt(at))
        val width = paint.measureText(String(Character.toChars(code)))
        known.put(code, width.toRawBits())
        return width
    }

    /** One character in its own cell (or two): in the middle of it, and narrowed when it is too wide. */
    private fun drawSingle(canvas: Canvas, line: ScreenRow, col: Int, top: Int, color: Int) {
        val code = line.code(col)
        val left = col * cellWidth
        if (drawShape(canvas, code, left, top, color)) return
        val room = cellWidth * if (col + 1 < line.cols && line.code(col + 1) == ScreenRow.TAIL) 2 else 1
        val width = width(code)
        val scale = if (width > room) room / width else 1f
        val text = String(Character.toChars(code)) + line.marks(col).orEmpty()
        paint.textScaleX = scale
        canvas.drawText(text, left + (room - width * scale) / 2, top + baseline, paint)
        paint.textScaleX = 1f
    }

    // -------------------------------------------------------------- cursor

    private fun drawCursor(canvas: Canvas, screen: ScreenSnapshot) {
        val line = screen.lines[screen.cursorRow]
        var col = screen.cursorCol.coerceIn(0, line.cols - 1)
        if (line.code(col) == ScreenRow.TAIL && col > 0) col--
        val style = line.style(col)
        val wide = col + 1 < line.cols && line.code(col + 1) == ScreenRow.TAIL
        val left = col * cellWidth
        val right = left + cellWidth * if (wide) 2 else 1
        val top = screen.cursorRow * cellHeight
        val bottom = top + cellHeight
        fill.color = ink(style)
        when (screen.cursorShape) {
            CursorShape.BAR -> rect(canvas, left, top, left + light * 2, bottom)
            CursorShape.UNDERLINE -> rect(canvas, left, bottom - light * 2, right, bottom)
            CursorShape.BLOCK -> {
                rect(canvas, left, top, right, bottom)
                if (style.hidden || line.code(col) == ScreenRow.BLANK) return
                val color = paper(style)
                use(style, color)
                drawSingle(canvas, line, col, top, color)
            }
        }
    }

    // -------------------------------------------------------------- shapes

    /** Lines, blocks and dots are drawn to the cell's own edges, where a font would leave gaps. */
    private fun drawShape(canvas: Canvas, code: Int, left: Int, top: Int, color: Int): Boolean {
        when (code) {
            in 0x2500..0x257F -> {
                fill.color = color
                stroke.color = color
                stroke.strokeWidth = light.toFloat()
                when {
                    BoxDrawing.isRound(code) -> drawRound(canvas, code, left, top)
                    BoxDrawing.isLines(code) -> drawLines(canvas, code, left, top)
                    else -> drawDiagonals(canvas, code, left, top)
                }
            }
            in 0x2580..0x259F -> {
                fill.color = color
                drawBlock(canvas, code, left, top, color)
            }
            in 0x2800..0x28FF -> {
                paint.color = color
                drawDots(canvas, code - 0x2800, left, top)
            }
            else -> return false
        }
        return true
    }

    private fun thickness(weight: Int): Int = if (weight == BoxDrawing.HEAVY) light * 2 else light

    private fun drawLines(canvas: Canvas, code: Int, left: Int, top: Int) {
        val up = BoxDrawing.up(code)
        val right = BoxDrawing.right(code)
        val down = BoxDrawing.down(code)
        val back = BoxDrawing.left(code)
        val x = left + cellWidth / 2
        val y = top + cellHeight / 2
        val endX = left + cellWidth
        val endY = top + cellHeight
        val dashes = BoxDrawing.dashes(code)
        if (dashes > 0) {
            drawDashes(canvas, dashes, thickness(maxOf(up, right)), right != 0, left, top)
            return
        }
        // Each arm runs from the cell's edge to where it meets the others in the middle. A line of
        // an odd thickness has its middle in a pixel, not between two.
        val odd = light and 1
        arm(right, up, down, back) { across, from, thick -> rect(canvas, x + from, y + across, endX, y + across + thick) }
        arm(back, up, down, right) { across, from, thick -> rect(canvas, left, y + across, x - from + odd, y + across + thick) }
        arm(down, back, right, up) { across, from, thick -> rect(canvas, x + across, y + from, x + across + thick, endY) }
        arm(up, back, right, down) { across, from, thick -> rect(canvas, x + across, top, x + across + thick, y - from + odd) }
    }

    /**
     * One arm of [weight], with the arms on its two sides (the one toward the top or the left
     * first) and the one opposite. [line] is called for each line of it: how far across the middle
     * its first pixel is, how far along the arm it starts, and how thick it is.
     */
    private inline fun arm(weight: Int, before: Int, after: Int, opposite: Int, line: (across: Int, from: Int, thick: Int) -> Unit) {
        if (weight == BoxDrawing.NONE) return
        // The first pixel of a light line through the middle, and how far a double's two lie from it.
        val middle = -(light / 2)
        val apart = light
        if (weight == BoxDrawing.DOUBLE) {
            val first = if (before == BoxDrawing.DOUBLE) apart else if (after == BoxDrawing.DOUBLE) -apart else 0
            val second = if (after == BoxDrawing.DOUBLE) apart else if (before == BoxDrawing.DOUBLE) -apart else 0
            line(middle - apart, middle + first, light)
            line(middle + apart, middle + second, light)
            return
        }
        val thick = thickness(weight)
        val from = when {
            before == BoxDrawing.DOUBLE && after == BoxDrawing.DOUBLE -> middle + apart
            (before == BoxDrawing.DOUBLE || after == BoxDrawing.DOUBLE) && opposite == BoxDrawing.NONE -> middle - apart
            before == BoxDrawing.HEAVY || after == BoxDrawing.HEAVY -> -light
            else -> middle
        }
        line(-(thick / 2), from, thick)
    }

    private fun drawDashes(canvas: Canvas, count: Int, thick: Int, level: Boolean, left: Int, top: Int) {
        val length = if (level) cellWidth else cellHeight
        val gap = (length / (count * 3)).coerceAtLeast(1)
        for (k in 0 until count) {
            val from = length * k / count + gap / 2
            val to = length * (k + 1) / count - (gap - gap / 2)
            if (level) {
                val y = top + cellHeight / 2 - thick / 2
                rect(canvas, left + from, y, left + to, y + thick)
            } else {
                val x = left + cellWidth / 2 - thick / 2
                rect(canvas, x, top + from, x + thick, top + to)
            }
        }
    }

    private fun drawRound(canvas: Canvas, code: Int, left: Int, top: Int) {
        // The middle of the line that a straight neighbour draws in whole pixels.
        val x = left + cellWidth / 2 - light / 2 + light / 2f
        val y = top + cellHeight / 2 - light / 2 + light / 2f
        val radius = minOf(cellWidth, cellHeight) / 2f
        val sideX = if (BoxDrawing.right(code) != 0) 1 else -1
        val sideY = if (BoxDrawing.down(code) != 0) 1 else -1
        path.rewind()
        path.moveTo(if (sideX > 0) (left + cellWidth).toFloat() else left.toFloat(), y)
        path.lineTo(x + sideX * radius, y)
        path.quadTo(x, y, x, y + sideY * radius)
        path.lineTo(x, if (sideY > 0) (top + cellHeight).toFloat() else top.toFloat())
        canvas.drawPath(path, stroke)
    }

    private fun drawDiagonals(canvas: Canvas, code: Int, left: Int, top: Int) {
        val x = left.toFloat()
        val y = top.toFloat()
        if (code != 0x2572) canvas.drawLine(x, y + cellHeight, x + cellWidth, y, stroke)
        if (code != 0x2571) canvas.drawLine(x, y, x + cellWidth, y + cellHeight, stroke)
    }

    private fun drawBlock(canvas: Canvas, code: Int, left: Int, top: Int, color: Int) {
        val right = left + cellWidth
        val bottom = top + cellHeight
        val middleX = left + cellWidth / 2
        val middleY = top + cellHeight / 2
        when (code) {
            0x2580 -> rect(canvas, left, top, right, middleY)
            0x2584 -> rect(canvas, left, middleY, right, bottom)
            in 0x2581..0x2588 -> rect(canvas, left, bottom - eighths(cellHeight, code - 0x2580), right, bottom)
            0x258C -> rect(canvas, left, top, middleX, bottom)
            in 0x2589..0x258F -> rect(canvas, left, top, left + eighths(cellWidth, 0x2590 - code), bottom)
            0x2590 -> rect(canvas, middleX, top, right, bottom)
            in 0x2591..0x2593 -> {
                // The shades are the colour thinned out: a quarter, a half and three quarters of it.
                fill.color = (color and 0xFFFFFF) or ((code - 0x2590) * 0x40 shl 24)
                rect(canvas, left, top, right, bottom)
            }
            0x2594 -> rect(canvas, left, top, right, top + eighths(cellHeight, 1))
            0x2595 -> rect(canvas, right - eighths(cellWidth, 1), top, right, bottom)
            else -> {
                val quarters = QUARTERS[code - 0x2596]
                if (quarters and 1 != 0) rect(canvas, left, top, middleX, middleY)
                if (quarters and 2 != 0) rect(canvas, middleX, top, right, middleY)
                if (quarters and 4 != 0) rect(canvas, left, middleY, middleX, bottom)
                if (quarters and 8 != 0) rect(canvas, middleX, middleY, right, bottom)
            }
        }
    }

    private fun eighths(length: Int, count: Int): Int = (length * count / 8f).roundToInt().coerceAtLeast(1)

    /** Braille, which programs draw their graphs in: two columns of four dots. */
    private fun drawDots(canvas: Canvas, dots: Int, left: Int, top: Int) {
        val radius = cellWidth / 8f
        for (dot in 0 until 8) {
            if (dots shr dot and 1 == 0) continue
            val column = if (dot < 6) dot / 3 else dot - 6
            val row = if (dot < 6) dot % 3 else 3
            canvas.drawCircle(left + cellWidth * (column * 2 + 1) / 4f, top + cellHeight * (row * 2 + 1) / 8f, radius, paint)
        }
    }

    private fun rect(canvas: Canvas, left: Int, top: Int, right: Int, bottom: Int) =
        canvas.drawRect(left.toFloat(), top.toFloat(), right.toFloat(), bottom.toFloat(), fill)

    private companion object {
        const val OPAQUE = 0xFF000000.toInt()

        /** Past the Latin, Greek and Cyrillic letters come scripts whose characters join or turn. */
        const val FIRST_COMPLEX = 0x530
        const val SAME_WIDTH = 0.02f
        const val MAX_LINE_HEIGHT = 1.5f
        const val STRIKE_HEIGHT = 0.28f

        /** The quarters filled in U+2596 to U+259F: upper left 1, upper right 2, lower left 4, lower right 8. */
        val QUARTERS = intArrayOf(4, 8, 1, 13, 9, 7, 11, 2, 6, 14)
    }
}
