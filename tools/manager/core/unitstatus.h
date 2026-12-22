// SPDX-License-Identifier: GPL-3.0-only
// A unit's status over SSH, read-only: its hostname plus the line wembley-heartbeat --once
// prints. Units without it (stock firmware, anything else) fail the read, so
// the tool can refuse to go further with them.
#pragma once

#include "ssh.h"

#include <QList>
#include <QPair>
#include <QString>

namespace wembley {

struct UnitStatus {
    QList<QPair<QString, QString>> fields;   // in the order the unit printed them
    QString value(const QString &key) const;
    bool isWembley() const { return !value(QStringLiteral("release")).isEmpty(); }
};

// The heartbeat's logfmt line, "key=value key=value ...". Values have no spaces.
UnitStatus parseStatus(const QString &text);

// Runs the read on the unit. False with *error if it can't be read or isn't our firmware.
bool readStatus(const Ssh &ssh, UnitStatus *status, QString *error);

// Readable names for the heartbeat's keys, for display.
QString statusLabel(const QString &key);

}  // namespace wembley
