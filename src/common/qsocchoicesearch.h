// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#ifndef QSOCCHOICESEARCH_H
#define QSOCCHOICESEARCH_H

#include <QStringList>

namespace QSocChoiceSearch {
struct Matches
{
    QList<int> indices;
    bool       suggested = false;
};

Matches match(const QString &query, const QStringList &labels, const QStringList &aliases = {});

/* Case-folded inputs. Returns -1 when the edit is too large to suggest. */
int typoDistance(const QString &query, const QString &candidate);
} // namespace QSocChoiceSearch

#endif // QSOCCHOICESEARCH_H
