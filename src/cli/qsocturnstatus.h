// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#ifndef QSOCTURNSTATUS_H
#define QSOCTURNSTATUS_H

#include <QJsonObject>
#include <QRegularExpression>
#include <QString>

namespace QSocTurnStatus {

inline QString outcome(const QJsonObject &result)
{
    if (result.value("aborted").toBool())
        return QStringLiteral("Turn stopped");
    if (result.value("error").toBool())
        return QStringLiteral("Turn failed");
    if (!result.value("persisted").toBool(true))
        return QStringLiteral("Turn ended · not saved");
    return QStringLiteral("Turn finished");
}

inline QString retry(int attempt, int maximum, const QString &error)
{
    const QString label = QStringLiteral("Retrying (%1/%2)").arg(attempt).arg(maximum);
    static const QRegularExpression status(QStringLiteral(R"(^\[(HTTP [45][0-9]{2})\])"));
    const auto                      match = status.match(error);
    if (match.hasMatch())
        return label + QStringLiteral(" · ") + match.captured(1);
    if (error.contains(QStringLiteral("timeout"), Qt::CaseInsensitive)
        || error.contains(QStringLiteral("timed out"), Qt::CaseInsensitive))
        return label + QStringLiteral(" · timeout");
    if (error.contains(QStringLiteral("overloaded"), Qt::CaseInsensitive))
        return label + QStringLiteral(" · overloaded");
    return label;
}

} // namespace QSocTurnStatus

#endif // QSOCTURNSTATUS_H
