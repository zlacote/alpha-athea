package iatheiya.ayana.ui.theme

import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.ui.unit.dp

/**
 * Single source of truth for shared UI dimensions and shapes.
 * Every "similar" element references the same constant — no duplicates
 * that can drift apart.
 */
object Ui {
    // ---- Spacing ----------------------------------------------------------
    // One scale for the whole interface; blocks, rows and fields take their room from it.
    val spaceXs = 4.dp
    val spaceS = 8.dp
    val spaceM = 12.dp
    val spaceL = 16.dp
    val spaceXl = 24.dp

    /** Side margin of cards, bands and fields on a page. */
    val screenGutter = spaceM

    /** Room above and below every block on a page (card, band, field): neighbours sit twice this apart. */
    val sectionGap = spaceS

    /** The least room between a row's text and its control (a switch, a chevron). */
    val controlGap = spaceL

    /** Side inset of loose text on a page (a hint, a help line) between cards. */
    val pageTextInset = screenGutter + spaceS

    // ---- Shapes -----------------------------------------------------------
    val menuRadius = 24.dp
    val menuShape = RoundedCornerShape(menuRadius)
    val bubbleShape = RoundedCornerShape(22.dp)
    val panelRadius = 28.dp
    val panelShape = RoundedCornerShape(panelRadius)
    val dialogShape = RoundedCornerShape(20.dp)

    /** Corners of a settings card, and of blocks built to sit among cards. */
    val cardRadius = 20.dp
    val cardShape = RoundedCornerShape(cardRadius)
    val pillShape = RoundedCornerShape(50.dp)

    // ---- Menus ------------------------------------------------------------
    val menuMinWidth = 190.dp
    val menuItemMinHeight = 56.dp
    val menuIconSize = 24.dp
    val menuElevation = 3.dp

    // ---- Top bar ----------------------------------------------------------
    val topButtonSize = 48.dp
    val topBarHorizontalPadding = 10.dp
    val topBarTopPadding = 14.dp
    val topBarBottomPadding = 6.dp
    val topBarContentTop = 62.dp

    // ---- Soft edges -------------------------------------------------------
    // The blur and darkening at the top and bottom of the chat and of the drawer: one set for all.
    /** How far a soft edge reaches past the system bar it starts at. */
    val edgeFadeExtent = 120.dp
    /** The same for the top of the chat: shorter, it only has to carry the floating buttons. */
    val topEdgeFadeExtent = 92.dp
    /** How dark a soft edge is at the very edge. */
    const val edgeDimAlpha = 0.78f
    /** How much a soft edge blurs at the very edge. */
    val edgeBlur = 18.dp


    // ---- Composer ---------------------------------------------------------
    val composerButtonSize = 38.dp

    // ---- Composer metrics --------------------------------------------------
    // One set for every field built like the composer (the composer, search, the Keys field) and
    // for the buttons that match it, so their sizes and gaps cannot drift apart.

    /** The drawn circle of the send button, and of the jump-down button above it. */
    val sendCircleSize = composerButtonSize

    /** A docked panel's inner side padding. */
    val composerPaddingH = 8.dp

    /** From the panel's inner edge to the button row's last button. */
    val composerButtonRowEnd = 4.dp

    /** From the panel's edge to the send circle's edge. */
    val sendButtonInset = composerPaddingH + composerButtonRowEnd

    /** The least height of a one-line field, so its buttons sit in it with room. */
    val composerFieldMinHeight = 44.dp
    val composerButtonSpace = 52.dp
    val composerButtonRowHeight = 44.dp
    val composerFieldEndGrown = 8.dp
    val composerFieldTopGrown = 10.dp

    // ---- Key row ----------------------------------------------------------
    // Wider than tall: a row of keys costs little height.
    val keyMinHeight = 36.dp
    val keyPaddingH = 8.dp
    val keyVisibleCount = 7
    val keySeparatorWidth = 1.dp
    val keyRowPaddingH = 2.dp
    val keyRowPaddingV = 2.dp

    // ---- Bubbles ----------------------------------------------------------
    val bubblePaddingH = 16.dp
    val bubblePaddingTop = 12.dp
    val bubblePaddingBottom = 14.dp
    val bubbleMaxWidthFraction = 0.85f
    val outputPaddingH = 12.dp

    // ---- Drawer -----------------------------------------------------------
    val drawerWidthFraction = 0.72f

    // ---- Common paddings --------------------------------------------------
    val screenPadding = 16.dp
    val headerPaddingV = 4.dp
    val contentPaddingV = 8.dp

    // ---- Fades & chevrons -------------------------------------------------
    val fadeHeight = 24.dp
    val tailFadeHeight = 26.dp
    val chevronExpandSize = 20.dp
    val chevronCollapseSize = 16.dp


    // ---- Alphas -----------------------------------------------------------
    const val highlightAlpha = 0.08f
    const val pressWashAlpha = 0.12f
    const val glowFadeMs = 500
    const val drawerDarkenAlpha = 0.45f
    const val chevronAlpha = 0.5f
    const val chevronAlphaCollapsedPreview = 0.6f
    const val ghostAlpha = 0.45f
    /** How strongly a hint (and a count beside a field) shows against its ink. */
    const val hintAlpha = 0.72f
    /** A bar that floats over the bottom edge: its margin from the sides, and its inner padding. */
    val floatingMarginH = 16.dp
    val floatingPaddingH = 4.dp
    const val dotAlpha = 0.85f

    // ---- Virtualization ---------------------------------------------------
    const val virtualizedMaxFraction = 0.5f
    const val chunkSize = 4000
    const val chunkSlack = 400
    const val hugeCharsThreshold = 8000
    const val hugeLinesThreshold = 20 // TAIL_LINES 5 * 4

}
