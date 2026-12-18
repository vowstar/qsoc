// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

#ifndef QSOCTOOLARGUMENTS_P_H
#define QSOCTOOLARGUMENTS_P_H

#include <nlohmann/json.hpp>

#include <QtGlobal>

namespace QSocToolArguments {

inline bool integerOption(
    const nlohmann::json &arguments, const char *name, int minimum, int maximum, int *target)
{
    const auto field = arguments.find(name);
    if (field == arguments.end())
        return true;
    if (!field->is_number_integer())
        return false;
    if (field->is_number_unsigned() && field->get<quint64>() > static_cast<quint64>(maximum))
        return false;
    const qint64 value = field->get<qint64>();
    if (value < minimum || value > maximum)
        return false;
    *target = static_cast<int>(value);
    return true;
}

} // namespace QSocToolArguments

#endif // QSOCTOOLARGUMENTS_P_H
