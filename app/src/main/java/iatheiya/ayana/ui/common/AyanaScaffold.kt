package iatheiya.ayana.ui.common

import androidx.compose.foundation.background
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.style.TextAlign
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
import iatheiya.ayana.ui.liquid.edgeDim
import iatheiya.ayana.ui.liquid.edgeBlur
import iatheiya.ayana.ui.liquid.Edge
import iatheiya.ayana.ui.liquid.LiquidBackdrop
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.Dp
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.SideEffect
import androidx.compose.runtime.compositionLocalOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateListOf

/**
 * The title a page has pinned to the top, beside the back button. The scaffold draws it outside
 * what the button's glass sees, so the glass never shows the title bent and mirrored in its rim.
 */
internal class PinnedTitleHost {
    val entries = mutableStateListOf<PinnedTitleEntry>()
}

/** One page's pinned title, and how it moves while that page is swapped with another. */
internal class PinnedTitleEntry {
    var title by mutableStateOf<String?>(null)
    var moves by mutableStateOf<Modifier>(Modifier)
}

internal val LocalPinnedTitle = compositionLocalOf<PinnedTitleHost?> { null }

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
    val pinnedTitle = remember { PinnedTitleHost() }

    // Swapped with another screen that has the same back button, this one's content moves while
    // the button stays put, drawn by one of the two.
    val motion = LocalPageMotion.current
    Surface(color = if (motion != null) Color.Transparent else background, modifier = modifier.fillMaxSize()) {
        CompositionLocalProvider(
            LocalLiquidBackdrop provides backdrop,
            LocalPageMotion provides null,
            LocalPinnedTitle provides pinnedTitle,
            LocalPageMoves provides Modifier,
        ) {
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
                // The pinned title moves with the page, the button does not.
                for (entry in pinnedTitle.entries) {
                    val title = entry.title ?: continue
                    Box(
                        Modifier
                            .fillMaxWidth()
                            .then(motion?.floating ?: Modifier)
                            .then(entry.moves)
                            .statusBarsPadding()
                            .padding(top = Ui.topBarTopPadding)
                            .height(Ui.topButtonSize)
                            .padding(horizontal = Ui.topButtonSize + Ui.topBarHorizontalPadding * 2),
                        contentAlignment = Alignment.Center,
                    ) {
                        Text(
                            text = title,
                            style = MaterialTheme.typography.headlineSmall,
                            color = MaterialTheme.colorScheme.onBackground,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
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
        val density = LocalDensity.current
        // The highest the title may stand: level with the back button, its middle on the
        // button's middle. A room that would not fit below the button fits more often so, and
        // does not scroll by a few pixels for nothing.
        val headline = MaterialTheme.typography.headlineSmall
        val titleLine = with(density) {
            (if (headline.lineHeight.isSp) headline.lineHeight else headline.fontSize * TITLE_LINE_FACTOR).toDp()
        }
        val statusTop = WindowInsets.statusBars.getTop(density).let { with(density) { it.toDp() } }
        val top = statusTop + Ui.topBarTopPadding + (Ui.topButtonSize - titleLine) / 2
        // A room taller than the screen pins its title beside the back button, over a backing
        // the cards slide softly under; one that fits keeps it standing over its cards.
        val pinned = scrollState.maxValue > 0
        val backdrop = rememberLiquidBackdrop()
        PinTitle(if (pinned) title else null)
        Column(
            Modifier
                .fillMaxSize()
                .then(if (pinned) Modifier.liquidBackdrop(backdrop, MaterialTheme.colorScheme.background) else Modifier)
                .verticalScroll(scrollState),
        ) {
            Column(
                Modifier
                    .fillMaxWidth()
                    .heightIn(min = page)
                    .padding(top = if (pinned) 0.dp else top, bottom = PAGE_BOTTOM_ROOM),
                verticalArrangement = Arrangement.Center,
            ) {
                if (pinned) {
                    // Room for the backing and its soft edge, so the first card starts clear of both.
                    Spacer(Modifier.height(pinnedTitleRoom(statusTop)))
                } else {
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
                }
                content()
            }
        }
        if (pinned) PinnedTitleBacking(statusTop, backdrop)
    }
}

/** Hands [title] to the scaffold to pin beside the back button; null takes it away. */
@Composable
fun PinTitle(title: String?) {
    val host = LocalPinnedTitle.current ?: return
    val moves = LocalPageMoves.current
    val entry = remember(host) { PinnedTitleEntry() }
    SideEffect {
        entry.title = title
        entry.moves = moves
    }
    DisposableEffect(host, entry) {
        host.entries.add(entry)
        onDispose { host.entries.remove(entry) }
    }
}

/**
 * Where the solid backing under a pinned title ends: at the middle of the title's line. The soft
 * edge starts there, under the lower half of the title, and stretches on below it.
 */
fun pinnedTitleBottom(statusTop: Dp): Dp = statusTop + Ui.topBarTopPadding + Ui.topButtonSize / 2

/** The room a page leaves at its top for a pinned title, its backing and its soft edge. */
fun pinnedTitleRoom(statusTop: Dp): Dp = pinnedTitleBottom(statusTop) + PINNED_TITLE_FADE

/**
 * The backing under a pinned title, as under the drawer's: solid down to just below the title,
 * then a short soft edge where what scrolls under it dims and blurs away. [backdrop] records what
 * scrolls, for the blur.
 */
@Composable
fun PinnedTitleBacking(statusTop: Dp, backdrop: LiquidBackdrop) {
    val bottom = pinnedTitleBottom(statusTop)
    Box(Modifier.fillMaxWidth().height(bottom).background(MaterialTheme.colorScheme.background))
    Box(
        Modifier
            .padding(top = bottom)
            .fillMaxWidth()
            .height(PINNED_TITLE_FADE)
            .edgeBlur(Edge.Top, backdrop, blur = PINNED_TITLE_BLUR)
            .edgeDim(Edge.Top, peak = 1f),
    )
}

/** The soft edge under a pinned title: as long and as blurred as the drawer's. */
private val PINNED_TITLE_FADE = 40.dp
private val PINNED_TITLE_BLUR = 8.dp

/** A title's line height for its font size, when its style does not give one. */
private const val TITLE_LINE_FACTOR = 1.33f

/** Room left under the last card of a page. */
private val PAGE_BOTTOM_ROOM = Ui.spaceXl
