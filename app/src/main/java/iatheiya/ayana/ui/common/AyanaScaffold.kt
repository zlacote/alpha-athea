package iatheiya.ayana.ui.common

import androidx.compose.foundation.background
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.foundation.layout.statusBars
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.verticalScroll
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.ScrollState
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxScope
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.WindowInsetsSides
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.only
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.text.style.TextOverflow
import iatheiya.ayana.ui.liquid.LocalLiquidBackdrop
import iatheiya.ayana.ui.liquid.liquidBackdrop
import iatheiya.ayana.ui.liquid.rememberLiquidBackdrop
import iatheiya.ayana.ui.theme.Ui

/**
 * A screen with a floating glass back button. The back button stays in its corner;
 * the screen's content, which starts with [AyanaScrollHeader], scrolls under it.
 */
@Composable
fun AyanaScaffold(
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
    backIcon: ImageVector = Icons.AutoMirrored.Filled.ArrowBack,
    /** Drawn above the content and below the back button (which refracts it), e.g. a key being dragged. */
    overlay: @Composable BoxScope.() -> Unit = {},
    /**
     * Glass that floats over the content and refracts it (a bar at the bottom, a button in the
     * corner, a context menu): drawn outside what is recorded, so it never refracts itself.
     */
    floating: @Composable BoxScope.() -> Unit = {},
    content: @Composable ColumnScope.() -> Unit,
) {
    val backdrop = rememberLiquidBackdrop()
    val background = MaterialTheme.colorScheme.background

    // Swapped with another screen that has the same back button, this one's content moves while
    // the button stays put, drawn by one of the two.
    val motion = LocalPageMotion.current
    Surface(color = if (motion != null) Color.Transparent else background, modifier = modifier.fillMaxSize()) {
        CompositionLocalProvider(LocalLiquidBackdrop provides backdrop, LocalPageMotion provides null) {
            Box(Modifier.fillMaxSize()) {
                // The overlay is recorded together with the content, so whatever it draws (a key
                // being dragged) is refracted by the back button when it passes beneath it.
                Box(
                    Modifier
                        .fillMaxSize()
                        .then(motion?.content?.background(background) ?: Modifier)
                        .liquidBackdrop(backdrop, background),
                ) {
                    Column(
                        Modifier
                            .fillMaxSize()
                            .windowInsetsPadding(
                                WindowInsets.safeDrawing.only(
                                    WindowInsetsSides.Start + WindowInsetsSides.End + WindowInsetsSides.Bottom,
                                ),
                            ),
                    ) {
                        content()
                    }
                    overlay()
                }
                if (motion == null || motion.showsBack) {
                    Box(
                        Modifier
                            .fillMaxWidth()
                            .statusBarsPadding()
                            .padding(start = Ui.topBarHorizontalPadding, top = Ui.topBarTopPadding),
                    ) {
                        AyanaRoundButton(onClick = onBack) {
                            Icon(
                                backIcon,
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.onSurface,
                            )
                        }
                    }
                }
                if (motion == null) {
                    floating()
                } else {
                    Box(Modifier.matchParentSize().then(motion.floating)) { floating() }
                }
            }
        }
    }
}

/**
 * The screen title as plain text at the top of the scrolling content, in the row the
 * back button leaves free. It has no outline and scrolls away with the content.
 */
@Composable
fun AyanaScrollHeader(title: String) {
    Column(Modifier.fillMaxWidth()) {
        Box(
            Modifier
                .fillMaxWidth()
                .statusBarsPadding()
                .padding(top = Ui.topBarTopPadding)
                .height(Ui.topButtonSize)
                .padding(horizontal = Ui.topButtonSize + Ui.topBarHorizontalPadding * 2),
            contentAlignment = Alignment.Center,
        ) {
            // The same title as every room's (see AyanaPage), where a long room puts it.
            Text(
                text = title,
                style = MaterialTheme.typography.headlineSmall,
                color = MaterialTheme.colorScheme.onBackground,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        }
        Spacer(Modifier.height(Ui.spaceS))
    }
}

/**
 * A settings-like page: its title, and its content under it. When everything fits on the screen,
 * the title and the content stand together in the middle of it, the title just above the first
 * card, never higher than level with the back button; when it does not fit even so, the page
 * scrolls from there. One rule for every such page, so none of them crowds the top and leaves the
 * bottom empty.
 */
@Composable
fun AyanaPage(
    title: String,
    scrollState: ScrollState = rememberScrollState(),
    content: @Composable ColumnScope.() -> Unit,
) {
    BoxWithConstraints(Modifier.fillMaxSize()) {
        val page = maxHeight
        // The highest the title may stand: level with the back button, its middle on the
        // button's middle. A room that would not fit below the button fits more often so, and
        // does not scroll by a few pixels for nothing.
        val top = pageTitleTop()
        Column(
            Modifier
                .fillMaxSize()
                .verticalScroll(scrollState),
        ) {
            Column(
                Modifier
                    .fillMaxWidth()
                    .heightIn(min = page)
                    .padding(top = top, bottom = PAGE_BOTTOM_ROOM),
                verticalArrangement = Arrangement.Center,
            ) {
                // The room's name, centred over its cards, as on every room.
                Text(
                    text = title,
                    style = MaterialTheme.typography.headlineSmall,
                    color = MaterialTheme.colorScheme.onBackground,
                    textAlign = TextAlign.Center,
                    modifier = Modifier
                        .fillMaxWidth()
                        // Clear of the back button, which it may stand level with.
                        .padding(horizontal = Ui.topButtonSize + Ui.topBarHorizontalPadding * 2)
                        .padding(bottom = Ui.spaceS),
                )
                content()
            }
        }
    }
}

/** The highest a page's title stands: level with the back button, its middle on the button's middle. */
@Composable
private fun pageTitleTop(): Dp {
    val density = LocalDensity.current
    val headline = MaterialTheme.typography.headlineSmall
    val titleLine = with(density) {
        (if (headline.lineHeight.isSp) headline.lineHeight else headline.fontSize * TITLE_LINE_FACTOR).toDp()
    }
    return WindowInsets.statusBars.getTop(density).let { with(density) { it.toDp() } } +
        Ui.topBarTopPadding + (Ui.topButtonSize - titleLine) / 2
}

/**
 * A page's title as the settings pages show theirs, for a page whose content is not cards: level
 * with the back button and centred, scrolling away with what is under it.
 */
@Composable
fun AyanaPageTitle(title: String) {
    Text(
        text = title,
        style = MaterialTheme.typography.headlineSmall,
        color = MaterialTheme.colorScheme.onBackground,
        textAlign = TextAlign.Center,
        modifier = Modifier
            .fillMaxWidth()
            .padding(top = pageTitleTop())
            .padding(horizontal = Ui.topButtonSize + Ui.topBarHorizontalPadding * 2)
            .padding(bottom = Ui.spaceS),
    )
}

/** A title's line height for its font size, when its style does not give one. */
private const val TITLE_LINE_FACTOR = 1.33f

/** Room left under the last card of a page. */
private val PAGE_BOTTOM_ROOM = Ui.spaceXl
