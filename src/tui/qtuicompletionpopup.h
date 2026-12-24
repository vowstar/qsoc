// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#ifndef QTUICOMPLETIONPOPUP_H
#define QTUICOMPLETIONPOPUP_H

#include "tui/qtuiwidget.h"

#include <QRect>
#include <QString>
#include <QStringList>

/**
 * @brief Inline completion popup widget rendered just above the status bar.
 * @details Used for '@file' suggestion during live-as-you-type completion.
 *          Unlike QTuiMenu, this is a render-only widget controlled by the
 *          REPL — no blocking exec loop. The REPL updates items/highlight
 *          and the compositor picks it up on the next render tick.
 */
class QTuiCompletionPopup : public QTuiWidget
{
public:
    static constexpr int MAX_VISIBLE_ITEMS = 8;

    int  lineCount() const override;
    void render(QTuiScreen &screen, int startY, int width) override;

    void setMaxHeight(int rows);
    void setVisible(bool visible);
    bool isVisible() const { return visible; }

    void               setItems(const QStringList &items);
    const QStringList &getItems() const { return items; }

    /* Optional dim suffix shown after each item (e.g. argument hints).
     * Length must match items; selection still returns the item text. */
    void setHints(const QStringList &hints);

    void setHighlight(int index);
    void setSubmitOnEnter(bool enabled) { submitOnEnter = enabled; }
    int  indexAt(int column, int row) const;
    int  getHighlight() const { return highlight; }

    /* Wrapping navigation: delta=+1 next, delta=-1 prev */
    void moveHighlight(int delta);

    void setTitle(const QString &title) { this->title = title; }

    void setColorEnabled(bool enabled) { colorEnabled = enabled; }

private:
    bool        visible      = false;
    bool        colorEnabled = true;
    QStringList items;
    QStringList hints;
    bool        submitOnEnter = false;
    QRect       itemBounds;
    int         highlight = 0;
    int         viewStart = 0;
    int         maxRows   = MAX_VISIBLE_ITEMS + 2;
    int         itemLimit = MAX_VISIBLE_ITEMS;
    QString     title     = QStringLiteral("@file");

    /* Keep highlighted item within the visible viewport */
    void adjustViewport();
};

#endif // QTUICOMPLETIONPOPUP_H
