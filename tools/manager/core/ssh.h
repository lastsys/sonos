// SPDX-License-Identifier: GPL-3.0-only
// Commands on a unit through the system's ssh client, so keys, the agent and known_hosts
// work as they do in a terminal. Blocking: run it off the GUI thread.
#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>

namespace wembley {

struct SshResult {
    bool ran = false;       // ssh started and finished in time
    int exitCode = -1;      // the remote command's status (255: ssh itself failed)
    QByteArray out;
    QByteArray err;

    bool ok() const { return ran && exitCode == 0; }
    QString errorText() const;
};

class Ssh {
public:
    enum class HostKeys {
        // The unit's key must match known_hosts; a new unit's key is added on first use.
        AcceptNew,
        // No check and nothing saved: RAM-booted units make a new key on every boot.
        Ephemeral,
    };

    explicit Ssh(QString host, HostKeys keys = HostKeys::AcceptNew);

    // host as given ("root@169.254.1.1"); address() is the part after any '@'.
    QString host() const { return m_host; }
    QString address() const;

    SshResult run(const QString &command, const QByteArray &input = {}, int timeoutMs = 300000) const;

    // The ssh program and options, for tests.
    QStringList arguments(const QString &command) const;

private:
    QString m_host;
    HostKeys m_keys;
};

}  // namespace wembley
