// SPDX-License-Identifier: GPL-3.0-only
#include "unitconfig.h"

#include <QElapsedTimer>
#include <QRegularExpression>
#include <QThread>

namespace wembley {

namespace {

// Says which firmware is missing rather than "exit status 127".
QString unitError(const Ssh &ssh, const SshResult &r)
{
    if (r.ran && r.exitCode == 127)
        return QStringLiteral("%1 has no wembley-config: not this firmware, or an older version of it")
            .arg(ssh.address());
    return r.errorText();
}

const QRegularExpression &keyPattern()
{
    static const QRegularExpression re(QStringLiteral("^[A-Za-z0-9_]+$"));
    return re;
}

}  // namespace

const QList<ConfigKey> &configKeys()
{
    using K = ConfigKey::Kind;
    static const QList<ConfigKey> keys{
        {QStringLiteral("HOSTNAME"), QStringLiteral("Name"),
         QStringLiteral("Letters, digits and '-', up to 63. Also the unit's name on the Snapcast server."), K::Text, {},
         false},
        {QStringLiteral("NETWORK"), QStringLiteral("Network"),
         QStringLiteral("wifi or wired; unset: Wi-Fi when its name and passphrase are both set."), K::Choice,
         {QStringLiteral("wifi"), QStringLiteral("wired")}, true},
        {QStringLiteral("ETH_DHCP"), QStringLiteral("DHCP on the wired ports"),
         QStringLiteral("on (the default) or off, in wired mode."), K::Choice, {QStringLiteral("on"), QStringLiteral("off")},
         true},
        {QStringLiteral("ETH1_ADDR"), QStringLiteral("Extra wired address"),
         QStringLiteral("a.b.c.d/prefix, added beside the bench address 169.254.1.1."), K::Text, {}, false},
        {QStringLiteral("WIFI_SSID"), QStringLiteral("Wi-Fi network"), QStringLiteral("1-32 bytes."), K::Text, {}, true},
        {QStringLiteral("WIFI_PSK"), QStringLiteral("Wi-Fi passphrase"),
         QStringLiteral("8-63 printable ASCII characters. Never shown, only whether it is set."), K::Secret, {}, true},
        {QStringLiteral("WIFI_SECURITY"), QStringLiteral("Wi-Fi security"),
         QStringLiteral("auto (WPA3 when offered, else WPA2) or wpa3 (WPA3 only)."), K::Choice,
         {QStringLiteral("auto"), QStringLiteral("wpa3")}, true},
        {QStringLiteral("WIFI_COUNTRY"), QStringLiteral("Wi-Fi country"),
         QStringLiteral("Two capital letters, e.g. SE."), K::Text, {}, true},
        {QStringLiteral("SNAPCAST_SERVER"), QStringLiteral("Snapcast server"),
         QStringLiteral("host or host:port (1704 if left out). Unset: no Snapcast client runs."), K::Text, {}, false},
        {QStringLiteral("SNAPCAST_LATENCY"), QStringLiteral("Snapcast latency (ms)"),
         QStringLiteral("0-1000, to line this unit up with others."), K::Text, {}, false},
        {QStringLiteral("SYSLOG_SERVER"), QStringLiteral("Log server"),
         QStringLiteral("host or host:port (514 if left out), RFC 5424 over UDP."), K::Text, {}, false},
        {QStringLiteral("NTP_SERVER"), QStringLiteral("Time server"),
         QStringLiteral("A hostname or IPv4 address, no port (default pool.ntp.org)."), K::Text, {}, false},
        {QStringLiteral("SSH_PASSWORD"), QStringLiteral("SSH password login"),
         QStringLiteral("on (the default) or off: only SSH keys. Off needs a key on the unit."), K::Choice,
         {QStringLiteral("on"), QStringLiteral("off")}, true},
    };
    return keys;
}

const ConfigKey *configKey(const QString &name)
{
    for (const ConfigKey &k : configKeys())
        if (k.name == name)
            return &k;
    return nullptr;
}

QString UnitConfig::value(const QString &key) const
{
    QString v;
    for (const ConfigEntry &e : entries)
        if (e.key == key && e.state == ConfigEntry::State::Ok)
            v = e.value;
    return v;
}

bool UnitConfig::isSet(const QString &key) const
{
    for (const ConfigEntry &e : entries)
        if (e.key == key && (e.state == ConfigEntry::State::Ok || e.state == ConfigEntry::State::Secret))
            return true;
    return false;
}

QStringList UnitConfig::problems() const
{
    QStringList l;
    for (const ConfigEntry &e : entries) {
        switch (e.state) {
        case ConfigEntry::State::Invalid:
            l << (e.value.isEmpty() && configKey(e.key) && configKey(e.key)->kind == ConfigKey::Kind::Secret
                      ? QStringLiteral("%1: invalid value, ignored at boot").arg(e.key)
                      : QStringLiteral("%1: invalid value '%2', ignored at boot").arg(e.key, e.value));
            break;
        case ConfigEntry::State::Unknown:
            l << QStringLiteral("%1: not a setting, ignored at boot").arg(e.key);
            break;
        case ConfigEntry::State::Malformed:
            l << QStringLiteral("line %1: no '=', ignored at boot").arg(e.line);
            break;
        default:
            break;
        }
    }
    return l;
}

UnitConfig parseConfigShow(const QString &text)
{
    UnitConfig config;
    for (const QString &line : text.split(u'\n', Qt::SkipEmptyParts)) {
        if (line == u"trial pending") {
            config.trialPending = true;
            continue;
        }
        const qsizetype sp = line.indexOf(u' ');
        if (sp < 0)
            continue;
        const QString state = line.left(sp);
        const QString rest = line.mid(sp + 1);
        ConfigEntry e;
        if (state == u"malformed") {
            e.state = ConfigEntry::State::Malformed;
            e.line = rest.toInt();
            config.entries << e;
            continue;
        }
        const qsizetype eq = rest.indexOf(u'=');
        e.key = eq < 0 ? rest : rest.left(eq);
        e.value = eq < 0 ? QString() : rest.mid(eq + 1);
        if (state == u"ok")
            e.state = ConfigEntry::State::Ok;
        else if (state == u"invalid")
            e.state = ConfigEntry::State::Invalid;
        else if (state == u"secret")
            e.state = ConfigEntry::State::Secret;
        else if (state == u"unknown")
            e.state = ConfigEntry::State::Unknown;
        else
            continue;
        config.entries << e;
    }
    return config;
}

ConfigSetResult parseConfigSet(const QString &text)
{
    ConfigSetResult r;
    for (const QString &line : text.split(u'\n', Qt::SkipEmptyParts)) {
        if (line.startsWith(u"changed "))
            r.changed << line.mid(8);
        else if (line == u"unchanged")
            r.unchanged = true;
        else if (line.startsWith(u"trial "))
            r.trialSeconds = line.mid(6).toInt();
        else
            r.problems << line;
    }
    return r;
}

bool configSetInput(const ConfigChanges &changes, QByteArray *input, QString *error)
{
    QByteArray in;
    for (const auto &[key, value] : changes) {
        if (!keyPattern().match(key).hasMatch()) {
            *error = QStringLiteral("'%1' is not a setting name").arg(key);
            return false;
        }
        if (value.contains(u'\n') || value.contains(u'\r')) {
            *error = QStringLiteral("%1: a value can't hold a line break").arg(key);
            return false;
        }
        in += key.toUtf8() + '=' + value.toUtf8() + '\n';
    }
    *input = in;
    return true;
}

bool readConfig(const Ssh &ssh, UnitConfig *config, QString *error)
{
    const SshResult r = ssh.run(QStringLiteral("wembley-config show"), {}, 30000);
    if (!r.ok()) {
        *error = unitError(ssh, r);
        return false;
    }
    *config = parseConfigShow(QString::fromUtf8(r.out));
    return true;
}

bool writeConfig(const Ssh &ssh, const ConfigChanges &changes, bool check, bool trial, ConfigSetResult *result,
                 QString *error)
{
    QByteArray input;
    if (!configSetInput(changes, &input, error))
        return false;
    QString command = QStringLiteral("wembley-config set");
    if (check)
        command += QStringLiteral(" --check");
    if (!trial)
        command += QStringLiteral(" --no-trial");
    const SshResult r = ssh.run(command, input, 60000);
    // Exit 1 with problems listed is an answer: the unit refused and wrote nothing.
    if (!r.ran || (r.exitCode != 0 && r.exitCode != 1)) {
        *error = unitError(ssh, r);
        return false;
    }
    *result = parseConfigSet(QString::fromUtf8(r.out));
    if (r.exitCode == 1 && result->problems.isEmpty()) {
        *error = r.errorText();
        return false;
    }
    return true;
}

bool confirmConfig(const Ssh &ssh, bool *confirmed, QString *error)
{
    const SshResult r = ssh.run(QStringLiteral("wembley-config confirm"), {}, 30000);
    if (!r.ok()) {
        *error = unitError(ssh, r);
        return false;
    }
    *confirmed = QString::fromUtf8(r.out).trimmed() == u"confirmed";
    return true;
}

namespace {

QString bootId(const Ssh &ssh, int timeoutMs)
{
    const SshResult r = ssh.run(QStringLiteral("cat /proc/sys/kernel/random/boot_id"), {}, timeoutMs);
    return r.ok() ? QString::fromUtf8(r.out).trimmed() : QString();
}

}  // namespace

bool rebootUnit(const Ssh &ssh, QString *oldBootId, QString *error)
{
    *oldBootId = bootId(ssh, 30000);
    if (oldBootId->isEmpty()) {
        *error = QStringLiteral("%1 did not answer").arg(ssh.address());
        return false;
    }
    // The unit drops the connection as it goes down; ssh then exits 255.
    const SshResult r = ssh.run(QStringLiteral("reboot"), {}, 30000);
    if (r.ran && (r.exitCode == 0 || r.exitCode == 255))
        return true;
    *error = r.errorText();
    return false;
}

bool waitForUnit(const Ssh &ssh, const QString &oldBootId, int timeoutMs, const std::function<bool()> &cancelled)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        if (cancelled && cancelled())
            return false;
        const QString id = bootId(ssh, 20000);
        // A new boot, not the old one still shutting down.
        if (!id.isEmpty() && id != oldBootId)
            return true;
        QThread::msleep(3000);
    }
    return false;
}

}  // namespace wembley
