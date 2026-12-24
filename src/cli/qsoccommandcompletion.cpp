// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "cli/qsoccommandcompletion.h"
#include "common/qsocchoicesearch.h"

#include <utility>
#include <QRegularExpression>

static bool closeSpelling(QString query, QString name)
{
    if (query.size() < 4)
        return false;
    query           = query.toCaseFolded();
    name            = name.toCaseFolded();
    const int edits = QSocChoiceSearch::typoDistance(query, name);
    if (edits < 0)
        return false;
    if (edits <= 1 || query.size() >= 7)
        return true;
    /* A transposed pair counts as two edits even in a short word. */
    if (query.size() != name.size())
        return false;
    for (int i = 0; i + 1 < query.size(); ++i) {
        if (query[i] != name[i]) {
            std::swap(query[i], query[i + 1]);
            return query == name;
        }
    }
    return false;
}

bool QSocCommandCompletion::suggestFile(const QString &query, const QString &path)
{
    if (query.isEmpty())
        return true;
    if (query.size() < 3)
        return false;
    const QString file = path.section('/', -1);
    if (file.startsWith(query, Qt::CaseInsensitive) || path.startsWith(query, Qt::CaseInsensitive))
        return true;
    if (query.contains('/'))
        return path.contains('/' + query, Qt::CaseInsensitive) || closeSpelling(query, path);
    return query.contains('.') && closeSpelling(query, file);
}

QSocCommandCompletion::Result QSocCommandCompletion::complete(
    const QString &input, bool requested) const
{
    if (!input.startsWith('/') || input.contains('\n'))
        return {};

    Result        result;
    const bool    modelMenu  = input.startsWith("/model ", Qt::CaseInsensitive);
    const bool    effortMenu = input.startsWith("/effort ", Qt::CaseInsensitive);
    const bool    values     = modelMenu || effortMenu;
    const QString query      = values ? input.mid(input.indexOf(' ') + 1).trimmed() : input.mid(1);
    QStringList   labels, ids;
    bool          ambiguous = false;
    if (modelMenu) {
        result.prefix    = "/model ";
        const auto exact = models.resolve(query);
        if (exact.size() == 1)
            return {};
        ambiguous    = exact.size() > 1;
        result.title = ambiguous ? "Model · Choose an ID" : "Model";
        ids          = ambiguous ? exact : models.names.keys();
        for (const auto &id : std::as_const(ids))
            labels.append(models.names.value(id).toString());
    } else if (effortMenu) {
        if (levels.contains(query, Qt::CaseInsensitive))
            return {};
        result.title  = "Reasoning effort";
        result.prefix = "/effort ";
        labels        = levels;
    } else {
        static const QRegularExpression endOfCommand(QStringLiteral(R"([\s/])"));
        if (query.contains(endOfCommand) || commands.contains(input))
            return {};
        result.title = "Commands";
        for (const auto &command : commands)
            labels.append(command.mid(1));
    }

    const auto matches = QSocChoiceSearch::match(query, labels, ids);
    if (matches.suggested)
        result.title += QStringLiteral(" · Did you mean?");
    result.submitOnEnter = values && !matches.suggested && !ambiguous;
    for (const int i : matches.indices) {
        if (!values) {
            if (!requested && !labels[i].startsWith(query, Qt::CaseInsensitive)
                && !(matches.suggested && closeSpelling(query, labels[i])))
                continue;
            result.labels.append(commands[i]);
            result.replacements.append(commands[i] + " ");
            continue;
        }
        const bool active = modelMenu ? ids[i] == model : labels[i] == effort;
        if (active && query.isEmpty())
            result.highlight = result.labels.size();
        const QString label = modelMenu ? models.label(ids[i]) : labels[i];
        result.labels.append((active ? "* " : "  ") + label);
        result.replacements.append(modelMenu ? models.argument(ids[i]) : labels[i]);
    }
    return result;
}
