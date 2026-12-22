// SPDX-License-Identifier: GPL-3.0-only
#include "unitstatus.h"

#include <QHash>

namespace wembley {

QString UnitStatus::value(const QString &key) const
{
    for (const auto &f : fields)
        if (f.first == key)
            return f.second;
    return {};
}

UnitStatus parseStatus(const QString &text)
{
    UnitStatus status;
    for (const QString &word : text.simplified().split(u' ', Qt::SkipEmptyParts)) {
        const qsizetype eq = word.indexOf(u'=');
        if (eq > 0)
            status.fields.append({word.left(eq), word.mid(eq + 1)});
    }
    return status;
}

bool readStatus(const Ssh &ssh, UnitStatus *status, QString *error)
{
    // Only fixed commands: nothing from the unit's configuration is read.
    const SshResult r = ssh.run(QStringLiteral("printf 'host=%s ' \"$(hostname)\"; wembley-heartbeat --once"),
                                {}, 30000);
    if (!r.ok()) {
        *error = r.ran && r.exitCode == 127
                     ? QStringLiteral("%1 has no wembley-heartbeat: not this firmware, or an older version of it")
                           .arg(ssh.address())
                     : r.errorText();
        return false;
    }
    *status = parseStatus(QString::fromUtf8(r.out));
    if (!status->isWembley()) {
        *error = QStringLiteral("%1 did not report a release: not this firmware").arg(ssh.address());
        return false;
    }
    return true;
}

QString statusLabel(const QString &key)
{
    static const QHash<QString, QString> labels{
        {QStringLiteral("host"), QStringLiteral("Hostname")},
        {QStringLiteral("up"), QStringLiteral("Uptime (s)")},
        {QStringLiteral("release"), QStringLiteral("Root filesystem")},
        {QStringLiteral("kernel"), QStringLiteral("Kernel")},
        {QStringLiteral("mac"), QStringLiteral("MAC address")},
        {QStringLiteral("load"), QStringLiteral("Load (1 min)")},
        {QStringLiteral("mem_kb"), QStringLiteral("Memory available (KiB)")},
        {QStringLiteral("cpu"), QStringLiteral("CPU sensor (°C)")},
        {QStringLiteral("cpu2"), QStringLiteral("Second CPU sensor (°C)")},
        {QStringLiteral("audio"), QStringLiteral("Audio sensor (°C)")},
        {QStringLiteral("amp"), QStringLiteral("Amplifier")},
        {QStringLiteral("amp_trips"), QStringLiteral("Amplifier over-temperature trips")},
        {QStringLiteral("amp_fault"), QStringLiteral("Amplifier fault")},
        {QStringLiteral("stream"), QStringLiteral("Stream")},
        {QStringLiteral("trim"), QStringLiteral("Audio clock trim")},
        {QStringLiteral("volume"), QStringLiteral("Speaker volume")},
        {QStringLiteral("wifi_dbm"), QStringLiteral("Wi-Fi signal (dBm)")},
        {QStringLiteral("xruns"), QStringLiteral("Audio underruns")},
        {QStringLiteral("connects"), QStringLiteral("Snapcast connections")},
        {QStringLiteral("netcheck"), QStringLiteral("Network recoveries")},
    };
    return labels.value(key, key);
}

}  // namespace wembley
