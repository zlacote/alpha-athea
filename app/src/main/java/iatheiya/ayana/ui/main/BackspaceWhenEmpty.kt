package iatheiya.ayana.ui.main

import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection
import android.view.inputmethod.InputConnectionWrapper
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.ui.ExperimentalComposeUiApi
import androidx.compose.ui.Modifier
import androidx.compose.ui.input.key.Key
import androidx.compose.ui.input.key.KeyEventType
import androidx.compose.ui.input.key.key
import androidx.compose.ui.input.key.onPreviewKeyEvent
import androidx.compose.ui.input.key.type
import androidx.compose.ui.platform.InterceptPlatformTextInput
import androidx.compose.ui.platform.PlatformTextInputInterceptor
import androidx.compose.ui.platform.PlatformTextInputMethodRequest

/** What the delete key of a keyboard sends to a terminal. */
internal const val BACKSPACE = "\u007F"

/**
 * Tells of the keyboard's delete key while the field in [content] has nothing to delete ([empty]):
 * the field itself says nothing then. A keyboard either asks the field to delete a character or
 * presses the key, so both ways are listened to; the second by the modifier handed to [content].
 */
@OptIn(ExperimentalComposeUiApi::class)
@Composable
internal fun BackspaceWhenEmpty(empty: () -> Boolean, onBackspace: () -> Unit, content: @Composable (Modifier) -> Unit) {
    val isEmpty = rememberUpdatedState(empty)
    val report = rememberUpdatedState(onBackspace)
    val interceptor = remember {
        PlatformTextInputInterceptor { request, next ->
            next.startInputMethod(
                object : PlatformTextInputMethodRequest {
                    override fun createInputConnection(outAttributes: EditorInfo): InputConnection =
                        object : InputConnectionWrapper(request.createInputConnection(outAttributes), false) {
                            private fun taken(before: Int, after: Int): Boolean {
                                if (before <= 0 || after > 0 || !isEmpty.value()) return false
                                report.value()
                                return true
                            }

                            override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean =
                                taken(beforeLength, afterLength) || super.deleteSurroundingText(beforeLength, afterLength)

                            override fun deleteSurroundingTextInCodePoints(beforeLength: Int, afterLength: Int): Boolean =
                                taken(beforeLength, afterLength) || super.deleteSurroundingTextInCodePoints(beforeLength, afterLength)
                        }
                },
            )
        }
    }
    val key = remember {
        Modifier.onPreviewKeyEvent { event ->
            if (event.key != Key.Backspace || !isEmpty.value()) return@onPreviewKeyEvent false
            if (event.type == KeyEventType.KeyDown) report.value()
            true
        }
    }
    InterceptPlatformTextInput(interceptor) { content(key) }
}
