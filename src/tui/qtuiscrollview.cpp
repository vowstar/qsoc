// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "tui/qtuiscrollview.h"

#include "tui/qtuicodeblock.h"
#include "tui/qtuidiffblock.h"
#include "tui/qtuiimagepreviewblock.h"
#include "tui/qtuitoolblock.h"
#include "tui/qtuiwidget.h"

#include <QSet>

#include <numeric>
#include <utility>

namespace {

/* Visual-width-aware soft wrap. Breaks preferentially on spaces, falls
 * back to hard breaks for tokens wider than the available width.
 *
 * continuationPrefix: prepended to every emitted chunk except the first,
 * and counted against that chunk's width budget. Used by diff rendering
 * to keep continuation rows aligned under the +/- marker column so a
 * wrapped add/del line still reads as a single visual block. */
QList<QString> softWrap(const QString &text, int maxWidth, const QString &continuationPrefix)
{
    QList<QString> out;
    if (maxWidth <= 0) {
        out.append(text);
        return out;
    }
    const int prefixWidth = QTuiText::visualWidth(continuationPrefix);
    auto      finalize    = [&](const QString &chunk) {
        out.append(out.isEmpty() ? chunk : continuationPrefix + chunk);
    };
    auto budget = [&]() {
        if (out.isEmpty()) {
            return maxWidth;
        }
        return qMax(1, maxWidth - prefixWidth);
    };

    QString current;
    int     currentWidth = 0;
    int     lastBreak    = -1;
    for (const char32_t character : text.toUcs4()) {
        const int chWid = QTuiText::isWideChar(character) ? 2 : 1;
        if (currentWidth + chWid > budget() && !current.isEmpty()) {
            if (lastBreak > 0) {
                QString head = current.left(lastBreak);
                QString tail = current.mid(lastBreak + 1);
                finalize(head);
                current      = tail;
                currentWidth = QTuiText::visualWidth(tail);
                lastBreak    = -1;
            } else {
                finalize(current);
                current.clear();
                currentWidth = 0;
                lastBreak    = -1;
            }
        }
        if (character == U' ') {
            lastBreak = current.size();
        }
        current.append(QString::fromUcs4(&character, 1));
        currentWidth += chWid;
    }
    if (!current.isEmpty() || out.isEmpty()) {
        finalize(current);
    }
    return out;
}

QList<QList<QTuiStyledRun>> wrapStyledRuns(const QList<QTuiStyledRun> &runs, int maxWidth)
{
    QList<QList<QTuiStyledRun>> out;
    if (runs.isEmpty()) {
        return out;
    }
    if (maxWidth <= 0) {
        out.append(runs);
        return out;
    }
    struct CharCell
    {
        char32_t character;
        int      runIdx;
        int      width;
    };
    QList<CharCell> cells;
    cells.reserve(256);
    for (int idx = 0; idx < runs.size(); ++idx) {
        for (const char32_t character : runs[idx].text.toUcs4()) {
            const int chW = QTuiText::isWideChar(character) ? 2 : 1;
            cells.append({.character = character, .runIdx = idx, .width = chW});
        }
    }
    if (cells.isEmpty()) {
        out.append(runs);
        return out;
    }
    auto regroup = [&](int begin, int end) -> QList<QTuiStyledRun> {
        QList<QTuiStyledRun> rowRuns;
        if (begin >= end) {
            return rowRuns;
        }
        int           current = cells[begin].runIdx;
        QTuiStyledRun proto   = runs[current];
        proto.text.clear();
        for (int idx = begin; idx < end; ++idx) {
            if (cells[idx].runIdx != current) {
                if (!proto.text.isEmpty()) {
                    rowRuns.append(proto);
                }
                current    = cells[idx].runIdx;
                proto      = runs[current];
                proto.text = QString();
            }
            proto.text.append(QString::fromUcs4(&cells[idx].character, 1));
        }
        if (!proto.text.isEmpty()) {
            rowRuns.append(proto);
        }
        return rowRuns;
    };
    int rowStart  = 0;
    int rowWidth  = 0;
    int lastSpace = -1;
    for (int idx = 0; idx < cells.size(); ++idx) {
        const auto &cell = cells[idx];
        if (rowWidth + cell.width > maxWidth && idx > rowStart) {
            const int breakAt = (lastSpace > rowStart) ? lastSpace : idx;
            out.append(regroup(rowStart, breakAt));
            const int next = (lastSpace > rowStart) ? (breakAt + 1) : breakAt;
            rowStart       = next;
            rowWidth       = 0;
            lastSpace      = -1;
            for (int back = rowStart; back < idx; ++back) {
                rowWidth += cells[back].width;
            }
        }
        if (cell.character == U' ') {
            lastSpace = idx;
        }
        rowWidth += cell.width;
    }
    if (rowStart < cells.size()) {
        out.append(regroup(rowStart, cells.size()));
    }
    if (out.isEmpty()) {
        out.append(QList<QTuiStyledRun>{});
    }
    return out;
}

/* Block adapter: a single source line of plain text with a LineStyle.
 * Wraps via softWrap and paints with putString so existing diff/dim/
 * bold semantics remain bit-identical to the pre-block scrollview. */
class PlainLineBlock : public QTuiBlock
{
public:
    PlainLineBlock(QString text, QTuiScrollView::LineStyle style)
        : sourceText(std::move(text))
        , style(style)
    {}

    void layout(int width) override
    {
        if (!layoutDirty && layoutWidth == width) {
            return;
        }
        layoutWidth = width;
        layoutDirty = false;
        wrapped.clear();
        if (sourceText.isEmpty()) {
            wrapped.append(QString());
            return;
        }
        wrapped = softWrap(sourceText, width, continuationPrefix());
    }

    int rowCount() const override { return static_cast<int>(wrapped.size()); }

    void paintRow(
        QTuiScreen &screen,
        int         screenRow,
        int         viewportRow,
        int         xOffset,
        int         width,
        bool        focused,
        bool        selected) const override
    {
        Q_UNUSED(xOffset);
        Q_UNUSED(width);
        Q_UNUSED(focused);
        Q_UNUSED(selected);
        if (viewportRow < 0 || viewportRow >= wrapped.size()) {
            return;
        }
        bool isDim  = (style == QTuiScrollView::Dim) || (style == QTuiScrollView::DiffContext);
        bool isBold = (style == QTuiScrollView::Bold) || (style == QTuiScrollView::DiffHunk);
        QTuiFgColor fgColor = QTuiFgColor::Default;
        switch (style) {
        case QTuiScrollView::DiffAdd:
            fgColor = QTuiFgColor::Green;
            break;
        case QTuiScrollView::DiffDel:
            fgColor = QTuiFgColor::Red;
            break;
        case QTuiScrollView::DiffHunk:
            fgColor = QTuiFgColor::Yellow;
            break;
        default:
            break;
        }
        screen.putString(0, screenRow, wrapped[viewportRow], isBold, isDim, false, fgColor);
    }

    QString toPlainText() const override { return sourceText; }

private:
    QString continuationPrefix() const
    {
        switch (style) {
        case QTuiScrollView::DiffAdd:
        case QTuiScrollView::DiffDel:
        case QTuiScrollView::DiffContext:
            return QStringLiteral(" ");
        default:
            return {};
        }
    }

    QString                   sourceText;
    QTuiScrollView::LineStyle style;
    QList<QString>            wrapped;
};

/* Block adapter: a single source line of styled runs (markdown
 * inline output, status-line snippets, etc.). */
class StyledLineBlock : public QTuiBlock
{
public:
    explicit StyledLineBlock(QList<QTuiStyledRun> runs)
        : sourceRuns(std::move(runs))
    {}

    void layout(int width) override
    {
        if (!layoutDirty && layoutWidth == width) {
            return;
        }
        layoutWidth = width;
        layoutDirty = false;
        wrapped     = wrapStyledRuns(sourceRuns, width);
        if (wrapped.isEmpty()) {
            wrapped.append(QList<QTuiStyledRun>{});
        }
    }

    int rowCount() const override { return static_cast<int>(wrapped.size()); }

    void paintRow(
        QTuiScreen &screen,
        int         screenRow,
        int         viewportRow,
        int         xOffset,
        int         width,
        bool        focused,
        bool        selected) const override
    {
        Q_UNUSED(xOffset);
        Q_UNUSED(focused);
        Q_UNUSED(selected);
        if (viewportRow < 0 || viewportRow >= wrapped.size()) {
            return;
        }
        int col = 0;
        for (const QTuiStyledRun &run : wrapped[viewportRow]) {
            for (const char32_t character : run.text.toUcs4()) {
                if (col + (QTuiText::isWideChar(character) ? 2 : 1) > width) {
                    return;
                }
                QTuiCell &cell = screen.at(col, screenRow);
                cell.setScalar(character);
                cell.bold       = run.bold;
                cell.italic     = run.italic;
                cell.dim        = run.dim;
                cell.underline  = run.underline;
                cell.inverted   = false;
                cell.fgColor    = run.fg;
                cell.bgColor    = run.bg;
                cell.hyperlink  = run.hyperlink;
                cell.decorative = run.decorative;
                col += QTuiText::isWideChar(character) ? 2 : 1;
            }
        }
    }

    QString toPlainText() const override
    {
        QString out;
        for (const QTuiStyledRun &run : sourceRuns) {
            out += run.text;
        }
        return out;
    }

private:
    QList<QTuiStyledRun>        sourceRuns;
    QList<QList<QTuiStyledRun>> wrapped;
};

} // namespace

void QTuiScrollView::appendLine(const QString &text, LineStyle style)
{
    blocks.push_back(std::make_unique<PlainLineBlock>(text, style));
    while (static_cast<int>(blocks.size()) > MAX_BLOCKS) {
        blocks.erase(blocks.begin());
        display_.clear();
        previousVisibleBlocks_.clear();
        if (scrollOffset > 0) {
            scrollOffset--;
        }
    }
}

void QTuiScrollView::appendStyledLine(const QList<QTuiStyledRun> &runs)
{
    blocks.push_back(std::make_unique<StyledLineBlock>(runs));
    while (static_cast<int>(blocks.size()) > MAX_BLOCKS) {
        blocks.erase(blocks.begin());
        display_.clear();
        previousVisibleBlocks_.clear();
        if (scrollOffset > 0) {
            scrollOffset--;
        }
    }
}

void QTuiScrollView::replaceLastStyledLine(const QList<QTuiStyledRun> &runs)
{
    if (blocks.empty()) {
        appendStyledLine(runs);
        return;
    }
    blocks.back() = std::make_unique<StyledLineBlock>(runs);
}

void QTuiScrollView::enforceImageLimits()
{
    qint64 total       = 0;
    bool   havePreview = false;
    pendingImageFolds_ = !isAtBottom();
    for (auto it = blocks.crbegin(); it != blocks.crend(); ++it) {
        auto *image = dynamic_cast<QTuiImagePreviewBlock *>(it->get());
        if (image == nullptr)
            continue;
        total += image->imageByteSize();
        if (total > imageByteLimit_ && image->imageByteSize() > 0) {
            total -= image->imageByteSize();
            image->releaseImageBytes();
        }
        if (pendingImageFolds_ || image->isFolded())
            continue;
        if (havePreview && !image->userExpanded())
            image->setFolded(true);
        havePreview = true;
    }
}

void QTuiScrollView::appendBlock(std::unique_ptr<QTuiBlock> block)
{
    if (block == nullptr) {
        return;
    }

    if (toolDetails_) {
        if (auto *tool = dynamic_cast<QTuiToolBlock *>(block.get())) {
            tool->setGroupOpen(true);
            tool->setDetailsVisible(true);
        }
    }
    const bool isImage = dynamic_cast<QTuiImagePreviewBlock *>(block.get()) != nullptr;
    blocks.push_back(std::move(block));
    if (isImage)
        enforceImageLimits();
    while (static_cast<int>(blocks.size()) > MAX_BLOCKS) {
        blocks.erase(blocks.begin());
        display_.clear();
        previousVisibleBlocks_.clear();
        if (scrollOffset > 0) {
            scrollOffset--;
        }
    }
}

void QTuiScrollView::appendPartial(const QString &text, LineStyle style)
{
    /* Style transition mid-stream: lock down the prior fragment under
     * its original style first so a follow-up render does not
     * retroactively recolor unfinished prose. */
    if (style != partialStyle && !partialLine.isEmpty()) {
        appendLine(partialLine, partialStyle);
        partialLine.clear();
    }
    partialStyle = style;
    partialLine += text;

    while (true) {
        int idx = partialLine.indexOf('\n');
        if (idx < 0) {
            break;
        }
        appendLine(partialLine.left(idx), partialStyle);
        partialLine = partialLine.mid(idx + 1);
    }
}

QString QTuiScrollView::ToolGroup::label(int width) const
{
    if (images == count)
        return (open ? QStringLiteral("▾ %1 images") : QStringLiteral("▸ %1 images")).arg(count);
    if (files) {
        const QString prefix    = (open ? QStringLiteral("▾ ") : QStringLiteral("▸ "))
                                  + QString::number(files);
        const QString counts    = QStringLiteral(" +%1 −%2").arg(diffAdds).arg(diffDels);
        const QString noun      = files == 1 ? QStringLiteral(" file") : QStringLiteral(" files");
        const QString labelText = prefix + noun + QStringLiteral(" changed") + counts;
        if (labelText.size() <= width)
            return labelText;
        return prefix + (prefix.size() + noun.size() + counts.size() <= width ? noun : QString())
               + counts;
    }
    if (!poll.isEmpty())
        return (open ? QStringLiteral("▾ ") : QStringLiteral("▸ ")) + poll
               + QStringLiteral(" ×%1").arg(count);
    if (!issue.isEmpty())
        return (open ? QStringLiteral("▾ ") : QStringLiteral("▸ "))
               + (failed ? QStringLiteral("✗ failed ×%1 · ")
                         : QStringLiteral("! Check output ×%1 · "))
                     .arg(count)
               + issue;
    const int calls = count - images;
    QString   text  = (open ? QStringLiteral("▾ ") : QStringLiteral("▸ "))
                      + (calls == 1 ? QStringLiteral("1 tool call")
                                    : QStringLiteral("%1 tool calls").arg(calls));
    if (images)
        text += images == 1 ? QStringLiteral(" · 1 image")
                            : QStringLiteral(" · %1 images").arg(images);
    if (shell)
        text += QStringLiteral(" · %1 bash").arg(shell);
    if (reads)
        text += reads == 1 ? QStringLiteral(" · 1 read") : QStringLiteral(" · %1 reads").arg(reads);
    if (updates)
        text += updates == 1 ? QStringLiteral(" · 1 update")
                             : QStringLiteral(" · %1 updates").arg(updates);
    const int searches = calls - shell - reads - updates;
    if (searches)
        text += searches == 1 ? QStringLiteral(" · 1 search")
                              : QStringLiteral(" · %1 searches").arg(searches);
    return text;
}

QTuiScrollView::ToolGroup QTuiScrollView::diffGroupAt(int index) const
{
    ToolGroup     group;
    QSet<QString> paths;
    for (int i = index; i < static_cast<int>(blocks.size()); ++i) {
        const auto *diff = dynamic_cast<const QTuiDiffBlock *>(blocks[i].get());
        if (!diff)
            break;
        group.count = i - index + 1;
        group.diffAdds += diff->additions();
        group.diffDels += diff->deletions();
        group.open = group.open || diff->groupOpen();
        paths.insert(diff->path());
    }
    group.files = static_cast<int>(paths.size());
    return group;
}

QTuiScrollView::ToolGroup QTuiScrollView::groupAt(int index) const
{
    if (dynamic_cast<const QTuiDiffBlock *>(blocks[index].get()))
        return diffGroupAt(index);
    ToolGroup   group;
    const auto *first = dynamic_cast<const QTuiToolBlock *>(blocks[index].get());
    for (int i = index; i < static_cast<int>(blocks.size()); ++i) {
        if (auto *image = dynamic_cast<const QTuiImagePreviewBlock *>(blocks[i].get())) {
            if (!image->groupable() || !group.issue.isEmpty() || !group.poll.isEmpty())
                break;
            ++group.images;
            group.count = i - index + 1;
            group.open  = group.open || image->groupOpen();
            continue;
        }
        const auto *tool = dynamic_cast<const QTuiToolBlock *>(blocks[i].get());
        if (!tool)
            break;
        const auto issue = tool->issueSummary();
        if (issue.isEmpty() && tool->activity() == QTuiToolBlock::Activity::Other)
            break;
        if (index == i) {
            group.poll   = tool->pollLabel();
            group.issue  = issue;
            group.failed = tool->resultStatus() == QTuiToolBlock::Status::Failure;
        } else if (
            issue != group.issue || group.poll != tool->pollLabel()
            || (!group.poll.isEmpty() && first && !tool->samePoll(*first))
            || group.failed != (tool->resultStatus() == QTuiToolBlock::Status::Failure)) {
            break;
        }
        group.count = i - index + 1;
        group.updates += tool->activity() == QTuiToolBlock::Activity::Update;
        group.shell += tool->activity() == QTuiToolBlock::Activity::Shell;
        group.reads += tool->activity() == QTuiToolBlock::Activity::Read;
        group.open = group.open || tool->groupOpen();
    }
    return group;
}

int QTuiScrollView::layoutBlocks(int width, int height)
{
    display_.assign(blocks.size(), {});
    int total = 0;
    for (int index = 0; index < static_cast<int>(blocks.size());) {
        const auto group = groupAt(index);
        if (group.count > 1) {
            display_[index].group = group;
            ++display_[index].rows;
            ++total;
        }
        if (group.count == 1 || group.open) {
            for (int i = index; i < index + group.count; ++i) {
                if (auto *image = dynamic_cast<QTuiImagePreviewBlock *>(blocks[i].get()))
                    image->layoutInViewport(width, height);
                else
                    blocks[i]->layout(width);
                display_[i].rows += blocks[i]->rowCount();
                total += blocks[i]->rowCount();
            }
        }
        index += group.count;
    }
    return total;
}

void QTuiScrollView::render(QTuiScreen &screen, int startRow, int height, int width)
{
    if (pendingImageFolds_ && isAtBottom())
        enforceImageLimits();
    int contentWidth = width - 1;
    if (contentWidth < 1) {
        contentWidth = width;
    }

    /* Keep the first visible block stable when tools above or below it regroup. */
    int    topRow = lastTotalVisible_ - scrollOffset - lastRenderHeight_;
    size_t first  = 0;
    if (scrollOffset > 0 && lastRenderWidth_ == contentWidth) {
        while (first < display_.size() && topRow >= display_[first].rows) {
            topRow -= display_[first].rows;
            ++first;
        }
    }
    const bool pinned       = scrollOffset > 0 && lastRenderWidth_ == contentWidth
                              && first < display_.size();
    int        totalVisible = layoutBlocks(contentWidth, height);

    /* Streaming partial line is treated as a virtual trailing block
     * for paint purposes. Avoids reallocating a real PlainLineBlock
     * on every keystroke when the line will get absorbed on \n. */
    QList<QString> partialRows;
    if (!partialLine.isEmpty()) {
        const QString contPrefix = (partialStyle == DiffAdd || partialStyle == DiffDel
                                    || partialStyle == DiffContext)
                                       ? QStringLiteral(" ")
                                       : QString();
        partialRows              = softWrap(partialLine, contentWidth, contPrefix);
        totalVisible += partialRows.size();
    }

    /* A non-zero offset means the user left the tail. Preserve the
     * visible rows when same-width content grows below them. Width changes
     * reflow the whole document, so only clamp those to the new range. */
    if (anchorRow_ >= 0 && focusedBlockIdx_ >= 0
        && focusedBlockIdx_ < static_cast<int>(blocks.size())) {
        const int top = std::accumulate(
            display_.begin(),
            display_.begin() + focusedBlockIdx_,
            0,
            [](int sum, const DisplayBlock &item) { return sum + item.rows; });
        scrollOffset = totalVisible - top - height + anchorRow_;
    } else if (pinned) {
        while (first > 0 && !display_[first].rows)
            --first;
        const int top = std::accumulate(
            display_.begin(), display_.begin() + first, 0, [](int sum, const DisplayBlock &item) {
                return sum + item.rows;
            });
        scrollOffset = totalVisible - top - qBound(0, topRow, qMax(0, display_[first].rows - 1))
                       - height;
    } else if (
        hasRendered_ && scrollOffset > 0 && lastRenderWidth_ == contentWidth
        && totalVisible > lastTotalVisible_) {
        scrollOffset += totalVisible - lastTotalVisible_;
    }
    anchorRow_       = -1;
    maxScrollOffset_ = qMax(0, totalVisible - qMax(0, height));
    scrollOffset     = qBound(0, scrollOffset, maxScrollOffset_);

    const int viewBottom = totalVisible - scrollOffset;
    const int viewTop    = viewBottom - height;

    hasRendered_        = true;
    lastTotalVisible_   = totalVisible;
    lastRenderStartRow_ = startRow;
    lastRenderHeight_   = height;
    lastRenderWidth_    = contentWidth;
    rowToBlock_.assign(static_cast<std::size_t>(qMax(0, height)), -1);
    rowToRowInBlock_.assign(static_cast<std::size_t>(qMax(0, height)), -1);
    visibleGraphicsEntries_.clear();

    /* Walk blocks once, mapping viewport rows to (block, rowInBlock).
     * Records each painted screen row's owning block index so a later
     * mouse hit test can resolve a click back to a block. */
    int globalRow = 0;
    int blockIdx  = 0;
    for (const auto &block : blocks) {
        const int rows = display_[blockIdx].rows;
        if (!rows || globalRow + rows <= viewTop) {
            globalRow += rows;
            ++blockIdx;
            continue;
        }
        if (globalRow >= viewBottom) {
            ++blockIdx;
            break;
        }
        /* Record the first visible screen row of this block plus the
         * count of rows actually visible so the graphics-layer pass
         * can refuse to paint past the viewport. `firstScreenRow`
         * is 1-based to match CSI cursor-position. */
        {
            const int blockTopGRow      = qMax(globalRow, viewTop);
            const int blockBottomGRow   = qMin(globalRow + rows, viewBottom);
            const int firstScreenRowOne = (startRow + (blockTopGRow - viewTop)) + 1;
            const int visible           = qMax(0, blockBottomGRow - blockTopGRow);
            block->setVisibleWindow(blockTopGRow - globalRow, visible);
            visibleGraphicsEntries_.push_back(
                VisibleGraphicsEntry{
                    block.get(), firstScreenRowOne, /*col=*/1, contentWidth, visible});
        }
        const bool  focused = (blockIdx == focusedBlockIdx_);
        const auto &group   = display_[blockIdx].group;
        const bool  header  = group.count > 1;
        for (int rowInBlock = 0; rowInBlock < rows; ++rowInBlock) {
            const int gRow = globalRow + rowInBlock;
            if (gRow < viewTop || gRow >= viewBottom) {
                continue;
            }
            const int screenY  = startRow + (gRow - viewTop);
            const int rowLocal = screenY - lastRenderStartRow_;
            if (rowLocal >= 0 && rowLocal < static_cast<int>(rowToBlock_.size())) {
                rowToBlock_[rowLocal]      = blockIdx;
                rowToRowInBlock_[rowLocal] = rowInBlock;
            }
            if (header && rowInBlock == 0)
                screen.putString(
                    0,
                    screenY,
                    group.label(contentWidth).left(contentWidth),
                    false,
                    group.issue.isEmpty(),
                    false,
                    group.issue.isEmpty()
                        ? QTuiFgColor::Cyan
                        : (group.failed ? QTuiFgColor::Red : QTuiFgColor::Yellow));
            else
                block->paintRow(
                    screen, screenY, rowInBlock - int(header), 0, contentWidth, focused, false);
            if (focused) {
                /* Subtle bg tint across the painted row so the focused
                 * block stands out without overdrawing block content.
                 * Cells with an explicit non-default bg keep theirs. */
                for (int col = 0; col < contentWidth; ++col) {
                    QTuiCell &cell = screen.at(col, screenY);
                    if (cell.bgColor == BG_DEFAULT && cell.bgRgb == 0) {
                        cell.bgColor = 235; /* dark gray */
                    }
                }
            }
        }
        globalRow += rows;
        ++blockIdx;
    }

    /* Paint any partial-line rows after the blocks. */
    for (int idx = 0; idx < partialRows.size(); ++idx) {
        const int gRow = globalRow + idx;
        if (gRow < viewTop || gRow >= viewBottom) {
            continue;
        }
        const int   screenY = startRow + (gRow - viewTop);
        bool        isDim   = (partialStyle == Dim) || (partialStyle == DiffContext);
        bool        isBold  = (partialStyle == Bold) || (partialStyle == DiffHunk);
        QTuiFgColor fgColor = QTuiFgColor::Default;
        switch (partialStyle) {
        case DiffAdd:
            fgColor = QTuiFgColor::Green;
            break;
        case DiffDel:
            fgColor = QTuiFgColor::Red;
            break;
        case DiffHunk:
            fgColor = QTuiFgColor::Yellow;
            break;
        default:
            break;
        }
        screen.putString(0, screenY, partialRows[idx], isBold, isDim, false, fgColor);
    }

    /* Vertical scrollbar on the rightmost column. The track always
     * shows as a dim │ so the right edge of the scroll area is a
     * visible border, even when content fits the viewport. When the
     * content overflows, an opaque █ thumb segment indicates scroll
     * position over the track. */
    if (width > 1) {
        const int   scrollCol = width - 1;
        const QChar trackChar(0x2502); /* │ */
        const QChar thumbChar(0x2588); /* █ */
        auto markDecorative = [&](int rowY) { screen.at(scrollCol, rowY).decorative = true; };
        if (totalVisible <= height || height <= 0) {
            for (int row = 0; row < height; ++row) {
                screen.putChar(scrollCol, startRow + row, trackChar, false, true);
                markDecorative(startRow + row);
            }
        } else {
            int       thumbSize   = qBound(1, height * height / totalVisible, height);
            const int scrollRange = totalVisible - height;
            const int clampedOff  = qBound(0, scrollOffset, scrollRange);
            const int currentPos  = scrollRange - clampedOff;
            const int thumbTop
                = qBound(0, currentPos * (height - thumbSize) / scrollRange, height - thumbSize);
            const int thumbBottom = thumbTop + thumbSize;
            for (int row = 0; row < height; ++row) {
                const bool  inThumb   = (row >= thumbTop && row < thumbBottom);
                const QChar character = inThumb ? thumbChar : trackChar;
                /* Track is dim, thumb is bold (not dim) to stand out. */
                screen.putChar(
                    scrollCol,
                    startRow + row,
                    character,
                    /*bold=*/inThumb,
                    /*dim=*/!inThumb);
                markDecorative(startRow + row);
            }
        }
    }
}

void QTuiScrollView::setFocusedBlockIdx(int idx)
{
    if (idx < -1 || idx >= static_cast<int>(blocks.size())) {
        focusedBlockIdx_ = -1;
        return;
    }
    focusedBlockIdx_ = idx;
}

int QTuiScrollView::blockAtScreenRow(int screenRow) const
{
    const int local = screenRow - lastRenderStartRow_;
    if (local < 0 || local >= static_cast<int>(rowToBlock_.size())) {
        return -1;
    }
    return rowToBlock_[local];
}

QTuiScrollView::ScreenRowMap QTuiScrollView::mapScreenToBlock(int screenRow) const
{
    const int local = screenRow - lastRenderStartRow_;
    if (local < 0 || local >= static_cast<int>(rowToBlock_.size())) {
        return {};
    }
    return {.blockIdx = rowToBlock_[local], .rowInBlock = rowToRowInBlock_[local]};
}

QString QTuiScrollView::blockSelectedLogicalText(
    int blockIdx, int rowStartInBlock, int colStart, int rowEndInBlock, int colEnd) const
{
    if (blockIdx < 0 || blockIdx >= static_cast<int>(blocks.size())) {
        return {};
    }
    if (blockIdx < static_cast<int>(display_.size()) && display_[blockIdx].group.files) {
        if (!display_[blockIdx].group.open || rowEndInBlock == 0)
            return {};
        rowStartInBlock = qMax(0, rowStartInBlock - 1);
        --rowEndInBlock;
    }
    return blocks[blockIdx]->selectedLogicalText(rowStartInBlock, colStart, rowEndInBlock, colEnd);
}

QTuiScrollView::ToolGroup QTuiScrollView::focusedGroup() const
{
    if (focusedBlockIdx_ < 0 || focusedBlockIdx_ >= static_cast<int>(display_.size()))
        return {};
    return display_[focusedBlockIdx_].group;
}

QString QTuiScrollView::copyFocused(bool markdown) const
{
    if (focusedBlockIdx_ < 0 || focusedBlockIdx_ >= static_cast<int>(blocks.size()))
        return {};
    const auto group = focusedGroup();
    const int  count = group.open ? 1 : group.count;
    QString    result;
    for (int i = 0; i < count; ++i) {
        const auto &block = blocks[focusedBlockIdx_ + i];
        result += markdown ? block->toMarkdown() : block->toPlainText();
    }
    return result;
}

QString QTuiScrollView::copyFocusedAsMarkdown() const
{
    return copyFocused(true);
}

QString QTuiScrollView::copyFocusedAsPlainText() const
{
    return copyFocused(false);
}

void QTuiScrollView::toggleToolDetails()
{
    if (focusedBlockIdx_ < 0) {
        for (int i = static_cast<int>(display_.size()) - 1; i >= 0; --i) {
            if (display_[i].rows && dynamic_cast<QTuiToolBlock *>(blocks[i].get())) {
                setFocusedBlockIdx(i);
                break;
            }
        }
    }
    toggleFocusedFold();
}

void QTuiScrollView::setToolDetailsVisible(bool visible)
{
    toolDetails_ = visible;
    for (const auto &block : blocks) {
        if (auto *tool = dynamic_cast<QTuiToolBlock *>(block.get())) {
            tool->setGroupOpen(visible);
            tool->setDetailsVisible(visible);
        }
    }
    setFocusedBlockIdx(-1);
}

void QTuiScrollView::toggleFocusedFold(bool groupHeader)
{
    if (focusedBlockIdx_ < 0 || focusedBlockIdx_ >= static_cast<int>(blocks.size())) {
        return;
    }
    auto &block = blocks[focusedBlockIdx_];
    if (!block->isFoldable()) {
        return;
    }
    const auto group = focusedGroup();
    if (groupHeader && group.count > 1) {
        for (int i = 0; i < group.count; ++i) {
            auto *member = blocks[focusedBlockIdx_ + i].get();
            if (auto *image = dynamic_cast<QTuiImagePreviewBlock *>(member))
                image->setGroupOpen(!group.open && i == 0);
            else if (group.files)
                static_cast<QTuiDiffBlock *>(member)->setGroupOpen(!group.open && i == 0);
            else
                static_cast<QTuiToolBlock *>(member)->setGroupOpen(!group.open && i == 0);
        }
        const auto row = std::find(rowToBlock_.begin(), rowToBlock_.end(), focusedBlockIdx_);
        anchorRow_     = row == rowToBlock_.end() ? 0 : static_cast<int>(row - rowToBlock_.begin());
        if (!group.open)
            anchorRow_ = qMin(anchorRow_, lastRenderHeight_ / 3);
        return;
    }
    if (auto *image = dynamic_cast<QTuiImagePreviewBlock *>(block.get())) {
        image->setUserExpanded(image->isFolded() || image->isCompactPreview());
        if (image->userExpanded())
            anchorRow_ = 0;
        return;
    }
    if (auto *diff = dynamic_cast<QTuiDiffBlock *>(block.get())) {
        if (!group.files)
            diff->setGroupOpen(diff->isFolded());
        anchorRow_ = 0;
    }
    block->setFolded(!block->isFolded());
}

void QTuiScrollView::scrollUp(int lines)
{
    if (lines <= 0 || scrollOffset >= maxScrollOffset_) {
        return;
    }
    scrollOffset += qMin(lines, maxScrollOffset_ - scrollOffset);
}

void QTuiScrollView::scrollDown(int lines)
{
    if (lines <= 0) {
        return;
    }
    scrollOffset = qMax(0, scrollOffset - lines);
}

void QTuiScrollView::scrollToBottom()
{
    scrollOffset = 0;
}

bool QTuiScrollView::isAtBottom() const
{
    return scrollOffset == 0;
}

QString QTuiScrollView::toPlainText() const
{
    QString result;
    for (const auto &block : blocks) {
        result += block->toPlainText();
        result += QLatin1Char('\n');
    }
    if (!partialLine.isEmpty()) {
        result += partialLine;
    }
    return result;
}

QString QTuiScrollView::toAnsi(int width)
{
    if (width <= 0) {
        return QString();
    }
    QString out;
    for (auto &block : blocks) {
        out.append(block->toAnsi(width));
    }
    if (!partialLine.isEmpty()) {
        out.append(partialLine);
        if (!partialLine.endsWith(QLatin1Char('\n'))) {
            out.append(QLatin1Char('\n'));
        }
    }
    return out;
}

QString QTuiScrollView::prepareGraphicsLayer(QTuiScreen &screen)
{
    QString out;
    for (auto it = previousVisibleBlocks_.begin(); it != previousVisibleBlocks_.end();) {
        QTuiBlock *block = *it;
        const auto entry = std::find_if(
            visibleGraphicsEntries_.begin(),
            visibleGraphicsEntries_.end(),
            [block](const auto &candidate) { return candidate.block == block; });
        const auto state = entry == visibleGraphicsEntries_.end() ? QTuiBlock::GraphicsState::Hidden
                                                                  : block->graphicsState(
                                                                        entry->firstScreenRow,
                                                                        entry->firstScreenCol,
                                                                        entry->width,
                                                                        entry->visibleRows);
        if (state == QTuiBlock::GraphicsState::Keep) {
            ++it;
            continue;
        }
        const QRect eraseRect = block->graphicsEraseRect();
        screen.invalidateRows(eraseRect.y(), eraseRect.height());
        out += block->emitGraphicsClear();
        it = previousVisibleBlocks_.erase(it);
    }
    return out;
}

QString QTuiScrollView::collectGraphicsLayer(const QVector<int> &writtenRows)
{
    QString                  out;
    std::vector<QTuiBlock *> activeBlocks;
    for (const auto &entry : visibleGraphicsEntries_) {
        if (entry.block->isFolded()) {
            continue;
        }
        const auto state = entry.block->graphicsState(
            entry.firstScreenRow, entry.firstScreenCol, entry.width, entry.visibleRows, writtenRows);
        if (state == QTuiBlock::GraphicsState::Hidden) {
            continue;
        }
        if (state == QTuiBlock::GraphicsState::Place) {
            /* Character writes have already erased inline pixels at this point. */
            if (!entry.block->graphicsEraseRect().isEmpty()) {
                out += entry.block->emitGraphicsClear();
            }
            const QString payload = entry.block->emitGraphicsLayer(
                entry.firstScreenRow, entry.firstScreenCol, entry.width, entry.visibleRows);
            if (payload.isEmpty()) {
                continue;
            }
            out += payload;
        }
        activeBlocks.push_back(entry.block);
    }
    for (QTuiBlock *prev : previousVisibleBlocks_) {
        if (std::find(activeBlocks.begin(), activeBlocks.end(), prev) == activeBlocks.end()) {
            out.prepend(prev->emitGraphicsClear());
        }
    }
    previousVisibleBlocks_ = std::move(activeBlocks);
    return out;
}

void QTuiScrollView::resetGraphicsState()
{
    for (const auto &block : blocks) {
        block->resetGraphicsState();
    }
    previousVisibleBlocks_.clear();
}

QString QTuiScrollView::collectGraphicsDestroy() const
{
    QString out;
    for (const auto &block : blocks) {
        if (block == nullptr) {
            continue;
        }
        out.append(block->emitGraphicsDestroy());
    }
    return out;
}

void QTuiScrollView::foldAllImagePreviews()
{
    for (auto &block : blocks) {
        if (dynamic_cast<QTuiImagePreviewBlock *>(block.get()) != nullptr) {
            block->setFolded(true);
        } else if (dynamic_cast<QTuiDiffBlock *>(block.get())) {
            block->setFolded(false);
        } else if (
            const auto *code = dynamic_cast<QTuiCodeBlock *>(block.get());
            code != nullptr && code->isSvg()) {
            /* The scrollback dump carries the source of a drawn figure. */
            block->setFolded(false);
        }
    }
}

QList<QPair<int, QString>> QTuiScrollView::figures() const
{
    QList<QPair<int, QString>> result;
    for (int index = 0; index < static_cast<int>(blocks.size()); ++index) {
        if (const auto *image = dynamic_cast<const QTuiImagePreviewBlock *>(blocks[index].get()))
            result.append({index, image->label()});
    }
    return result;
}

void QTuiScrollView::revealBlock(int blockIndex)
{
    if (blockIndex < 0 || blockIndex >= static_cast<int>(blocks.size()))
        return;
    if (auto *image = dynamic_cast<QTuiImagePreviewBlock *>(blocks[blockIndex].get()))
        image->setUserExpanded(true);
    else
        blocks[blockIndex]->setFolded(false);
    setFocusedBlockIdx(blockIndex);
    anchorRow_ = 0;
}

bool QTuiScrollView::contains(const QTuiBlock *block) const
{
    return std::any_of(blocks.cbegin(), blocks.cend(), [block](const auto &candidate) {
        return candidate.get() == block;
    });
}

void QTuiScrollView::clear(bool keepViewport)
{
    blocks.clear();
    pendingImageFolds_ = false;
    display_.clear();
    anchorRow_ = -1;
    partialLine.clear();
    if (!keepViewport) {
        scrollOffset      = 0;
        maxScrollOffset_  = 0;
        lastTotalVisible_ = 0;
        hasRendered_      = false;
    }
    focusedBlockIdx_ = -1;
    rowToBlock_.clear();
    rowToRowInBlock_.clear();
    previousVisibleBlocks_.clear();
    visibleGraphicsEntries_.clear();
}
