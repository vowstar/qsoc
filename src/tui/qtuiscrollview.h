// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#ifndef QTUISCROLLVIEW_H
#define QTUISCROLLVIEW_H

#include "tui/qtuiblock.h"
#include "tui/qtuiscreen.h"

#include <QList>
#include <QStringList>

#include <memory>
#include <vector>

/**
 * @brief Scrollable text content area with line history
 * @details Stores all output lines. Renders a viewport window.
 *          Auto-scrolls to bottom when new content arrives (unless user scrolled up).
 *          Each line can be normal, dim (thinking), or bold (tool), or
 *          carry a list of styled runs for mixed-style markdown output.
 */
class QTuiScrollView
{
public:
    enum LineStyle : int {
        Normal      = 0,
        Dim         = 1,
        Bold        = 2,
        DiffAdd     = 3, /* '+' lines, rendered green */
        DiffDel     = 4, /* '-' lines, rendered red */
        DiffHunk    = 5, /* '@@' headers, rendered yellow + bold */
        DiffContext = 6, /* unchanged context lines, dim */
        Styled      = 7, /* runs[] holds mixed-style segments; text unused */
    };

    /* Append a complete line */
    void appendLine(const QString &text, LineStyle style = Normal);

    /* Append a styled-runs line. Each run carries its own bold/italic/
     * dim/underline/fg/bg attributes; render() paints them cell-by-cell
     * with soft-wrap that preserves run boundaries. */
    void appendStyledLine(const QList<QTuiStyledRun> &runs);

    /* Replace the most-recently-appended line with a new styled-runs
     * payload. Used by the streaming markdown pipeline so the
     * in-progress final line gets repainted on every chunk without
     * trailing duplicates. No-op if the buffer is empty. */
    void replaceLastStyledLine(const QList<QTuiStyledRun> &runs);

    /* Append a generic block. Takes ownership; the scrollview is the
     * sole owner of every block in its history. */
    void appendBlock(std::unique_ptr<QTuiBlock> block);

    /* Append partial text (streaming). Completes on \n. */
    void appendPartial(const QString &text, LineStyle style = Normal);

    /* Render the viewport to a screen buffer region.
     * Reserves 1 column on the right for ASCII scrollbar. */
    void render(QTuiScreen &screen, int startRow, int height, int width);

    static constexpr int MAX_BLOCKS = 65536;
    static constexpr int MAX_LINES  = MAX_BLOCKS; /* Deprecated alias */

    /* Scroll control */
    void scrollUp(int lines = 1);
    void scrollDown(int lines = 1);
    void scrollToBottom();
    bool isAtBottom() const;
    int  viewportHeight() const { return lastRenderHeight_; }

    /* Clear all content */
    void clear(bool keepViewport = false);

    int totalLines() const { return static_cast<int>(blocks.size()); }

    /* Non-owning pointer to the last block in the scrollback (or
     * nullptr if empty). Lets a streaming consumer detect when an
     * unrelated block has landed in between two chunks so it can
     * start a fresh block instead of retroactively appending out of
     * visual order. */
    QTuiBlock *lastBlock() const { return blocks.empty() ? nullptr : blocks.back().get(); }

    /* Block-aware focus and copy.
     *
     * focusedBlockIdx == -1 means no block is focused; render() applies
     * a bg tint to every cell of the focused block so users can see at
     * a glance which one will be copied. blockAtScreenRow maps a hit
     * test back to a block index using the row->block table cached on
     * the previous render() call, so inputs from outside (mouse click
     * coordinates from the input monitor) line up with what the user
     * actually saw. */
    int  focusedBlockIdx() const { return focusedBlockIdx_; }
    void setFocusedBlockIdx(int idx);
    int  blockAtScreenRow(int screenRow) const;

    /* Resolve a screen row to its owning block and the row's index
     * within that block, using the table cached on the last render().
     * blockIdx == -1 when the row mapped to no block (blank area). */
    struct ScreenRowMap
    {
        int blockIdx   = -1;
        int rowInBlock = -1;
    };
    ScreenRowMap mapScreenToBlock(int screenRow) const;

    /* Route a block-local visual sub-rectangle to its block's logical
     * text extractor. Returns null QString when the block is out of
     * range or cannot map (caller falls back to a screen-cell scrape).
     * Content column origin is 0; the scrollbar occupies the rightmost
     * column, so screen columns pass through unchanged. */
    QString blockSelectedLogicalText(
        int blockIdx, int rowStartInBlock, int colStart, int rowEndInBlock, int colEnd) const;

    /* Copy: returns toMarkdown() of the focused block, or empty if no
     * block is focused. The caller is responsible for delivering the
     * result to the system clipboard (OSC 52, xclip, etc.). */
    QString copyFocusedAsMarkdown() const;
    QString copyFocusedAsPlainText() const;

    /* Toggle the focused block's fold state if it is foldable. No-op
     * when no block is focused or the block does not support folding. */
    void toggleFocusedFold(bool groupHeader = true);
    void toggleToolDetails();
    void setToolDetailsVisible(bool visible);

    /* Get all content as plain text (for dumping after alt screen exit) */
    QString toPlainText() const;

    /* Block-by-block ANSI dump for cooked-mode (--print) and the
     * scrollback flush after exiting the alt screen. Each block is
     * laid out at `width`, painted to a temporary screen, and emitted
     * as styled text without cursor-positioning escapes. */
    QString toAnsi(int width);

    /* Remove obsolete placements before the cell pass. Inline images
     * also invalidate their old rows so blank cells are written again. */
    QString prepareGraphicsLayer(QTuiScreen &screen);
    /* Place images after the cell pass, using zero-based written rows. */
    QString collectGraphicsLayer(const QVector<int> &writtenRows = {});
    void    resetGraphicsState();

    /* Concatenate destroy escapes for every block currently held in
     * the scroll history so the terminal can reclaim any bitmap
     * cache it allocated during the session. Called by the
     * compositor on shutdown right before exiting the alt screen. */
    QString collectGraphicsDestroy() const;

    /* Fold every image preview block currently in the history. The
     * compositor invokes this on shutdown so the cooked-mode
     * scrollback dump emits one metadata line per image instead of
     * stacking a kitty placement on top of the placeholder cells. */
    void foldAllImagePreviews();
    bool contains(const QTuiBlock *block) const;
    /* Every image block in history, by block index; unfold and scroll to one. */
    QList<QPair<int, QString>> figures() const;
    void                       revealBlock(int blockIndex);
    void                       setImageByteLimit(qint64 bytes) { imageByteLimit_ = bytes; }

private:
    void enforceImageLimits();

    struct ToolGroup
    {
        int     count   = 1;
        int     shell   = 0;
        int     reads   = 0;
        int     updates = 0;
        int     images  = 0;
        QString poll;
        bool    open = false;
        QString issue;
        bool    failed   = false;
        int     files    = 0;
        int     diffAdds = 0;
        int     diffDels = 0;
        QString label(int width) const;
    };
    ToolGroup groupAt(int index) const;
    ToolGroup diffGroupAt(int index) const;
    QString   copyFocused(bool markdown) const;
    int       layoutBlocks(int width, int height);
    struct DisplayBlock
    {
        int       rows = 0;
        ToolGroup group;
    };
    std::vector<DisplayBlock> display_;
    ToolGroup                 focusedGroup() const;
    int                       anchorRow_   = -1;
    bool                      toolDetails_ = false;

    std::vector<std::unique_ptr<QTuiBlock>> blocks;
    qint64                                  imageByteLimit_    = 512 * 1024 * 1024;
    bool                                    pendingImageFolds_ = false;
    QString                                 partialLine; /* Current incomplete line */
    LineStyle                               partialStyle      = Normal;
    int                                     scrollOffset      = 0; /* 0 = at bottom */
    int                                     maxScrollOffset_  = 0;
    int                                     lastTotalVisible_ = 0;
    bool                                    hasRendered_      = false;
    int                                     focusedBlockIdx_  = -1; /* -1 = none */

    /* Cached during the previous render() call: per-screen-row block
     * index, indexed by `screenRow - lastRenderStartRow_`. Lets a hit
     * test convert a mouse click back to a block without re-doing the
     * scroll math. */
    std::vector<int> rowToBlock_;
    /* Parallel to rowToBlock_: the row's index within its owning block,
     * so a selection can address block-local visual rows. */
    std::vector<int> rowToRowInBlock_;
    int              lastRenderStartRow_ = 0;
    int              lastRenderHeight_   = 0;
    int              lastRenderWidth_    = 0; /* contentWidth of last paint */

    /* Visible-block snapshot rebuilt by every render() call; consumed
     * by collectGraphicsLayer(). Each entry pins the block pointer
     * (non-owning, lifetime tracked by `blocks`), the 1-based screen
     * row of its first visible viewport row, the drawable cell width
     * passed to the block on that frame, and the row count actually
     * visible inside the viewport (less than rowCount when the block
     * straddles the viewport edge) so a graphical block can refuse
     * to paint past the scroll area. */
    struct VisibleGraphicsEntry
    {
        QTuiBlock *block;
        int        firstScreenRow;
        int        firstScreenCol;
        int        width;
        int        visibleRows;
    };
    std::vector<VisibleGraphicsEntry> visibleGraphicsEntries_;

    /* Pointers visible during the most recent collectGraphicsLayer()
     * call; diffed against the next frame so blocks that scrolled
     * out can emit their clear-placement escape. Cleared when blocks
     * are erased from the history (MAX_BLOCKS overflow, clear()) so
     * dangling pointers never reach a future emit. */
    std::vector<QTuiBlock *> previousVisibleBlocks_;
};

#endif // QTUISCROLLVIEW_H
