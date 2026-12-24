// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#ifndef QSOCCOMMANDCOMPLETION_H
#define QSOCCOMMANDCOMPLETION_H

#include "agent/protocol/qsocmodelchoices.h"

struct QSocCommandCompletion
{
    struct Result
    {
        QString     title;
        QString     prefix;
        QStringList labels;
        QStringList replacements;
        int         highlight     = 0;
        bool        submitOnEnter = false;
    };

    QStringList      commands;
    QSocModelChoices models;
    QString          model;
    QStringList      levels{"off", "low", "medium", "high"};
    QString          effort;

    Result      complete(const QString &input, bool requested = false) const;
    static bool suggestFile(const QString &query, const QString &path);
};

#endif // QSOCCOMMANDCOMPLETION_H
