// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "common/qsocchoicesearch.h"
#include "common/qstaticstringweaver.h"

#include <algorithm>
#include <QRegularExpression>

namespace QSocChoiceSearch {
static int editLimit(qsizetype length)
{
    if (length < 3 || length > 64)
        return 0;
    return length == 3 ? 1 : 2;
}

int typoDistance(const QString &query, const QString &candidate)
{
    const int limit = editLimit(query.size());
    if (!limit || qAbs(query.size() - candidate.size()) > limit)
        return -1;
    const auto edits = QStaticStringWeaver::levenshteinDistance(query, candidate);
    return edits <= limit ? int(edits) : -1;
}

Matches match(const QString &query, const QStringList &labels, const QStringList &aliases)
{
    Matches       result;
    const QString needle = query.toCaseFolded();
    using Rank           = QPair<int, qsizetype>;
    const auto rank      = [&](const QString &field) -> Rank {
        const auto position = field.indexOf(needle, 0, Qt::CaseInsensitive);
        if (position < 0)
            return {3, 0};
        /* Extra characters are the edit distance for a literal substring. */
        const auto extra = field.size() - needle.size();
        return {position > 0 ? 2 : extra > 0 ? 1 : 0, extra};
    };
    QList<QPair<Rank, int>> literals;
    for (int i = 0; i < labels.size(); ++i) {
        if (needle.isEmpty()) {
            result.indices.append(i);
            continue;
        }
        const auto best = std::min(rank(labels[i]), rank(aliases.value(i)));
        if (best.first < 3)
            literals.append({best, i});
    }
    std::sort(literals.begin(), literals.end());
    for (const auto &entry : std::as_const(literals))
        result.indices.append(entry.second);
    if (!result.indices.isEmpty() || !editLimit(needle.size()))
        return result;

    static const QRegularExpression separator(QStringLiteral(R"([^\p{L}\p{N}]+)"));
    QList<QPair<int, int>>          nearby;
    for (int i = 0; i < labels.size(); ++i) {
        int        best    = -1;
        const auto compare = [&](const QString &candidate) {
            const int distance = typoDistance(needle, candidate);
            if (distance >= 0 && (best < 0 || distance < best))
                best = distance;
        };
        for (const auto &field : {labels[i], aliases.value(i)}) {
            const QString text = field.toCaseFolded();
            compare(text);
            if (text.contains(separator)) {
                for (const auto &word : text.split(separator, Qt::SkipEmptyParts))
                    compare(word);
            }
        }
        if (best >= 0)
            nearby.append({best, i});
    }
    std::sort(nearby.begin(), nearby.end());
    for (const auto &entry : std::as_const(nearby))
        result.indices.append(entry.second);
    result.suggested = !nearby.isEmpty();
    return result;
}
} // namespace QSocChoiceSearch
