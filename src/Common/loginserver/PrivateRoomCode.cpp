// Copyright (c) 2026 Javier Cordero
// SPDX-License-Identifier: GPL-3.0-or-later
#include "PrivateRoomCode.h"

#include <QRegularExpression>

QString login::PrivateRoomCode::fromText(const QString &text)
{
    static const QRegularExpression link(QStringLiteral("(?:/r/|[?&]code=)([0-9A-Za-z]{4}-?[0-9A-Za-z]{4})(?![0-9A-Za-z])"));
    const auto match = link.match(text);

    QString code = (match.hasMatch() ? match.captured(1) : text).toUpper();
    code.remove(QRegularExpression(QStringLiteral("[\\s-]")));
    code.replace('O', '0').replace('I', '1').replace('L', '1'); // Crockford reads them so

    static const QRegularExpression valid(QStringLiteral("\\A[0-9A-HJKMNP-TV-Z]{8}\\z"));
    return valid.match(code).hasMatch() ? code : QString();
}

QString login::PrivateRoomCode::format(const QString &code)
{
    return code.left(4) + '-' + code.mid(4);
}
