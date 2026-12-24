// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#ifndef QTUICOMPLETIONPOPUP_H
#define QTUICOMPLETIONPOPUP_H

#include "tui/qtuiwidget.h"

#include <QRect>
#include <QString>
#include <QStringList>

/* The highlighted row supplies both the preview and the value accepted by Tab. */
class QTuiCompletionPopup : public QTuiWidget
{
public:
    static constexpr int MAX_VISIBLE_ITEMS = 8;

    int  lineCount() const override;
    void render(QTuiScreen &screen, int startY, int width) override;

    void setMaxHeight(int rows);
    void setVisible(bool visible);
    bool isVisible() const { return visible; }

    void setItems(
        const QStringList &items, const QString &typed = {}, const QStringList &values = {});
    QString replacement() const;
    QString preview() const;

    /* Optional dim suffix shown after each item (e.g. argument hints).
     * Length must match items; selection still returns the item text. */
    void setHints(const QStringList &hints);

    void setHighlight(int index);
    void setSubmitOnEnter(bool enabled) { submitOnEnter = enabled; }
    bool submitsOnEnter() const { return submitOnEnter; }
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
    QStringList values;
    QString     typed;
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
