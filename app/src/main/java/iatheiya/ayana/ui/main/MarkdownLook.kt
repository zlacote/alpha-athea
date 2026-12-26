package iatheiya.ayana.ui.main

import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.text.SpanStyle
import androidx.compose.ui.text.buildAnnotatedString
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontStyle
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.OffsetMapping
import androidx.compose.ui.text.input.TransformedText
import androidx.compose.ui.text.input.VisualTransformation
import iatheiya.ayana.session.bulletIn

/**
 * Markdown as it is meant, shown while it is written: a dot for the sign of a list item, bold,
 * italic, code and headings in their looks. Only the look: the text keeps every sign as typed, so
 * what is sent is the Markdown itself, and a command or a file in it stays right to the letter.
 */
class MarkdownLook(private val codeBackground: Color, private val signs: Color) : VisualTransformation {

    override fun filter(text: AnnotatedString): TransformedText {
        if (text.length > LONGEST) return TransformedText(text, OffsetMapping.Identity)
        val source = text.text
        val shown = StringBuilder(source)
        val look = buildAnnotatedString {
            val spans = ArrayList<Triple<SpanStyle, Int, Int>>()
            var start = 0
            for (line in source.splitToSequence('\n')) {
                val bullet = bulletIn(line)
                if (bullet >= 0) shown.setCharAt(start + bullet, DOT)
                if (HEADING.containsMatchIn(line)) spans += Triple(BOLD, start, start + line.length)
                val code = CODE.findAll(line).map { it.range }.toList()
                for (range in code) spans += Triple(SpanStyle(fontFamily = FontFamily.Monospace, background = codeBackground), start + range.first, start + range.last + 1)
                for ((mark, style, signLength) in WORDS) {
                    for (match in mark.findAll(line)) {
                        val range = match.range
                        if (code.any { it.first <= range.last && range.first <= it.last }) continue
                        spans += Triple(style, start + range.first, start + range.last + 1)
                        spans += Triple(SpanStyle(color = signs), start + range.first, start + range.first + signLength)
                        spans += Triple(SpanStyle(color = signs), start + range.last + 1 - signLength, start + range.last + 1)
                    }
                }
                start += line.length + 1
            }
            append(shown.toString())
            for ((style, from, to) in spans) addStyle(style, from, to)
        }
        return TransformedText(look, OffsetMapping.Identity)
    }

    override fun equals(other: Any?) = other is MarkdownLook && other.codeBackground == codeBackground && other.signs == signs

    override fun hashCode() = 31 * codeBackground.hashCode() + signs.hashCode()

    private companion object {
        const val DOT = '\u2022'

        /** Gone over at every key: a text longer than anyone writes by hand is shown as it is. */
        const val LONGEST = 20_000
        val BOLD = SpanStyle(fontWeight = FontWeight.Bold)
        val HEADING = Regex("^#{1,6} +\\S")
        val CODE = Regex("`[^`]+`")
        val WORDS = listOf(
            Triple(Regex("(?<![\\w*/.])\\*\\*(?=[^\\s*])[^*]*[^\\s*]\\*\\*(?![\\w*/.])"), BOLD, 2),
            Triple(Regex("(?<![\\w*/.])\\*(?=\\w)[^*]*\\w\\*(?![\\w*/.])"), SpanStyle(fontStyle = FontStyle.Italic), 1),
        )
    }
}
