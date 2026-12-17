// Copyright (c) 2026 Javier Cordero
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef PRIVATE_ROOM_CODE_H
#define PRIVATE_ROOM_CODE_H

#include <QString>

namespace login {

// The codes that open NinjamZap's private rooms: 8 Crockford Base32 characters, shown as K7QM-2XA9.
namespace PrivateRoomCode {

// The code in what someone typed or pasted: the code itself, an invite link, or the whole message
// with the link in it. Empty when there is none.
QString fromText(const QString &text);

QString format(const QString &code); // K7QM2XA9 -> K7QM-2XA9

} // namespace PrivateRoomCode

} // namespace login

#endif // PRIVATE_ROOM_CODE_H
