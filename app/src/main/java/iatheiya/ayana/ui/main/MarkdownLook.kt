package iatheiya.ayana.ui.main

import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.text.SpanStyle
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontStyle
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.OffsetMapping
import androidx.compose.ui.text.input.TransformedText
import androidx.compose.ui.text.style.TextDecoration
import androidx.compose.ui.unit.em
import iatheiya.ayana.session.MarkdownStyle
import iatheiya.ayana.session.markdownOf

/**
 * Markdown as it is meant, shown while it is written: a dot for the sign of a list item, bold,
 * italic, code and headings in their looks, without the signs that make them. The signs of the
 * piece [caret] stands in or beside are shown, faintly, so they can be changed. Only the look: the
 * text keeps every sign as typed, so what is sent is the Markdown itself; and signs that may mean
 * something to a shell where they stand are never hidden.
 */
fun markdownLook(text: String, caret: Int?, codeBackground: Color, signs: Color): TransformedText {
    if (text.length > LONGEST) return TransformedText(AnnotatedString(text), OffsetMapping.Identity)
    val markdown = markdownOf(text)
    val hidden = BooleanArray(text.length)
    val faint = ArrayList<IntRange>()
    for (piece in markdown.pieces) {
        val shown = piece.mayBeCommand || (caret != null && caret in piece.start..piece.end)
        for (range in listOf(piece.start until piece.start + piece.opening, piece.end - piece.closing until piece.end)) {
            if (range.isEmpty()) continue
            if (shown) faint += range else hidden.fill(true, range.first, range.last + 1)
        }
    }
    val places = HiddenSigns(hidden)
    val look = AnnotatedString.Builder(text.length)
    val dots = markdown.dots.toHashSet()
    for (at in text.indices) if (!hidden[at]) look.append(if (at in dots) DOT else text[at])
    fun style(style: SpanStyle, from: Int, to: Int) {
        val start = places.originalToTransformed(from)
        val end = places.originalToTransformed(to)
        if (start < end) look.addStyle(style, start, end)
    }
    for (piece in markdown.pieces) {
        val style = when (piece.style) {
            MarkdownStyle.BOLD -> SpanStyle(fontWeight = FontWeight.Bold)
            MarkdownStyle.ITALIC -> SpanStyle(fontStyle = FontStyle.Italic)
            MarkdownStyle.STRUCK -> SpanStyle(textDecoration = TextDecoration.LineThrough)
            MarkdownStyle.CODE -> SpanStyle(fontFamily = FontFamily.Monospace, background = codeBackground)
            MarkdownStyle.CODE_BLOCK -> SpanStyle(fontFamily = FontFamily.Monospace)
            MarkdownStyle.HEADING -> SpanStyle(fontWeight = FontWeight.Bold, fontSize = HEADING_SIZE)
        }
        style(style, piece.start, piece.end)
    }
    for (range in faint) style(SpanStyle(color = signs), range.first, range.last + 1)
    return TransformedText(look.toAnnotatedString(), places)
}

/** The places of a text shown without some of its characters. A place shared by several is the last of them. */
private class HiddenSigns(hidden: BooleanArray) : OffsetMapping {
    private val shownAt = IntArray(hidden.size + 1)
    private val writtenAt: IntArray

    init {
        var shown = 0
        for (at in hidden.indices) {
            shownAt[at] = shown
            if (!hidden[at]) shown++
        }
        shownAt[hidden.size] = shown
        writtenAt = IntArray(shown + 1)
        for (at in shownAt.indices) writtenAt[shownAt[at]] = at
    }

    override fun originalToTransformed(offset: Int) = shownAt[offset.coerceIn(shownAt.indices)]

    override fun transformedToOriginal(offset: Int) = writtenAt[offset.coerceIn(writtenAt.indices)]
}

private const val DOT = '\u2022'
private val HEADING_SIZE = 1.15.em

/** Gone over at every key: a text longer than anyone writes by hand is shown as it is. */
private const val LONGEST = 20_000
