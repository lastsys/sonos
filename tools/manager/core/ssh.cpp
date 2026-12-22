// SPDX-License-Identifier: GPL-3.0-only
#include "ssh.h"

#include <QProcess>

namespace wembley {

QString SshResult::errorText() const
{
    if (!ran)
        return QStringLiteral("ssh did not run or timed out");
    const QString text = QString::fromUtf8(err).trimmed();
    return text.isEmpty() ? QStringLiteral("exit status %1").arg(exitCode) : text;
}

Ssh::Ssh(QString host, HostKeys keys) : m_host(std::move(host)), m_keys(keys) {}

QString Ssh::address() const
{
    const qsizetype at = m_host.lastIndexOf(u'@');
    return at < 0 ? m_host : m_host.mid(at + 1);
}

QStringList Ssh::arguments(const QString &command) const
{
    QStringList args{QStringLiteral("-o"), QStringLiteral("BatchMode=yes"),
                     QStringLiteral("-o"), QStringLiteral("ConnectTimeout=15"),
                     QStringLiteral("-o"), QStringLiteral("LogLevel=ERROR")};
    if (m_keys == HostKeys::Ephemeral)
        args << QStringLiteral("-o") << QStringLiteral("StrictHostKeyChecking=no")
             << QStringLiteral("-o") << QStringLiteral("UserKnownHostsFile=/dev/null");
    else
        args << QStringLiteral("-o") << QStringLiteral("StrictHostKeyChecking=accept-new");
    args << m_host << command;
    return args;
}

SshResult Ssh::run(const QString &command, const QByteArray &input, int timeoutMs) const
{
    SshResult result;
    QProcess ssh;
    ssh.start(QStringLiteral("ssh"), arguments(command));
    if (!ssh.waitForStarted(10000))
        return result;
    if (!input.isEmpty())
        ssh.write(input);
    ssh.closeWriteChannel();
    if (!ssh.waitForFinished(timeoutMs)) {
        ssh.kill();
        ssh.waitForFinished(2000);
        return result;
    }
    result.ran = ssh.exitStatus() == QProcess::NormalExit;
    result.exitCode = ssh.exitCode();
    result.out = ssh.readAllStandardOutput();
    result.err = ssh.readAllStandardError();
    return result;
}

}  // namespace wembley
