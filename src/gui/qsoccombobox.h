// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#ifndef QSOCCOMBOBOX_H
#define QSOCCOMBOBOX_H

#include <functional>
#include <utility>
#include <QComboBox>
#include <QStyledItemDelegate>

/* A non-editable combo otherwise keeps its first row for an unknown value. */
inline void qsocSetComboValue(QComboBox *combo, const QString &value)
{
    int row = combo->findText(value);
    if (row < 0 && !combo->isEditable()) {
        row = combo->count();
        combo->addItem(value);
    }
    combo->setCurrentIndex(row);
    if (row < 0)
        combo->setEditText(value);
}

class QSocComboDelegate final : public QStyledItemDelegate
{
public:
    using Options = std::function<QStringList(const QModelIndex &)>;

    QSocComboDelegate(Options options, QObject *parent)
        : QStyledItemDelegate(parent)
        , optionsForIndex(std::move(options))
    {}

    QSocComboDelegate(QStringList items, bool editable, QObject *parent)
        : QSocComboDelegate([items = std::move(items)](const QModelIndex &) { return items; }, parent)
    {
        allowCustom = editable;
    }

    QWidget *createEditor(
        QWidget *parent, const QStyleOptionViewItem &, const QModelIndex &index) const override
    {
        auto *combo = new QComboBox(parent);
        combo->setEditable(allowCustom);
        combo->addItems(optionsForIndex(index));
        return combo;
    }

    void setEditorData(QWidget *editor, const QModelIndex &index) const override
    {
        if (auto *combo = qobject_cast<QComboBox *>(editor))
            qsocSetComboValue(combo, index.data(Qt::EditRole).toString());
    }

    void setModelData(
        QWidget *editor, QAbstractItemModel *model, const QModelIndex &index) const override
    {
        if (auto *combo = qobject_cast<QComboBox *>(editor))
            model->setData(index, combo->currentText().trimmed(), Qt::EditRole);
    }

private:
    Options optionsForIndex;
    bool    allowCustom = true;
};

#endif // QSOCCOMBOBOX_H
