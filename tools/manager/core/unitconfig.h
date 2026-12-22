// SPDX-License-Identifier: GPL-3.0-only
// A unit's settings (/data/wembley.conf) over SSH, through wembley-config on the unit,
// which checks values exactly as the boot does. The Wi-Fi passphrase is sent on stdin
// and never read back: the unit only says whether one is set. Changes apply at the next boot.
// A change to a key that decides how the unit is reached starts a trial on the unit: confirm
// it after the reboot, or the unit goes back to its previous settings by itself.
#pragma once

#include "ssh.h"

#include <QList>
#include <QPair>
#include <QString>
#include <QStringList>

#include <functional>

namespace wembley {

struct ConfigKey {
    enum class Kind { Text, Secret, Choice };
    QString name;
    QString label;
    QString help;
    Kind kind = Kind::Text;
    QStringList choices;   // Choice: the values the unit accepts
    bool network = false;  // a change starts a trial
};

// Every key wembley-config knows, in its order.
const QList<ConfigKey> &configKeys();
const ConfigKey *configKey(const QString &name);

struct ConfigEntry {
    enum class State { Ok, Invalid, Unknown, Secret, Malformed };
    State state = State::Ok;
    QString key;     // Malformed: empty
    QString value;   // only for Ok and Invalid keys that aren't secret
    int line = 0;    // Malformed: the line number
};

struct UnitConfig {
    QList<ConfigEntry> entries;   // in file order
    bool trialPending = false;

    // The value the boot applies: the last valid line for the key.
    QString value(const QString &key) const;
    bool isSet(const QString &key) const;   // a valid line, secret or not
    QStringList problems() const;           // readable lines for invalid, unknown and malformed
};

// wembley-config show's output.
UnitConfig parseConfigShow(const QString &text);

using ConfigChanges = QList<QPair<QString, QString>>;   // key, value; an empty value removes it

struct ConfigSetResult {
    QStringList changed;    // keys whose value changes
    QStringList problems;   // "invalid KEY", "unknown KEY", ...: then nothing was written
    int trialSeconds = 0;   // > 0: a trial started
    bool unchanged = false;
};

// wembley-config set's output.
ConfigSetResult parseConfigSet(const QString &text);

// The stdin for wembley-config set. False with *error for a value that can't be sent (a line
// break) or a key that isn't one.
bool configSetInput(const ConfigChanges &changes, QByteArray *input, QString *error);

bool readConfig(const Ssh &ssh, UnitConfig *config, QString *error);

// check: only report what would change. trial: false skips the trial (--no-trial).
// True when the unit answered; *result says whether it wrote anything.
bool writeConfig(const Ssh &ssh, const ConfigChanges &changes, bool check, bool trial,
                 ConfigSetResult *result, QString *error);

// Ends a pending trial. *confirmed is false if there was none.
bool confirmConfig(const Ssh &ssh, bool *confirmed, QString *error);

// Asks the unit to reboot; *bootId is the boot it ends, for waitForUnit. The connection drops
// as the unit goes down, which counts as success.
bool rebootUnit(const Ssh &ssh, QString *bootId, QString *error);

// Waits up to timeoutMs until the unit answers SSH from a boot other than oldBootId.
bool waitForUnit(const Ssh &ssh, const QString &oldBootId, int timeoutMs,
                 const std::function<bool()> &cancelled = {});

}  // namespace wembley
