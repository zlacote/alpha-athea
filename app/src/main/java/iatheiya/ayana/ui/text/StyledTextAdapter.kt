package iatheiya.ayana.ui.text

import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.text.SpanStyle
import androidx.compose.ui.text.font.FontStyle
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextDecoration
import iatheiya.ayana.text.Rgb
import iatheiya.ayana.text.Style
import iatheiya.ayana.text.StyledText

/** The one place the pure core text model meets Compose's [AnnotatedString]. */
fun StyledText.toAnnotated(): AnnotatedString =
    AnnotatedString(
        text = text,
        spanStyles = spans.map { AnnotatedString.Range(it.style.toSpanStyle(), it.start, it.end) },
    )

private fun Style.toSpanStyle(): SpanStyle {
    val lines = listOfNotNull(
        TextDecoration.Underline.takeIf { underline },
        TextDecoration.LineThrough.takeIf { strikethrough },
    )
    val color = foreground?.toColor() ?: Color.Unspecified
    return SpanStyle(
        // Faint text keeps its colour at half strength; without a colour of its own the text's
        // colour is not known here, so it is left as it is.
        color = if (dim && color != Color.Unspecified) color.copy(alpha = DIM_ALPHA) else color,
        background = background?.toColor() ?: Color.Unspecified,
        fontWeight = if (bold) FontWeight.Bold else null,
        fontStyle = if (italic) FontStyle.Italic else null,
        textDecoration = if (lines.isEmpty()) null else TextDecoration.combine(lines),
    )
}

private const val DIM_ALPHA = 0.6f

private fun Rgb.toColor(): Color = Color(argb)
