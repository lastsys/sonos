// SPDX-License-Identifier: GPL-3.0-only
// wembley-manager-cli: the command-line side of the maintenance tool.
//
// The commands, their arguments, options and help text are in commands() below:
// "wembley-manager-cli --help" lists them, "wembley-manager-cli COMMAND --help" or
// "help COMMAND" shows one. Exit status: 0 success, 1 failure or refusal, 2 usage error.
//
// discover lists the units a Snapcast server knows, the way the window's Find does.
#include "flasher.h"
#include "norpatch.h"
#include "safeimage.h"
#include "snapcast.h"
#include "unitconfig.h"
#include "unitstatus.h"
#include "upd.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTextStream>

#include <termios.h>
#include <unistd.h>

using namespace wembley;

namespace {

QTextStream &out()
{
    static QTextStream s(stdout);
    return s;
}

QTextStream &err()
{
    static QTextStream s(stderr);
    return s;
}

int fail(const QString &message)
{
    err() << "ERROR: " << message << Qt::endl;
    return 1;
}

QByteArray agentBinary(const QString &path)
{
    QFile file(path.isEmpty() ? QStringLiteral(":/flash-agent") : path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

int checkImage(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        err() << path << ": " << file.errorString() << Qt::endl;
        return 2;
    }
    const QByteArray data = file.readAll();
    if (hasSafeInitramfs(std::string_view(data.constData(), std::size_t(data.size())))) {
        out() << path << ": safe initramfs present" << Qt::endl;
        return 0;
    }
    err() << path << ": UNSAFE: no safe initramfs; this kernel would run the on-flash init and jffs2-prep"
          << Qt::endl;
    return 1;
}

std::optional<std::string> readFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        err() << path << ": " << file.errorString() << Qt::endl;
        return std::nullopt;
    }
    const QByteArray data = file.readAll();
    return std::string(data.constData(), std::size_t(data.size()));
}

bool writeFile(const QString &path, const std::string &data)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
        file.write(data.data(), qint64(data.size())) != qint64(data.size())) {
        err() << path << ": " << file.errorString() << Qt::endl;
        return false;
    }
    return true;
}

void showPtable(const std::string &table)
{
    const auto records = upd::parsePtable(table);
    if (!records)
        return;
    const auto parts = upd::partitions(*records);
    for (std::size_t i = 0; i < parts.size(); ++i)
        out() << QStringLiteral("  entry %1: type %2, blocks %3-%4 (%5 KiB)")
                     .arg(i)
                     .arg(QStringLiteral("0x%1").arg(parts[i].type, 2, 16, u'0'))
                     .arg(parts[i].start)
                     .arg(parts[i].start + parts[i].blocks - 1)
                     .arg(parts[i].blocks * upd::kBlock / 1024)
              << Qt::endl;
    out() << QStringLiteral("  %1 blocks between the last slot and /data (block %2): survives that many bad "
                            "blocks below it")
                 .arg(upd::dataMargin(table))
                 .arg(upd::kDataStart)
          << Qt::endl;
}

// The table of a named layout: v3 (the default) or v2 (older kernels with fixed partitions).
std::optional<std::string> layoutTable(const QString &name)
{
    if (name == u"v3")
        return upd::makePtable(upd::wembleyLayout());
    if (name == u"v2")
        return upd::makePtable(upd::wembleyLayoutV2());
    err() << "--layout takes v2 or v3\n";
    return std::nullopt;
}

int makePtable(const QString &output, const QString &layout)
{
    const auto made = layoutTable(layout);
    if (!made)
        return 2;
    const std::string table = *made;
    const std::string problem = upd::checkPtable(table);
    if (!problem.empty())
        return fail(QString::fromStdString(problem));
    if (!writeFile(output, table))
        return 1;
    out() << output << ": " << table.size() << " bytes" << Qt::endl;
    showPtable(table);
    return 0;
}

int makeUpd(const QString &output, const QString &kernelPath, const QString &rootfsPath,
            const QString &ptablePath, const QString &layout, std::optional<upd::Version> version)
{
    const auto kernel = readFile(kernelPath);
    const auto rootfs = readFile(rootfsPath);
    if (!kernel || !rootfs)
        return 1;
    const auto made = layoutTable(layout);
    if (!made)
        return 2;
    std::string table = *made;
    if (!ptablePath.isEmpty()) {
        const auto given = readFile(ptablePath);
        if (!given)
            return 1;
        table = *given;
    }
    const std::string problem = upd::checkPtable(table);
    if (!problem.empty())
        return fail(QString::fromStdString(problem));
    const int margin = upd::dataMargin(table);
    if (margin < 0)
        return fail(QStringLiteral("a slot reaches into /data (block %1)").arg(upd::kDataStart));
    if (margin < int(upd::kBadBlockMargin))
        err() << "WARNING: only " << margin << " blocks between the last slot and /data: a unit with more bad "
              << "blocks below /data than that won't boot, and _recoverme would write into /data" << Qt::endl;
    const auto errors = upd::checkImages(table, *kernel, *rootfs);
    for (const std::string &e : errors)
        err() << "ERROR: " << QString::fromStdString(e) << Qt::endl;
    if (!errors.empty())
        return 1;
    const std::string container = upd::buildUpd(table, *kernel, *rootfs, version);
    const auto records = upd::walkUpd(container);
    if (!records)
        return fail(QStringLiteral("the container's record chain doesn't walk"));
    if (!writeFile(output, container))
        return 1;
    for (std::size_t i = 0; i < records->size(); ++i)
        out() << QStringLiteral("  record %1: type %2, %3 bytes")
                     .arg(i)
                     .arg((*records)[i].type)
                     .arg((*records)[i].delta)
              << Qt::endl;
    out() << output << ": " << container.size() << " bytes, " << records->size() << " records" << Qt::endl;
    if (!hasSafeInitramfs(*kernel))
        err() << "WARNING: the kernel has no safe initramfs; serve-tftp.sh --flash will refuse this container"
              << Qt::endl;
    return 0;
}

QByteArray readAll(const QString &path, bool *ok)
{
    QFile file(path);
    *ok = file.open(QIODevice::ReadOnly);
    if (!*ok) {
        err() << path << ": " << file.errorString() << Qt::endl;
        return {};
    }
    return file.readAll();
}

QString sha256(const QByteArray &data)
{
    return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}

int patchNor(const QString &dumpPath, const QString &outPath, bool allowUnknown)
{
    // Also when it is a link to the dump, which can't be read again once the chip is changed.
    if (QFileInfo::exists(outPath) || QFileInfo(outPath).isSymLink())
        return fail(QStringLiteral("%1 exists: write to a new file, and keep your original dump").arg(outPath));
    bool ok;
    const QByteArray dump = readAll(dumpPath, &ok);
    if (!ok)
        return 1;
    const nor::PatchResult result = nor::patch(dump, allowUnknown);
    if (!result.error.isEmpty())
        return fail(result.error);
    if (!result.testedBuild)
        err() << "WARNING: untested build; the patch sites match" << Qt::endl;
    QFile file(outPath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) || file.write(result.image) != result.image.size())
        return fail(outPath + QStringLiteral(": ") + file.errorString());
    out() << outPath << ": " << result.image.size() << " bytes, 9 bytes changed" << Qt::endl;
    out() << "  sha256 " << sha256(result.image) << (result.testedBuild ? "  (matches the tested image)" : "")
          << Qt::endl;
    out() << "  Program it, then check the chip's readback with check-nor --against this file before refitting."
          << Qt::endl;
    return 0;
}

int checkNor(const QString &dumpPath, const QString &referencePath)
{
    bool ok;
    const QByteArray dump = readAll(dumpPath, &ok);
    if (!ok)
        return 2;
    const nor::Identity id = nor::identify(dump);
    if (!id.problem.isEmpty()) {
        out() << dumpPath << ": " << id.problem << Qt::endl;
        return 1;
    }
    out() << dumpPath << ": " << nor::kindName(id.kind) << Qt::endl;
    out() << "  sha256 " << sha256(dump) << Qt::endl;
    if (referencePath.isEmpty())
        return id.kind == nor::Kind::Other ? 1 : 0;

    const QByteArray reference = readAll(referencePath, &ok);
    if (!ok)
        return 2;
    const nor::Comparison c = nor::compare(dump, reference);
    out() << "  " << referencePath << ": " << c.text << Qt::endl;
    return c.matches ? 0 : 1;
}

int discover(const QString &server, bool all, bool json)
{
    QString host, error;
    quint16 port = 0;
    if (!snapcast::parseServer(server, &host, &port, &error)) {
        err() << error << Qt::endl;
        return 2;
    }
    QList<snapcast::Client> clients;
    if (!snapcast::discover(host, port, &clients, &error))
        return fail(error);
    QJsonArray array;
    for (const snapcast::Client &c : std::as_const(clients)) {
        if (!all && !c.isWembley())
            continue;
        if (json) {
            array.append(QJsonObject{{QStringLiteral("name"), c.name},
                                     {QStringLiteral("hostname"), c.hostname},
                                     {QStringLiteral("address"), c.address},
                                     {QStringLiteral("mac"), c.mac},
                                     {QStringLiteral("connected"), c.connected},
                                     {QStringLiteral("last_seen"), c.lastSeen},
                                     {QStringLiteral("snapclient"), c.version},
                                     {QStringLiteral("unit"), c.isWembley()}});
            continue;
        }
        out() << QStringLiteral("%1 %2 %3 %4 %5")
                     .arg(c.name, -20)
                     .arg(c.address, -16)
                     .arg(c.mac, -18)
                     .arg(c.connected ? QStringLiteral("connected") : QStringLiteral("disconnected"), -13)
                     .arg(c.version)
              << Qt::endl;
    }
    if (json)
        out() << QJsonDocument(array).toJson(QJsonDocument::Compact) << Qt::endl;
    return 0;
}

// A passphrase from stdin, one line; without echo when stdin is a terminal.
bool readSecret(const QString &prompt, QString *secret)
{
    const bool tty = ::isatty(STDIN_FILENO);
    termios saved {};
    if (tty) {
        err() << prompt << Qt::flush;
        ::tcgetattr(STDIN_FILENO, &saved);
        termios quiet = saved;
        quiet.c_lflag &= ~tcflag_t(ECHO);
        ::tcsetattr(STDIN_FILENO, TCSANOW, &quiet);
    }
    QTextStream in(stdin);
    *secret = in.readLine();
    if (tty) {
        ::tcsetattr(STDIN_FILENO, TCSANOW, &saved);
        err() << Qt::endl;
    }
    return !secret->isNull();
}

int showConfig(const Ssh &ssh, bool json)
{
    UnitConfig config;
    QString error;
    if (!readConfig(ssh, &config, &error))
        return fail(error);
    if (json) {
        QJsonObject settings;
        for (const ConfigKey &k : configKeys())
            if (config.isSet(k.name))
                settings.insert(k.name, k.kind == ConfigKey::Kind::Secret ? QJsonValue(true)
                                                                         : QJsonValue(config.value(k.name)));
        out() << QJsonDocument(QJsonObject{{QStringLiteral("settings"), settings},
                                           {QStringLiteral("problems"), QJsonArray::fromStringList(config.problems())},
                                           {QStringLiteral("trial"), config.trialPending}})
                     .toJson(QJsonDocument::Compact)
              << Qt::endl;
        return 0;
    }
    for (const ConfigKey &k : configKeys()) {
        QString shown = QStringLiteral("-");
        if (config.isSet(k.name))
            shown = k.kind == ConfigKey::Kind::Secret ? QStringLiteral("(set)") : config.value(k.name);
        out() << QStringLiteral("%1 %2").arg(k.name, -17).arg(shown) << Qt::endl;
    }
    for (const QString &p : config.problems())
        out() << "warning: " << p << Qt::endl;
    if (config.trialPending)
        out() << "A settings trial is pending: 'config --confirm' keeps the new settings; unconfirmed, the unit\n"
                 "goes back to the previous ones 10 minutes after its next boot."
              << Qt::endl;
    return 0;
}

int confirm(const Ssh &ssh)
{
    bool confirmed = false;
    QString error;
    if (!confirmConfig(ssh, &confirmed, &error))
        return fail(error);
    out() << (confirmed ? "confirmed: the unit keeps its new settings" : "no trial pending") << Qt::endl;
    return 0;
}

int changeConfig(const Ssh &ssh, const QStringList &sets, const QStringList &unsets, bool pskStdin, bool check,
                 bool trial, bool reboot)
{
    ConfigChanges changes;
    for (const QString &s : sets) {
        const qsizetype eq = s.indexOf(u'=');
        if (eq <= 0) {
            err() << "--set takes KEY=VALUE\n";
            return 2;
        }
        const QString key = s.left(eq);
        if (const ConfigKey *k = configKey(key); k && k->kind == ConfigKey::Kind::Secret) {
            err() << "give " << key << " with --wifi-psk-stdin, so it stays out of the shell history\n";
            return 2;
        }
        if (s.mid(eq + 1).isEmpty()) {
            err() << "--set " << key << "= is empty: use --unset " << key << " to remove it\n";
            return 2;
        }
        changes.append({key, s.mid(eq + 1)});
    }
    for (const QString &key : unsets)
        changes.append({key, QString()});
    if (pskStdin) {
        QString psk;
        if (!readSecret(QStringLiteral("Wi-Fi passphrase: "), &psk) || psk.isEmpty())
            return fail(QStringLiteral("no passphrase on stdin"));
        changes.append({QStringLiteral("WIFI_PSK"), psk});
    }
    if (changes.isEmpty()) {
        err() << "nothing to change: give --set, --unset or --wifi-psk-stdin\n";
        return 2;
    }

    ConfigSetResult result;
    QString error;
    if (!writeConfig(ssh, changes, check, trial, &result, &error))
        return fail(error);
    if (!result.problems.isEmpty()) {
        for (const QString &p : result.problems)
            err() << "refused: " << p << Qt::endl;
        return fail(QStringLiteral("the unit refused the change and wrote nothing"));
    }
    if (result.unchanged) {
        out() << "unchanged: the unit already has these settings" << Qt::endl;
        return 0;
    }
    out() << (check ? "would change: " : "changed: ") << result.changed.join(QStringLiteral(", ")) << Qt::endl;
    if (check)
        return 0;
    if (result.trialSeconds > 0)
        out() << "These settings decide how the unit is reached, so they start a trial: after the next boot,\n"
                 "confirm them within "
              << result.trialSeconds / 60
              << " minutes ('config --confirm'), or the unit goes back to the previous\n"
                 "settings and reboots."
              << Qt::endl;
    if (!reboot) {
        out() << "They apply at the next boot ('config --reboot', or reboot the unit)." << Qt::endl;
        return 0;
    }
    QString bootId;
    if (!rebootUnit(ssh, &bootId, &error))
        return fail(error);
    out() << "rebooting; waiting for " << ssh.address() << " to answer…" << Qt::endl;
    if (!waitForUnit(ssh, bootId, 300000)) {
        if (result.trialSeconds > 0)
            return fail(QStringLiteral("%1 did not answer within 5 minutes. Find it and confirm, or it goes back "
                                       "to its previous settings by itself.")
                            .arg(ssh.address()));
        return fail(QStringLiteral("%1 did not answer within 5 minutes").arg(ssh.address()));
    }
    out() << "the unit is back" << Qt::endl;
    if (result.trialSeconds > 0)
        return confirm(ssh);
    return 0;
}

// One command: its synopsis, what it does, its options, and how many positional arguments.
struct Command {
    const char *name;
    const char *arguments;   // e.g. "DUMP OUTPUT"
    const char *summary;     // one line, for the command list
    const char *description; // the full text for COMMAND --help
    QList<QCommandLineOption> options;
    int positionals;
};

QList<Command> commands()
{
    const QCommandLineOption host(QStringLiteral("host"), QStringLiteral("The unit, as ssh takes it."),
                                  QStringLiteral("user@host"), QStringLiteral("root@169.254.1.1"));
    const QCommandLineOption kernel(QStringLiteral("kernel"), QStringLiteral("Kernel image (default: %1)."),
                                    QStringLiteral("path"),
                                    QStringLiteral(WEMBLEY_REPO_DIR "/out/cuimage-test.bin"));
    const QCommandLineOption rootfs(QStringLiteral("rootfs"), QStringLiteral("Root filesystem image (default: %1)."),
                                    QStringLiteral("path"),
                                    QStringLiteral(WEMBLEY_REPO_DIR "/out/rootfs/rootfs.squashfs"));
    const QCommandLineOption layoutOption(QStringLiteral("layout"),
                                          QStringLiteral("The partition layout: v3 or v2 (default v3)."),
                                          QStringLiteral("v2|v3"), QStringLiteral("v3"));
    const QCommandLineOption ramBooted(
        QStringLiteral("ram-booted"),
        QStringLiteral("Don't check or save the host key (a RAM-booted unit makes a new one at every boot)."));
    const QCommandLineOption agent(QStringLiteral("agent"),
                                   QStringLiteral("Flash agent to run on the unit (default: the built-in one)."),
                                   QStringLiteral("path"));
    const auto withDefault = [](QCommandLineOption o) {
        o.setDescription(o.description().arg(o.defaultValues().value(0)));
        return o;
    };
    return {
        {"status", "", "Read a unit's status (read-only)",
         "Reads the unit's hostname and wembley-heartbeat --once over SSH: release, kernel, MAC,\n"
         "temperatures, amplifier and stream state. Exit 1 if it can't be read or the unit doesn't\n"
         "run this firmware.",
         {host,
          QCommandLineOption(QStringLiteral("json"), QStringLiteral("Print one JSON object.")),
          ramBooted},
         0},
        {"config", "", "Show or change a unit's settings (/data/wembley.conf)",
         "Without options, shows the unit's settings: its name, network, Wi-Fi, Snapcast, log and time\n"
         "servers. The Wi-Fi passphrase is never shown, only whether it is set. --set, --unset and\n"
         "--wifi-psk-stdin change them; the unit checks every value as its boot does and writes nothing\n"
         "if one is wrong. Changes apply at the next boot (--reboot). A change to the network, Wi-Fi\n"
         "or SSH_PASSWORD starts a trial: unless it is confirmed within 10 minutes of the boot (--confirm, which\n"
         "--reboot does once the unit answers at the same address), the unit goes back to its previous\n"
         "settings.\n\n"
         "Keys: HOSTNAME, NETWORK (wifi|wired), ETH_DHCP (on|off), ETH1_ADDR (a.b.c.d/prefix),\n"
         "WIFI_SSID, WIFI_PSK, WIFI_SECURITY (auto|wpa3), WIFI_COUNTRY (e.g. SE), SNAPCAST_SERVER\n"
         "(host[:port]), SNAPCAST_LATENCY (ms, 0-1000), SYSLOG_SERVER (host[:port]), NTP_SERVER (host),\n"
         "SSH_PASSWORD (on|off; off needs an SSH key on the unit).",
         {host,
          QCommandLineOption(QStringLiteral("set"), QStringLiteral("Set a key; repeat for more."),
                             QStringLiteral("KEY=VALUE")),
          QCommandLineOption(QStringLiteral("unset"), QStringLiteral("Remove a key (back to its default); repeat for more."),
                             QStringLiteral("KEY")),
          QCommandLineOption(QStringLiteral("wifi-psk-stdin"),
                             QStringLiteral("Read the Wi-Fi passphrase from stdin (asked for, without echo, at a "
                                            "terminal).")),
          QCommandLineOption(QStringLiteral("check"), QStringLiteral("Only say what would change; write nothing.")),
          QCommandLineOption(QStringLiteral("no-trial"),
                             QStringLiteral("No trial for network changes: they stay even if the unit can't be "
                                            "reached.")),
          QCommandLineOption(QStringLiteral("reboot"),
                             QStringLiteral("Reboot to apply, wait for the unit, and confirm a trial.")),
          QCommandLineOption(QStringLiteral("confirm"), QStringLiteral("Keep the settings of a pending trial.")),
          QCommandLineOption(QStringLiteral("json"), QStringLiteral("Show the settings as one JSON object."))},
         0},
        {"discover", "SERVER", "List the units a Snapcast server knows (read-only)",
         "Asks the Snapcast server (host or host:port, control port 1705 by default) for its clients\n"
         "and lists the units among them: name, address, MAC, whether connected, snapclient version.\n"
         "Contacts only the server. A unit on Wi-Fi shows its factory MAC plus one. Exit 1 if the\n"
         "server can't be asked.",
         {QCommandLineOption(QStringLiteral("json"), QStringLiteral("Print a JSON array.")),
          QCommandLineOption(QStringLiteral("all"), QStringLiteral("List every Snapcast client, not only units."))},
         1},
        {"compare", "", "Show which kernel and rootfs blocks on a unit differ from local images (read-only)",
         "Reads the unit's kernel and rootfs slots over SSH, where the loader reads them past any bad\n"
         "blocks, and reports how many 16 KiB blocks differ from the local images, the bad blocks and\n"
         "the spare blocks before /data. Writes nothing. Exit 0 when the unit can be written, 1 if\n"
         "not (its partitions aren't where the loader reads the slots, or too few good blocks).\n"
         "The unit's SSH host key must match known_hosts (a new unit's is saved on first use). Units\n"
         "that share an address, such as 169.254.1.1 on the bench, need an ssh alias each, e.g. a\n"
         "Host entry with HostKeyAlias in ~/.ssh/config.",
         {host, withDefault(kernel), withDefault(rootfs), agent, ramBooted}, 0},
        {"flash", "--yes", "Write the differing kernel and rootfs blocks to a unit (a flash write)",
         "Writes only the differing blocks of the rootfs, then the kernel, over SSH, and reboots the\n"
         "unit. A block that fails is marked bad and the slots move on past it, as the loader reads\n"
         "them. Refuses a kernel without the safe initramfs. This writes NAND: --yes is required.\n"
         "The host key is checked as for compare; --ram-booted skips that.",
         {host, withDefault(kernel), withDefault(rootfs), agent, ramBooted,
          QCommandLineOption(QStringLiteral("yes"), QStringLiteral("Confirm the flash write.")),
          QCommandLineOption(QStringLiteral("no-reboot"), QStringLiteral("Don't reboot after writing.")),
          QCommandLineOption(QStringLiteral("all-blocks"),
                             QStringLiteral("Rewrite every slot block, matching or not."))},
         0},
        {"check-image", "KERNEL-IMAGE", "Check that a kernel image embeds the safe initramfs",
         "Exit 0 if the image (a kernel payload or a .upd) embeds the safe initramfs, 1 if it doesn't\n"
         "(it would run the on-flash init and jffs2-prep), 2 if it can't be read.",
         {}, 1},
        {"make-upd", "--output FILE", "Build the .upd install file a new unit's loader installs",
         "Packs a partition table (layout v3 unless told otherwise), a kernel and a root filesystem\n"
         "into the .upd container the patched loader's _recoverme writes to NAND. Checks that each\n"
         "image fits its slot, that the root filesystem is a whole squashfs and that the kernel's device tree has its partitions where the table\n"
         "has the slots (an older kernel with fixed partitions needs --layout v2), and warns if the kernel lacks the safe\n"
         "initramfs.",
         {QCommandLineOption(QStringLiteral("output"), QStringLiteral("The container to write."),
                             QStringLiteral("path")),
          withDefault(kernel), withDefault(rootfs),
          QCommandLineOption(QStringLiteral("ptable"),
                             QStringLiteral("A 512-byte partition table instead of a layout."),
                             QStringLiteral("path")),
          layoutOption,
          QCommandLineOption(QStringLiteral("version"),
                             QStringLiteral("Version record (default: 57.23.74170, the stock one)."),
                             QStringLiteral("major.minor.build"), QStringLiteral("57.23.74170")),
          QCommandLineOption(QStringLiteral("no-version-record"), QStringLiteral("Leave out the version record."))},
         0},
        {"make-ptable", "OUTPUT", "Write the partition table alone (512 bytes)",
         "Writes the 512-byte partition table and lists its entries. Layout v3 (the default): loader\n"
         "0-15, kernel 16-319, rootfs 320-991, then 32 blocks to /data, so a unit survives that many\n"
         "bad blocks below it. v2, for older kernels: kernel 16-303, rootfs 304-1023, no margin.\n"
         "make-upd builds it in by itself.",
         {layoutOption}, 1},
        {"patch-nor", "DUMP OUTPUT", "Patch a dump of a unit's NOR boot flash",
         "Checks that DUMP is the tested U-Boot build (1-16-3-0.9) and writes OUTPUT with 9 bytes\n"
         "changed: the recovery command skips the certificate check, autoboot waits 5 s, and\n"
         "tftpboot, go and four more commands work on the console. Keep the original dump.",
         {QCommandLineOption(QStringLiteral("unknown-build"),
                             QStringLiteral("Accept another build if every patch site holds the expected bytes. "
                                            "Untested: only if you can program the original back."))},
         2},
        {"check-nor", "DUMP", "Tell a stock, patched or unknown NOR dump apart, or check a readback",
         "Says whether DUMP is the tested build, stock or patched. With --against, also compares it\n"
         "byte for byte with the image the chip was programmed with (a 64 KiB read of a 128 KiB chip\n"
         "compares against its first half). Exit 0 if it is known or matches, 1 otherwise.",
         {QCommandLineOption(QStringLiteral("against"), QStringLiteral("The image the chip was programmed with."),
                             QStringLiteral("path"))},
         1},
    };
}

QString overview()
{
    QString text = QStringLiteral("Usage: wembley-manager-cli COMMAND [options] [arguments]\n"
                                  "       wembley-manager-cli help [COMMAND]\n\n"
                                  "Maintenance tool for Wembley units (Sonos ZP120 running this firmware).\n\n"
                                  "Commands:\n");
    for (const Command &c : commands())
        text += QStringLiteral("  %1%2\n").arg(QLatin1StringView(c.name), -13).arg(QLatin1StringView(c.summary));
    text += QStringLiteral("\nRun 'wembley-manager-cli COMMAND --help' for a command's options.\n");
    return text;
}

void setUp(QCommandLineParser &parser, const Command &c)
{
    parser.setApplicationDescription(QString::fromUtf8(c.description));
    // Not addHelpOption(): that adds --help-all, which lists Qt's own options.
    parser.addOption(QCommandLineOption({QStringLiteral("h"), QStringLiteral("help")},
                                        QStringLiteral("Show this help.")));
    parser.addOptions(c.options);
    const QStringList names = QString::fromUtf8(c.arguments).split(u' ', Qt::SkipEmptyParts);
    for (const QString &n : names)
        if (!n.startsWith(u'-'))
            parser.addPositionalArgument(n, QString(), n);
}

// QCommandLineParser names the program alone; put the command in the usage line.
QString commandHelp(QCommandLineParser &parser, const Command &c)
{
    QString text = parser.helpText();
    const qsizetype eol = text.indexOf(u'\n');
    QString usage = QStringLiteral("Usage: wembley-manager-cli %1 [options]").arg(QLatin1StringView(c.name));
    for (const QString &n : QString::fromUtf8(c.arguments).split(u' ', Qt::SkipEmptyParts))
        usage += u' ' + n;
    text.replace(0, eol, usage + u'\n');
    // Drop the empty descriptions of positional arguments.
    const qsizetype args = text.indexOf(QStringLiteral("\nArguments:\n"));
    if (args >= 0)
        text.truncate(args + 1);
    return text;
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("wembley-manager-cli"));

    QStringList argList = app.arguments();
    if (argList.size() < 2) {
        err() << overview();
        return 2;
    }
    const QString first = argList[1];
    const QList<Command> all = commands();
    const auto find = [&](const QString &name) -> const Command * {
        for (const Command &c : all)
            if (name == QLatin1StringView(c.name))
                return &c;
        return nullptr;
    };
    if (first == u"-h" || first == u"--help" || first == u"help") {
        if (first == u"help" && argList.size() > 2) {
            const Command *c = find(argList[2]);
            if (!c) {
                err() << "unknown command '" << argList[2] << "'\n\n" << overview();
                return 2;
            }
            QCommandLineParser parser;
            setUp(parser, *c);
            out() << commandHelp(parser, *c);
            return 0;
        }
        out() << overview();
        return 0;
    }
    const Command *found = find(first);
    if (!found) {
        err() << "unknown command '" << first << "'\n\n" << overview();
        return 2;
    }
    const Command &cmd = *found;
    QCommandLineParser parser;
    setUp(parser, cmd);
    argList.removeAt(1);
    if (!parser.parse(argList)) {
        err() << parser.errorText() << "\n\n" << commandHelp(parser, cmd);
        return 2;
    }
    if (parser.isSet(QStringLiteral("help"))) {
        out() << commandHelp(parser, cmd);
        return 0;
    }
    const QStringList args = parser.positionalArguments();
    if (args.size() != cmd.positionals) {
        err() << "wrong number of arguments\n\n" << commandHelp(parser, cmd);
        return 2;
    }
    const QString command = first;
    const auto value = [&](const char *name) { return parser.value(QString::fromLatin1(name)); };
    const auto isSet = [&](const char *name) { return parser.isSet(QString::fromLatin1(name)); };

    if (command == u"check-image")
        return checkImage(args[0]);
    if (command == u"status") {
        const Ssh ssh(value("host"), isSet("ram-booted") ? Ssh::HostKeys::Ephemeral : Ssh::HostKeys::AcceptNew);
        UnitStatus status;
        QString error;
        if (!readStatus(ssh, &status, &error))
            return fail(error);
        if (isSet("json")) {
            QJsonObject o;
            for (const auto &f : status.fields)
                o.insert(f.first, f.second);
            out() << QJsonDocument(o).toJson(QJsonDocument::Compact) << Qt::endl;
        } else {
            for (const auto &f : status.fields)
                out() << QStringLiteral("%1 %2").arg(statusLabel(f.first) + u':', -34).arg(f.second) << Qt::endl;
        }
        return 0;
    }
    if (command == u"config") {
        const Ssh ssh(value("host"));
        const QStringList sets = parser.values(QStringLiteral("set"));
        const QStringList unsets = parser.values(QStringLiteral("unset"));
        const bool changing = !sets.isEmpty() || !unsets.isEmpty() || isSet("wifi-psk-stdin");
        if (isSet("confirm")) {
            if (changing) {
                err() << "--confirm doesn't go with a change\n";
                return 2;
            }
            return confirm(ssh);
        }
        if (changing)
            return changeConfig(ssh, sets, unsets, isSet("wifi-psk-stdin"), isSet("check"), !isSet("no-trial"),
                                isSet("reboot"));
        if (isSet("check") || isSet("no-trial") || isSet("reboot")) {
            err() << "--check, --no-trial and --reboot go with a change\n";
            return 2;
        }
        return showConfig(ssh, isSet("json"));
    }
    if (command == u"discover")
        return discover(args[0], isSet("all"), isSet("json"));
    if (command == u"patch-nor")
        return patchNor(args[0], args[1], isSet("unknown-build"));
    if (command == u"check-nor")
        return checkNor(args[0], value("against"));
    if (command == u"make-ptable")
        return makePtable(args[0], value("layout"));
    if (command == u"make-upd") {
        if (!isSet("output")) {
            err() << "make-upd needs --output\n\n" << commandHelp(parser, cmd);
            return 2;
        }
        std::optional<upd::Version> v;
        if (!isSet("no-version-record")) {
            const QStringList parts = value("version").split(u'.');
            bool ok = parts.size() == 3;
            upd::Version parsed;
            if (ok)
                parsed = {parts[0].toUInt(&ok), parts[1].toUInt(&ok), parts[2].toUInt(&ok)};
            if (!ok) {
                err() << "--version takes major.minor.build\n";
                return 2;
            }
            v = parsed;
        }
        return makeUpd(value("output"), value("kernel"), value("rootfs"), value("ptable"), value("layout"), v);
    }
    if (command == u"flash" && !isSet("yes"))
        return fail(QStringLiteral("flash writes NAND: pass --yes to confirm"));

    QString error;
    const QList<SlotImage> images = slotImages(value("rootfs"), value("kernel"), &error);
    if (images.isEmpty())
        return fail(error);
    if (command == u"flash") {
        for (const SlotImage &image : images)
            if (image.label == u"kernel" && checkImage(image.path) != 0)
                return fail(QStringLiteral("refusing a kernel without the safe initramfs"));
    }

    // The host key is checked against known_hosts, so the blocks go to the unit that was compared,
    // not another one that took the same address; only a RAM-booted unit (new key at every boot)
    // skips that.
    Flasher flasher(Ssh(value("host"), isSet("ram-booted") ? Ssh::HostKeys::Ephemeral : Ssh::HostKeys::AcceptNew),
                    agentBinary(value("agent")));
    flasher.log = [](const QString &line) { out() << line << Qt::endl; };
    flasher.progress = [](const QString &label, int done, int total) {
        out() << "\r  " << label << ": " << done << "/" << total;
        if (done == total)
            out() << Qt::endl;
        else
            out().flush();
    };

    if (command == u"compare") {
        bool writable = false;
        if (!flasher.compare(images, &writable, &error))
            return fail(error);
        return writable ? 0 : 1;
    }
    return flasher.flash(images, !isSet("no-reboot"), &error, isSet("all-blocks")) ? 0 : fail(error);
}
