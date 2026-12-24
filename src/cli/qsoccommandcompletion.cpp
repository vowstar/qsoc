// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "cli/qsoccommandcompletion.h"
#include "common/qsocchoicesearch.h"

#include <QRegularExpression>

QSocCommandCompletion::Result QSocCommandCompletion::complete(const QString &input) const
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
        result.title = "Reasoning effort";
        labels       = levels;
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
            result.labels.append(commands[i]);
            result.replacements.append(commands[i] + " ");
            continue;
        }
        const bool active = modelMenu ? ids[i] == model : labels[i] == effort;
        if (active && query.isEmpty())
            result.highlight = result.labels.size();
        const QString label = modelMenu ? models.label(ids[i]) : labels[i];
        result.labels.append((active ? "* " : "  ") + label);
        result.replacements.append(
            modelMenu ? "/model " + models.argument(ids[i]) : "/effort " + labels[i]);
    }
    return result;
}
