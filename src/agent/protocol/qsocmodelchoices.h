// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#ifndef QSOCMODELCHOICES_H
#define QSOCMODELCHOICES_H

#include <QJsonObject>
#include <QStringList>

/* Only model keys and their display names cross the client boundary. */
struct QSocModelChoices
{
    QJsonObject names;
    QStringList warnings;

    QStringList resolve(const QString &argument) const;
    QString     label(const QString &id, const QString &fallback = {}) const;
    QString     argument(const QString &id) const;
};

#endif // QSOCMODELCHOICES_H
