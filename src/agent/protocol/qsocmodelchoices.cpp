// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#include "agent/protocol/qsocmodelchoices.h"

QStringList QSocModelChoices::resolve(const QString &argument) const
{
    if (names.contains(argument))
        return {argument};

    QStringList ids;
    for (auto it = names.constBegin(); it != names.constEnd(); ++it) {
        if (it.value().toString() == argument)
            ids.append(it.key());
    }
    return ids;
}

QString QSocModelChoices::label(const QString &id, const QString &fallback) const
{
    const QString name = names.value(id).toString();
    if (name.isEmpty())
        return fallback.isEmpty() ? id : fallback;
    for (auto it = names.constBegin(); it != names.constEnd(); ++it) {
        if (it.key() != id && it.value().toString() == name)
            return QStringLiteral("(%1) %2").arg(id, name);
    }
    return name;
}

QString QSocModelChoices::argument(const QString &id) const
{
    const QString name = names.value(id).toString();
    return name == name.trimmed() && resolve(name) == QStringList{id} ? name : id;
}
