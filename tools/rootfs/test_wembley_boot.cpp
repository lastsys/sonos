// SPDX-License-Identifier: GPL-3.0-only
// The rootfs boot and network scripts against stubbed commands: wembley-boot, udhcpc.script,
// wembley-frontpanel, wembley-netcheck, wembley-snapclient, S40network, wembley-heartbeat,
// wembley-logreplay, wembley-mac and wembley-config. Says nothing about real NAND, JFFS2 or networking.
// Ported from test_wembley_boot.py; built and run by
// tools/manager's ctest.
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <QProcess>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>
#include <QTimeZone>

#include <cmath>
#include <csignal>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

namespace {

const QString kScripts = QStringLiteral(WEMBLEY_ROOTFS_DIR);
const QString kRepo = QStringLiteral(WEMBLEY_REPO_DIR);
using Env = QMap<QString, QString>;

QString script(const char *name)
{
    return kScripts + u'/' + QString::fromLatin1(name);
}

QString readText(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
}

bool exists(const QString &path)
{
    return QFileInfo::exists(path);
}

void writeText(const QString &path, const QString &text)
{
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write(text.toUtf8());
}

void writeBytes(const QString &path, const QByteArray &data)
{
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write(data);
}

void writeExec(const QString &path, const QString &text)
{
    writeText(path, text);
    ::chmod(path.toLocal8Bit().constData(), 0755);
}

// As Python's str.splitlines() for these files.
QStringList lines(const QString &text)
{
    static const QRegularExpression eol(QStringLiteral("\r\n|\r|\n"));
    QStringList l = text.split(eol);
    if (!l.isEmpty() && l.last().isEmpty())
        l.removeLast();
    return l;
}

int mode(const QString &path)
{
    struct stat st {};
    ::stat(path.toLocal8Bit().constData(), &st);
    return int(st.st_mode & 07777);
}

bool anyStartsWith(const QStringList &calls, const QString &prefix)
{
    for (const QString &c : calls)
        if (c.startsWith(prefix))
            return true;
    return false;
}

int countStartsWith(const QStringList &calls, const QString &prefix)
{
    int n = 0;
    for (const QString &c : calls)
        n += c.startsWith(prefix);
    return n;
}

QString unameRelease()
{
    utsname u {};
    ::uname(&u);
    return QString::fromLocal8Bit(u.release);
}

struct Result {
    int code = -1;
    QString out, err;
};

QProcessEnvironment environment(const Env &env)
{
    QProcessEnvironment e;
    for (auto it = env.cbegin(); it != env.cend(); ++it)
        e.insert(it.key(), it.value());
    return e;
}

// Runs to the end, as subprocess.run with an explicit environment.
Result run(const QStringList &command, const Env &env, int timeoutMs = 20000, const QByteArray &input = {})
{
    QProcess p;
    p.setProcessEnvironment(environment(env));
    p.start(command.first(), command.mid(1));
    Result r;
    if (!p.waitForStarted(5000)) {
        r.err = QStringLiteral("did not start");
        return r;
    }
    if (!input.isEmpty())
        p.write(input);
    p.closeWriteChannel();
    if (!p.waitForFinished(timeoutMs)) {
        p.kill();
        p.waitForFinished(2000);
        r.err = QStringLiteral("timed out");
        return r;
    }
    r.code = p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
    r.out = QString::fromUtf8(p.readAllStandardOutput());
    r.err = QString::fromUtf8(p.readAllStandardError());
    return r;
}

// Process groups started in their own session, killed after each test.
QList<pid_t> g_groups;

// Starts a script that backgrounds its loop and returns; its own session, so the loop and
// every child can be killed together however far it got. Returns its exit code.
int startDetached(const QStringList &command, const Env &env)
{
    QProcess p;
    p.setProcessEnvironment(environment(env));
    p.setStandardOutputFile(QProcess::nullDevice());
    p.setStandardErrorFile(QProcess::nullDevice());
    p.setChildProcessModifier([] { ::setsid(); });
    p.start(command.first(), command.mid(1));
    if (!p.waitForStarted(5000))
        return -1;
    g_groups << pid_t(p.processId());
    if (!p.waitForFinished(5000))
        return -1;
    return p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
}

void killGroups()
{
    for (pid_t g : std::as_const(g_groups))
        ::killpg(g, SIGKILL);
    g_groups.clear();
}

template <typename F>
bool waitFor(F condition, int tries = 50)
{
    for (int i = 0; i < tries; ++i) {
        if (condition())
            return true;
        QThread::msleep(100);
    }
    return condition();
}

QString stub(const QString &name, const QString &body)
{
    return QStringLiteral("#!/bin/sh\necho \"%1 $*\" >> \"$WORK/calls\"\n%2\n").arg(name, body);
}

const QString kGoodKeygen = QStringLiteral(
    "\n"
    "case \"$1\" in\n"   // not "$*": the temporary directory's random name can hold "-y"
    "-y) [ \"$(cat \"$3\")\" = good ] ;;\n"
    "-t) [ ! -e \"$4\" ] && [ -z \"$KEYGEN_FAILS\" ] && echo good > \"$4\" ;;\n"
    "esac\n");

// Remembers the country it was set to, as the kernel's regulatory core would.
const QString kIw = QStringLiteral(
    "\n"
    "case \"$*\" in\n"
    "\"reg set \"*) echo \"$3\" > \"$WORK/reg\" ;;\n"
    "\"reg get\") echo global; echo \"country $(cat \"$WORK/reg\" 2>/dev/null || echo 00): DFS-ETSI\" ;;\n"
    "esac\n");

// Rejects any network block with SAE, like the Buildroot build without it, and repeats the
// rejected passphrase on stderr as wpa_supplicant does.
const QString kNoSae = QStringLiteral(
    "\n"
    "if grep -q \"key_mgmt=.*SAE\" \"$7\"; then\n"
    "    echo \"Line 8: failed to parse psk '$(sed -n 's/.*psk=//p' \"$7\")'\" >&2\n"
    "    exit 1\n"
    "fi\n");

// The unit's factory MAC plus the offset asked for, as wembley-mac prints it.
const QString kFactoryMac = QStringLiteral(
    "\n"
    "case \"$1\" in\n"
    "0) echo 00:0e:58:12:34:56 ;;\n"
    "1) echo 00:0e:58:12:34:57 ;;\n"
    "*) exit 2 ;;\n"
    "esac\n");

const QString kNoBridge = QStringLiteral(
    "\n"
    "case \"$*\" in\n"
    "\"link show br0\"|\"link add br0\"*) exit 1 ;;\n"
    "esac\n");

const QString kPublicKey =
    QStringLiteral("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAI") + QString(43, u'A') + QStringLiteral(" test\n");

const QString kWatchdog = QStringLiteral("watchdog -t 15 /dev/watchdog");

}  // namespace

// --- wembley-boot --------------------------------------------------------------------------

class BootTest : public QObject {
    Q_OBJECT

    std::unique_ptr<QTemporaryDir> m_tmp;
    QString work, data, stubs;
    QString out;
    QStringList calls;

    void setStub(const char *name, const QString &body)
    {
        writeExec(stubs + u'/' + QString::fromLatin1(name), stub(QString::fromLatin1(name), body));
    }

    // Runs wembley-boot; out and calls hold its stdout and the stub calls.
    void runBoot(const std::optional<QString> &conf = std::nullopt, const Env &extra = {})
    {
        QFile::remove(work + QStringLiteral("/calls"));   // each run's calls on their own
        QFile::remove(work + QStringLiteral("/reg"));     // and a fresh regulatory state
        if (conf)
            writeText(data + QStringLiteral("/wembley.conf"), *conf);
        Env env{
            {QStringLiteral("PATH"), stubs + QStringLiteral(":/usr/bin:/bin")},
            {QStringLiteral("WORK"), work},
            {QStringLiteral("WEMBLEY_DATA"), data},
            {QStringLiteral("WEMBLEY_RUNTIME"), work},
            {QStringLiteral("WEMBLEY_RUN"), work},
            {QStringLiteral("WEMBLEY_MAC"), stubs + QStringLiteral("/wembley-mac")},
            {QStringLiteral("WEMBLEY_NETCHECK"), stubs + QStringLiteral("/wembley-netcheck")},
            {QStringLiteral("WEMBLEY_FRONTPANEL"), stubs + QStringLiteral("/wembley-frontpanel")},
            {QStringLiteral("WEMBLEY_SYSLOGD"), stubs + QStringLiteral("/syslogd")},
            {QStringLiteral("WEMBLEY_NTPD"), stubs + QStringLiteral("/ntpd")},
            {QStringLiteral("WEMBLEY_HEARTBEAT"), stubs + QStringLiteral("/wembley-heartbeat")},
            {QStringLiteral("WEMBLEY_LOGREPLAY"), stubs + QStringLiteral("/wembley-logreplay")},
            {QStringLiteral("WEMBLEY_RELEASE"), work + QStringLiteral("/release")},
            {QStringLiteral("WEMBLEY_CONF_LIB"), script("wembley-conf.sh")},
            {QStringLiteral("WEMBLEY_CONFIG"), stubs + QStringLiteral("/wembley-config")},
            {QStringLiteral("WEMBLEY_PASSWD"), stubs + QStringLiteral("/wembley-passwd")},
            {QStringLiteral("WEMBLEY_PANEL_BIN"), stubs + QStringLiteral("/frontpanel-alsa")},
        };
        for (auto it = extra.cbegin(); it != extra.cend(); ++it)
            env.insert(it.key(), it.value());
        const Result r = run({QStringLiteral("sh"), script("wembley-boot")}, env);
        out = r.out;
        calls = lines(readText(work + QStringLiteral("/calls")));
    }

    void runSnap(const QString &conf, const Env &extra = {})
    {
        setStub("wembley-snapclient", QString());
        Env env = extra;
        env.insert(QStringLiteral("WEMBLEY_SNAPCLIENT_RUNNER"), stubs + QStringLiteral("/wembley-snapclient"));
        runBoot(conf, env);
    }

    QString persistentKey() const { return data + QStringLiteral("/etc/dropbear/dropbear_ed25519_host_key"); }
    QString wifiConf() const { return readText(work + QStringLiteral("/wpa_supplicant.conf")); }
    QString syslogConf() const { return readText(work + QStringLiteral("/syslog.conf")); }

    QStringList udhcpcCalls() const
    {
        QStringList l;
        for (const QString &c : calls)
            if (c.startsWith(u"udhcpc"))
                l << c;
        return l;
    }

    QStringList dhcpIfaces() const
    {
        QStringList l;
        for (const QString &c : udhcpcCalls())
            l << c.section(QStringLiteral(" -i "), 1).section(u' ', 0, 0);
        return l;
    }

    QMap<QString, qint64> mtimes() const
    {
        QMap<QString, qint64> m;
        for (QDirIterator it(data, QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot | QDir::System,
                             QDirIterator::Subdirectories);
             it.hasNext();) {
            const QString p = it.next();
            struct stat st {};
            ::lstat(p.toLocal8Bit().constData(), &st);
            m[p] = qint64(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
        }
        return m;
    }

private slots:
    void init()
    {
        m_tmp = std::make_unique<QTemporaryDir>();
        work = m_tmp->path();
        data = work + QStringLiteral("/data");
        stubs = work + QStringLiteral("/bin");
        QDir().mkpath(data);
        QDir().mkpath(stubs);
        setStub("mount", QString());
        setStub("hostname", QString());
        setStub("ip", kNoBridge);
        setStub("dropbear", QString());
        setStub("watchdog", QString());
        setStub("dropbearkey", kGoodKeygen);
        setStub("udhcpc", QString());
        setStub("wpa_supplicant", QString());
        setStub("iw", kIw);
        setStub("wembley-mac", kFactoryMac);
        setStub("wembley-netcheck", QString());
        setStub("wembley-frontpanel", QString());
        setStub("syslogd", QString());
        setStub("ntpd", QString());
        setStub("wembley-heartbeat", QString());
        setStub("wembley-logreplay", QString());
        setStub("wembley-config", QString());
        setStub("wembley-passwd", QString());
        setStub("frontpanel-alsa", QStringLiteral("exit 1"));   // --mute-held: it isn't
        // With only -t TAG, logger reads its messages from stdin.
        setStub("logger", QStringLiteral("case \"$#\" in 2) cat >> \"$WORK/logged\" ;; esac"));
        writeText(work + QStringLiteral("/release"), QStringLiteral("rel1\n"));
    }

    void cleanup() { m_tmp.reset(); }

    void mountFailureStillStartsSsh()
    {
        setStub("mount", QStringLiteral("exit 32"));
        runBoot(QStringLiteral("HOSTNAME=never\n"));
        QVERIFY(out.contains(u"could not mount"));
        QVERIFY(calls.contains(QStringLiteral("dropbear -p 22 -r %1/ssh-host-key").arg(work)));
        for (const QString &c : calls)
            QVERIFY(!(c.startsWith(u"hostname ") && c != u"hostname "));
        QVERIFY(!exists(data + QStringLiteral("/ssh")));
    }

    void firstBootCreatesKeyAndSshDir()
    {
        runBoot();
        QCOMPARE(readText(persistentKey()).trimmed(), QStringLiteral("good"));
        QCOMPARE(mode(data + QStringLiteral("/ssh")), 0700);
        QVERIFY(calls.contains(QStringLiteral("dropbear -p 22 -r %1").arg(persistentKey())));
    }

    void secondBootWritesNothing()
    {
        runBoot();
        const auto before = mtimes();
        runBoot();
        QCOMPARE(mtimes(), before);
        for (const QString &c : calls)
            QVERIFY(!c.contains(u"-t ed25519"));
    }

    void damagedKeyIsKeptAndATemporaryOneUsed()
    {
        QDir().mkpath(QFileInfo(persistentKey()).absolutePath());
        writeText(persistentKey(), QStringLiteral("damaged\n"));
        runBoot();
        QVERIFY(out.contains(u"using a temporary one"));
        QCOMPARE(readText(persistentKey()), QStringLiteral("damaged\n"));
        QVERIFY(calls.contains(QStringLiteral("dropbear -p 22 -r %1/ssh-host-key").arg(work)));
    }

    // --- passwords ---

    void installKey(const QString &line = kPublicKey)
    {
        QDir().mkpath(data + QStringLiteral("/ssh"));
        ::chmod((data + QStringLiteral("/ssh")).toLocal8Bit().constData(), 0700);
        writeText(data + QStringLiteral("/ssh/authorized_keys"), line);
        ::chmod((data + QStringLiteral("/ssh/authorized_keys")).toLocal8Bit().constData(), 0600);
    }

    // Whether dropbear was started without password login (-s); -1 if it wasn't started.
    int keyOnly() const
    {
        for (const QString &c : calls)
            if (c.startsWith(u"dropbear -p 22 "))
                return c.contains(u" -s ") ? 1 : 0;
        return -1;
    }

    void ownPasswordIsAppliedBeforeSsh()
    {
        runBoot();
        const qsizetype apply = calls.indexOf(QStringLiteral("wembley-passwd --apply"));
        QVERIFY(apply >= 0);
        QVERIFY(apply < calls.indexOf(QStringLiteral("dropbear -p 22 -r %1").arg(persistentKey())));
        setStub("wembley-passwd", QStringLiteral("exit 1"));
        runBoot();
        QVERIFY(out.contains(u"using the default one"));
        QCOMPARE(keyOnly(), 0);
    }

    void passwordLoginStaysOnUnlessTurnedOffWithAKey()
    {
        installKey();
        runBoot();
        QCOMPARE(keyOnly(), 0);
        runBoot(QStringLiteral("SSH_PASSWORD=on\n"));
        QCOMPARE(keyOnly(), 0);
        runBoot(QStringLiteral("SSH_PASSWORD=no\n"));
        QVERIFY(out.contains(u"invalid SSH_PASSWORD"));
        QCOMPARE(keyOnly(), 0);
        runBoot(QStringLiteral("SSH_PASSWORD=off\n"));
        QCOMPARE(keyOnly(), 1);
        // Also with the temporary host key.
        writeText(persistentKey(), QStringLiteral("damaged\n"));
        runBoot(QStringLiteral("SSH_PASSWORD=off\n"));
        QVERIFY(calls.contains(QStringLiteral("dropbear -p 22 -s -r %1/ssh-host-key").arg(work)));
    }

    void keyOnlyIsIgnoredWithoutAUsableKey()
    {
        const QString off = QStringLiteral("SSH_PASSWORD=off\n");
        runBoot(off);   // no file
        QCOMPARE(keyOnly(), 0);
        QVERIFY(out.contains(u"SSH_PASSWORD=off ignored"));
        for (const QString &bad : {QString(), QStringLiteral("# ") + kPublicKey, QStringLiteral("not a key\n"),
                                   kPublicKey.left(60) + QStringLiteral(" cut\n"), QStringLiteral("junk ssh-rsa AAAA\n")}) {
            installKey(bad);
            runBoot(off);
            QCOMPARE(keyOnly(), 0);
        }
        // dropbear refuses a file or directory others can write to.
        installKey();
        ::chmod((data + QStringLiteral("/ssh/authorized_keys")).toLocal8Bit().constData(), 0620);
        runBoot(off);
        QCOMPARE(keyOnly(), 0);
        installKey();
        ::chmod((data + QStringLiteral("/ssh")).toLocal8Bit().constData(), 0702);
        runBoot(off);
        QCOMPARE(keyOnly(), 0);
    }

    void holdingMuteBringsBackTheDefaultPassword()
    {
        installKey();
        setStub("frontpanel-alsa", QStringLiteral("[ \"$1\" = --mute-held ]"));
        runBoot(QStringLiteral("SSH_PASSWORD=off\n"));
        QVERIFY(out.contains(u"mute held"));
        QVERIFY(!anyStartsWith(calls, QStringLiteral("wembley-passwd")));
        QCOMPARE(keyOnly(), 0);
    }

    void aHangingButtonCheckDoesNotHoldUpSsh()
    {
        setStub("frontpanel-alsa", QStringLiteral("exec sleep 60"));
        QElapsedTimer timer;
        timer.start();
        runBoot();
        QVERIFY(timer.elapsed() < 10000);
        QVERIFY(calls.contains(QStringLiteral("wembley-passwd --apply")));
        QCOMPARE(keyOnly(), 0);
    }

    void keyGenerationFailureFallsBackWithNoSshMessage()
    {
        runBoot(std::nullopt, {{QStringLiteral("KEYGEN_FAILS"), QStringLiteral("1")}});
        QVERIFY(out.contains(u"SSH DID NOT START"));
        QVERIFY(!anyStartsWith(calls, QStringLiteral("dropbear -p")));
    }

    void watchdogStartsOnEveryPath()
    {
        runBoot();
        QCOMPARE(calls.last(), kWatchdog);
        setStub("mount", QStringLiteral("exit 32"));
        runBoot();
        QCOMPARE(calls.last(), kWatchdog);
    }

    void watchdogFailureIsOnlyLogged()
    {
        setStub("watchdog", QStringLiteral("exit 1"));
        runBoot();
        QVERIFY(out.contains(u"could not start the watchdog"));
    }

    void goodConfigIsApplied()
    {
        runBoot(QStringLiteral("# note\n\nHOSTNAME=kitchen-1\nETH1_ADDR=192.168.1.50/24"));
        QVERIFY(calls.contains(QStringLiteral("hostname kitchen-1")));
        QVERIFY(calls.contains(QStringLiteral("ip addr add 192.168.1.50/24 dev eth1")));
    }

    void addressGoesOnTheBridgeWhenThereIsOne()
    {
        setStub("ip", QString());
        runBoot(QStringLiteral("ETH1_ADDR=192.168.1.50/24"));
        QVERIFY(calls.contains(QStringLiteral("ip addr add 192.168.1.50/24 dev br0")));
    }

    void invalidValuesAreIgnored()
    {
        QString conf;
        for (const QString &v : {QString(), QStringLiteral("-x"), QStringLiteral("x-"), QStringLiteral("a b"),
                                 QStringLiteral("a;reboot"), QStringLiteral("$(reboot)"), QStringLiteral("a.b"),
                                 QString(64, u'x')})
            conf += QStringLiteral("HOSTNAME=%1\n").arg(v);
        for (const char *v : {"", "1.2.3.4", "1.2.3/24", "1.2.3.4.5/24", "256.1.1.1/24", "1.2.3.4/33", "1.2.3.4/0",
                              "1.2.3.4/", "1..3.4/24", "a.b.c.d/24", "1.2.3.4/24;reboot", "1.2.3.4 /24",
                              "1000.2.3.4/24", "1.2.3.*/24"})
            conf += QStringLiteral("ETH1_ADDR=%1\n").arg(QString::fromLatin1(v));
        runBoot(conf);
        // Only reads: DHCP asks for the hostname and whether there is a bridge.
        for (const QString &c : calls)
            QVERIFY2(!((c.startsWith(u"hostname") || c.startsWith(u"ip ")) && c != u"hostname " &&
                       c != u"ip link show br0"),
                     qPrintable(c));
        QCOMPARE(out.count(u"invalid"), 22);
        QVERIFY(anyStartsWith(calls, QStringLiteral("dropbear -p")));
    }

    void prefixAndOctetLimitsAreAccepted()
    {
        runBoot(QStringLiteral("ETH1_ADDR=255.0.0.1/32\nETH1_ADDR=10.0.0.1/1\n"));
        QVERIFY(calls.contains(QStringLiteral("ip addr add 255.0.0.1/32 dev eth1")));
        QVERIFY(calls.contains(QStringLiteral("ip addr add 10.0.0.1/1 dev eth1")));
    }

    void unknownValuesAreNotLogged()
    {
        runBoot(QStringLiteral("FUTURE_KEY=secret\nnonsense\nHOSTNAME=bad name\n"));
        QVERIFY(!out.contains(u"secret"));
        QVERIFY(!out.contains(u"bad name"));
        QVERIFY(out.contains(u"unknown key"));
        QVERIFY(out.contains(u"without '='"));
    }

    void failedCommandsDoNotStopTheBoot()
    {
        setStub("hostname", QStringLiteral("exit 1"));
        setStub("ip", QStringLiteral("exit 1"));
        runBoot(QStringLiteral("HOSTNAME=a\nETH1_ADDR=10.0.0.1/8\n"));
        QVERIFY(out.contains(u"could not set HOSTNAME"));
        QVERIFY(out.contains(u"could not add ETH1_ADDR"));
        QVERIFY(anyStartsWith(calls, QStringLiteral("dropbear -p")));
    }

    void snapclientStartsOnlyWithAServer()
    {
        runSnap(QStringLiteral("HOSTNAME=kitchen\n"));
        QVERIFY(!anyStartsWith(calls, QStringLiteral("wembley-snapclient")));
    }

    void snapclientGetsTheServerAndLatency()
    {
        runSnap(QStringLiteral("SNAPCAST_SERVER=snap.lan\nSNAPCAST_LATENCY=25\n"));
        QVERIFY(calls.contains(QStringLiteral("wembley-snapclient tcp://snap.lan:1704 25")));
        QCOMPARE(calls.last(), kWatchdog);
    }

    void snapclientPortAndDefaultLatency()
    {
        runSnap(QStringLiteral("SNAPCAST_SERVER=192.168.1.10:1800\n"));
        QVERIFY(calls.contains(QStringLiteral("wembley-snapclient tcp://192.168.1.10:1800 0")));
    }

    void invalidSnapcastValuesAreIgnored()
    {
        const QStringList servers{QString(), QStringLiteral("-x"), QStringLiteral("x-"), QStringLiteral(".x"),
                                  QStringLiteral("x."), QStringLiteral("a..b"), QStringLiteral("a b"),
                                  QStringLiteral("a;reboot"), QStringLiteral("$(reboot)"), QStringLiteral("a:"),
                                  QStringLiteral("a:0"), QStringLiteral("a:65536"), QStringLiteral("a:1704x"),
                                  QStringLiteral("a:-1"), QStringLiteral("a:1:2"), QStringLiteral("a_b"),
                                  QString(254, u'x'), QStringLiteral("[::1]")};
        QString conf;
        for (const QString &v : servers)
            conf += QStringLiteral("SNAPCAST_SERVER=%1\n").arg(v);
        for (const char *v : {"", "-1", "1001", "5ms", "1 0", "99999"})
            conf += QStringLiteral("SNAPCAST_LATENCY=%1\n").arg(QString::fromLatin1(v));
        runSnap(conf);
        QVERIFY2(!anyStartsWith(calls, QStringLiteral("wembley-snapclient")), qPrintable(calls.join(u'\n')));
        QCOMPARE(out.count(u"invalid"), servers.size() + 6);
    }

    void snapcastLimitsAreAccepted()
    {
        runSnap(QStringLiteral("SNAPCAST_SERVER=a:65535\nSNAPCAST_LATENCY=1000\n"));
        QVERIFY(calls.contains(QStringLiteral("wembley-snapclient tcp://a:65535 1000")));
    }

    void snapclientStartFailureIsOnlyLogged()
    {
        setStub("wembley-snapclient", QStringLiteral("exit 1"));
        runBoot(QStringLiteral("SNAPCAST_SERVER=snap\n"),
                {{QStringLiteral("WEMBLEY_SNAPCLIENT_RUNNER"), stubs + QStringLiteral("/wembley-snapclient")}});
        QVERIFY(out.contains(u"could not start snapclient"));
        QCOMPARE(calls.last(), kWatchdog);
    }

    // DHCP and Wi-Fi

    void dhcpRunsOnTheWiredPortByDefault()
    {
        runBoot();
        QCOMPARE(udhcpcCalls(),
                 QStringList{QStringLiteral("udhcpc -i eth1 -s /usr/share/udhcpc/wembley.script -p "
                                            "%1/udhcpc.eth1.pid -b -t 1 -T 1 -A 5 -x hostname:")
                                 .arg(work)});
        QCOMPARE(calls.last(), kWatchdog);
    }

    void dhcpUsesTheBridgeAndTheHostname()
    {
        setStub("ip", QString());
        setStub("hostname", QStringLiteral("[ -z \"$1\" ] && echo kitchen"));
        runBoot(QStringLiteral("HOSTNAME=kitchen\n"));
        const QStringList dhcp = udhcpcCalls();
        QCOMPARE(dhcp.size(), 1);
        QVERIFY(dhcp[0].contains(u"-i br0 "));
        QVERIFY(dhcp[0].endsWith(u"-x hostname:kitchen"));
    }

    void ethDhcpOff()
    {
        runBoot(QStringLiteral("ETH_DHCP=off\n"));
        QVERIFY(udhcpcCalls().isEmpty());
    }

    void dhcpWithoutDataStillRuns()
    {
        setStub("mount", QStringLiteral("exit 32"));
        runBoot();
        QCOMPARE(udhcpcCalls().size(), 1);
    }

    void wifiAutoPrefersWpa3AndAllowsWpa2()
    {
        const QString ssid = QStringLiteral("My \"Net\" ö");
        runBoot(QStringLiteral("WIFI_SSID=%1\nWIFI_PSK=pa\"ss word\\x$1\n").arg(ssid));
        const QString ssidHex = QString::fromLatin1(ssid.toUtf8().toHex());
        QCOMPARE(wifiConf(), QStringLiteral("sae_pwe=2\nnetwork={\n"
                                            "\tssid=%1\n\tscan_ssid=1\n"
                                            "\tkey_mgmt=SAE WPA-PSK-SHA256 WPA-PSK\n\tieee80211w=1\n"
                                            "\tpsk=\"pa\"ss word\\x$1\"\n\tsae_password=\"pa\"ss word\\x$1\"\n"
                                            "\tpairwise=GCMP-256 CCMP-256 GCMP CCMP\n}\n")
                                 .arg(ssidHex));
        QCOMPARE(mode(work + QStringLiteral("/wpa_supplicant.conf")), 0600);
        QVERIFY(calls.contains(QStringLiteral("iw dev wlan0 set power_save off")));
        QVERIFY(calls.contains(QStringLiteral("wpa_supplicant -B -i wlan0 -D nl80211 -c %1/wpa_supplicant.conf "
                                              "-f %1/wpa_supplicant.log")
                                   .arg(work)));
        QVERIFY(dhcpIfaces().contains(QStringLiteral("wlan0")));
        QVERIFY(!out.contains(u"pa\"ss"));
        QVERIFY(!out.contains(u"Net"));
    }

    void wifiWpa3OnlyAndCountry()
    {
        runBoot(QStringLiteral("WIFI_SSID=home\nWIFI_PSK=12345678\nWIFI_SECURITY=wpa3\nWIFI_COUNTRY=SE\n"));
        const QString conf = wifiConf();
        QVERIFY(conf.contains(u"country=SE\n"));
        QVERIFY(conf.contains(u"\tkey_mgmt=SAE\n\tieee80211w=2\n"));
        QVERIFY(!QString(conf).remove(QStringLiteral("sae_password")).contains(u"psk="));
        QVERIFY(!conf.contains(u"WPA-PSK"));
        runBoot(QStringLiteral("WIFI_SSID=home\nWIFI_PSK=12345678\nWIFI_COUNTRY=SE\n"));
        QVERIFY(calls.indexOf(QStringLiteral("iw reg reload")) >= 0);
        QVERIFY(calls.indexOf(QStringLiteral("iw reg reload")) < calls.indexOf(QStringLiteral("iw reg set SE")));
        QCOMPARE(calls.count(QStringLiteral("iw reg set SE")), 1);
    }

    void wifiCountryThatDoesNotTakeIsRetriedThenLogged()
    {
        setStub("iw", QString());
        runBoot(QStringLiteral("WIFI_SSID=home\nWIFI_PSK=12345678\nWIFI_COUNTRY=SE\n"));
        QCOMPARE(calls.count(QStringLiteral("iw reg set SE")), 3);
        QVERIFY(out.contains(u"WIFI_COUNTRY did not take effect"));
        QVERIFY(anyStartsWith(calls, QStringLiteral("wpa_supplicant")));
    }

    void wifiAutoFallsBackToWpa2WithoutSae()
    {
        setStub("wpa_supplicant", kNoSae);
        runBoot(QStringLiteral("WIFI_SSID=home\nWIFI_PSK=secret-pass-1\n"));
        QVERIFY(out.contains(u"rejected the WPA3 config, using WPA2 only"));
        const QString conf = wifiConf();
        QVERIFY(conf.contains(u"\tkey_mgmt=WPA-PSK-SHA256 WPA-PSK\n\tieee80211w=1\n"));
        QVERIFY(conf.contains(u"\tpsk=\"secret-pass-1\"\n"));
        QVERIFY(!conf.contains(u"sae_password"));
        QCOMPARE(countStartsWith(calls, QStringLiteral("wpa_supplicant")), 2);
        QVERIFY(dhcpIfaces().contains(QStringLiteral("wlan0")));
        QVERIFY(!out.contains(u"secret-pass-1"));
    }

    void wifiWpa3NeverFallsBack()
    {
        setStub("wpa_supplicant", kNoSae);
        runBoot(QStringLiteral("WIFI_SSID=home\nWIFI_PSK=secret-pass-1\nWIFI_SECURITY=wpa3\n"));
        QVERIFY(out.contains(u"wpa_supplicant did not start"));
        QCOMPARE(countStartsWith(calls, QStringLiteral("wpa_supplicant")), 1);
        QCOMPARE(dhcpIfaces(), QStringList{QStringLiteral("eth1")});
        QVERIFY(!out.contains(u"secret-pass-1"));
    }

    void networkFollowsTheWifiKeys()
    {
        runBoot(QStringLiteral("WIFI_SSID=home\nWIFI_PSK=12345678\n"));
        QCOMPARE(dhcpIfaces(), QStringList{QStringLiteral("wlan0")});   // no wired DHCP in Wi-Fi mode
        runBoot(QStringLiteral("WIFI_SSID=home\n"));
        QVERIFY(out.contains(u"wired network: Wi-Fi stays off"));
        QCOMPARE(dhcpIfaces(), QStringList{QStringLiteral("eth1")});
        QVERIFY(!anyStartsWith(calls, QStringLiteral("wpa_supplicant")));
    }

    void networkWiredKeepsWifiOff()
    {
        runBoot(QStringLiteral("NETWORK=wired\nWIFI_SSID=home\nWIFI_PSK=12345678\n"));
        QVERIFY(out.contains(u"Wi-Fi stays off"));
        QVERIFY(!anyStartsWith(calls, QStringLiteral("wpa_supplicant")));
        QVERIFY(!anyStartsWith(calls, QStringLiteral("iw ")));
        QCOMPARE(dhcpIfaces(), QStringList{QStringLiteral("eth1")});
        runBoot(QStringLiteral("NETWORK=wired\nETH_DHCP=off\n"));
        QVERIFY(dhcpIfaces().isEmpty());
    }

    void networkWifiFallsBackToTheWire()
    {
        runBoot(QStringLiteral("NETWORK=wifi\n"));
        QVERIFY(out.contains(u"needs both"));
        QVERIFY(out.contains(u"Wi-Fi not started, using the wired ports"));
        QCOMPARE(dhcpIfaces(), QStringList{QStringLiteral("eth1")});
        setStub("ip", QStringLiteral("[ \"$*\" = \"link show wlan0\" ] && exit 1; exit 0"));
        runBoot(QStringLiteral("NETWORK=wifi\nWIFI_SSID=home\nWIFI_PSK=12345678\n"));
        QVERIFY(out.contains(u"no wlan0"));
        QVERIFY(!anyStartsWith(calls, QStringLiteral("wpa_supplicant")));
        QCOMPARE(dhcpIfaces(), QStringList{QStringLiteral("br0")});
    }

    void theFrontPanelStartsOnEveryPath()
    {
        for (const QString &conf : {QString(), QStringLiteral("WIFI_SSID=home\nWIFI_PSK=12345678\n")}) {
            runBoot(conf);
            QVERIFY(calls.contains(QStringLiteral("wembley-frontpanel ")));
        }
        runBoot(QString(), {{QStringLiteral("WEMBLEY_FRONTPANEL"), QStringLiteral("/nonexistent")}});
        QVERIFY(out.contains(u"could not start the front panel"));
        QCOMPARE(calls.last(), kWatchdog);
        setStub("mount", QStringLiteral("exit 1"));
        runBoot();
        QVERIFY(calls.contains(QStringLiteral("wembley-frontpanel ")));
    }

    void theWifiCheckRunsOnlyOnWifi()
    {
        const QString wifi = QStringLiteral("WIFI_SSID=home\nWIFI_PSK=12345678\n");
        const auto checks = [&](const QString &conf) {
            runBoot(conf);
            return countStartsWith(calls, QStringLiteral("wembley-netcheck"));
        };
        QCOMPARE(checks(wifi), 1);
        QCOMPARE(checks(QStringLiteral("NETWORK=wifi\n") + wifi), 1);
        QCOMPARE(checks(QStringLiteral("NETWORK=wired\n") + wifi), 0);   // configured, but not used
        QCOMPARE(checks(QString()), 0);
        QCOMPARE(checks(QStringLiteral("NETWORK=wifi\n")), 0);   // fell back to the wire
        setStub("wpa_supplicant", QStringLiteral("exit 1"));
        QCOMPARE(checks(wifi), 0);
        setStub("wpa_supplicant", QString());
        runBoot(wifi, {{QStringLiteral("WEMBLEY_NETCHECK"), QStringLiteral("/nonexistent")}});
        QVERIFY(out.contains(u"could not start the Wi-Fi check"));
        QCOMPARE(calls.last(), kWatchdog);
    }

    void invalidNetworkChoosesByTheKeys()
    {
        runBoot(QStringLiteral("NETWORK=both\nWIFI_SSID=home\nWIFI_PSK=12345678\n"));
        QVERIFY(out.contains(u"invalid NETWORK"));
        QCOMPARE(dhcpIfaces(), QStringList{QStringLiteral("wlan0")});
    }

    void wifiFailuresAreOnlyLogged()
    {
        setStub("wpa_supplicant", QStringLiteral("exit 1"));
        runBoot(QStringLiteral("WIFI_SSID=home\nWIFI_PSK=12345678\n"));
        QVERIFY(out.contains(u"wpa_supplicant did not start"));
        QCOMPARE(dhcpIfaces(), QStringList{QStringLiteral("eth1")});   // the wire takes over
        QCOMPARE(calls.last(), kWatchdog);
    }

    void invalidWifiValuesAreIgnoredAndNotLogged()
    {
        const QStringList psks{QStringLiteral("short7!"), QString(64, u'x'), QStringLiteral("tab\there12"),
                               QStringLiteral("ünicode-pass")};
        QString conf;
        for (const QString &v : psks)
            conf += QStringLiteral("WIFI_PSK=%1\n").arg(v);
        conf += QStringLiteral("WIFI_SSID=\nWIFI_SSID=") + QString(33, u's') + u'\n';
        conf += QStringLiteral("WIFI_SECURITY=wpa2\nWIFI_COUNTRY=se\nWIFI_COUNTRY=SWE\nETH_DHCP=yes\n");
        runBoot(conf);
        QCOMPARE(out.count(u"invalid"), psks.size() + 6);
        for (const QString &v : psks)
            QVERIFY(!out.contains(v));
        QVERIFY(!anyStartsWith(calls, QStringLiteral("wpa_supplicant")));
        QVERIFY(!anyStartsWith(calls, QStringLiteral("iw")));
        QCOMPARE(udhcpcCalls().size(), 1);   // ETH_DHCP kept on
    }

    void pskLimitsAreAccepted()
    {
        for (const QString &psk : {QStringLiteral("12345678"), QString(63, u'~'), QStringLiteral(" leading and trailing ")}) {
            runBoot(QStringLiteral("WIFI_SSID=%1\nWIFI_PSK=%2\n").arg(QString(32, u's'), psk));
            QVERIFY(wifiConf().contains(QStringLiteral("sae_password=\"%1\"").arg(psk)));
        }
    }

    void wifiGetsTheFactoryMacPlusOneWhileDown()
    {
        runBoot(QStringLiteral("WIFI_SSID=home\nWIFI_PSK=12345678\n"));
        QVERIFY(calls.contains(QStringLiteral("wembley-mac 1")));
        const qsizetype setMac = calls.indexOf(QStringLiteral("ip link set wlan0 address 00:0e:58:12:34:57"));
        QVERIFY(setMac >= 0);
        QVERIFY(setMac < calls.indexOf(QStringLiteral("ip link set wlan0 up")));
        QVERIFY(anyStartsWith(calls, QStringLiteral("wpa_supplicant")));
    }

    void noFactoryMacKeepsTheCardAddress()
    {
        setStub("wembley-mac", QStringLiteral("exit 1"));
        runBoot(QStringLiteral("WIFI_SSID=home\nWIFI_PSK=12345678\n"));
        QVERIFY(out.contains(u"no factory MAC, Wi-Fi keeps the card's"));
        for (const QString &c : calls)
            QVERIFY(!c.contains(u"wlan0 address"));
        QCOMPARE(dhcpIfaces(), QStringList{QStringLiteral("wlan0")});
    }

    void wifiMacFailureIsOnlyLogged()
    {
        setStub("ip", kNoBridge + QStringLiteral("case \"$*\" in \"link set wlan0 address\"*) exit 2 ;; esac\n"));
        runBoot(QStringLiteral("WIFI_SSID=home\nWIFI_PSK=12345678\n"));
        QVERIFY(out.contains(u"could not set the Wi-Fi MAC"));
        QCOMPARE(dhcpIfaces(), QStringList{QStringLiteral("wlan0")});
    }

    void wiredModeLeavesTheWifiMacAlone()
    {
        runBoot(QStringLiteral("NETWORK=wired\nWIFI_SSID=home\nWIFI_PSK=12345678\n"));
        for (const QString &c : calls)
            QVERIFY(!c.startsWith(u"wembley-mac") && !c.contains(u"wlan0"));
    }

    // Logging and the clock

    void syslogKeepsALocalLogWithoutAServer()
    {
        runBoot(QString());
        QVERIFY(calls.contains(QStringLiteral("syslogd -s -m 0 -f %1/syslog.conf -P %1/syslogd.pid").arg(work)));
        QCOMPARE(syslogConf(), QStringLiteral("*.*\t-%1/messages\t;rotate=64k:1,RFC5424\n").arg(work));
        QVERIFY(calls.contains(QStringLiteral("wembley-heartbeat ")));
        QVERIFY(!anyStartsWith(calls, QStringLiteral("wembley-logreplay")));
    }

    void syslogForwardsRfc5424UnderANameFromTheMac()
    {
        setStub("hostname", QStringLiteral("[ -z \"$1\" ] && echo wembley"));
        runBoot(QStringLiteral("SYSLOG_SERVER=logs.example.lan\n"));
        const QString remote = lines(syslogConf()).value(1);
        const QString version = QStringLiteral("rel1 %1 ").arg(unameRelease());
        QVERIFY2(remote.startsWith(QStringLiteral("*.info\t@logs.example.lan:514\t;RFC5424,hostname=wembley-123456,"
                                                  "sd=[origin software=\"wembley\" swVersion=\"") +
                                   version),
                 qPrintable(remote));
        QVERIFY(remote.endsWith(u"\"]"));
    }

    void theBootLogReplayGetsTheServerNameAndVersion()
    {
        setStub("hostname", QStringLiteral("[ -z \"$1\" ] && echo kitchen; exit 0"));
        runBoot(QStringLiteral("HOSTNAME=kitchen\nSYSLOG_SERVER=logs.lan\n"));
        QStringList replay;
        for (const QString &c : calls)
            if (c.startsWith(u"wembley-logreplay"))
                replay << c;
        const QString build = run({QStringLiteral("uname"), QStringLiteral("-v")},
                                  {{QStringLiteral("PATH"), QStringLiteral("/usr/bin:/bin")}})
                                  .out.split(u' ', Qt::SkipEmptyParts)
                                  .value(0)
                                  .trimmed();
        QCOMPARE(replay, QStringList{QStringLiteral("wembley-logreplay logs.lan:514 kitchen rel1 %1 %2")
                                         .arg(unameRelease(), build)});
    }

    void bootLogReplayFailureIsOnlyLogged()
    {
        setStub("wembley-logreplay", QStringLiteral("exit 1"));
        runBoot(QStringLiteral("SYSLOG_SERVER=logs.lan\n"));
        QVERIFY(out.contains(u"could not start the boot log replay"));
        QCOMPARE(calls.last(), kWatchdog);
    }

    void syslogUsesTheConfiguredHostnameAndPort()
    {
        setStub("hostname", QStringLiteral("[ -z \"$1\" ] && echo kitchen; exit 0"));
        runBoot(QStringLiteral("HOSTNAME=kitchen\nSYSLOG_SERVER=192.168.1.5:1514\n"));
        QVERIFY(syslogConf().contains(u"\t@192.168.1.5:1514\t;RFC5424,hostname=kitchen,"));
    }

    void syslogNameWithoutAFactoryMacIsTheHostname()
    {
        setStub("hostname", QStringLiteral("[ -z \"$1\" ] && echo wembley"));
        setStub("wembley-mac", QStringLiteral("exit 1"));
        runBoot(QStringLiteral("SYSLOG_SERVER=logs\n"));
        QVERIFY(syslogConf().contains(u";RFC5424,hostname=wembley,"));
    }

    void invalidSyslogServerKeepsLoggingLocal()
    {
        for (const char *bad : {"-logs", "logs:0", "logs:70000", "logs:", "lo gs", "logs..lan"}) {
            runBoot(QStringLiteral("SYSLOG_SERVER=%1\n").arg(QString::fromLatin1(bad)));
            QVERIFY2(out.contains(u"invalid SYSLOG_SERVER"), bad);
            QVERIFY2(!syslogConf().contains(u'@'), bad);
        }
    }

    void messagesBeforeSyslogdAreSentOnceItRuns()
    {
        runBoot(QStringLiteral("HOSTNAME=-bad\n"));
        QVERIFY(out.contains(u"invalid HOSTNAME"));
        QVERIFY(readText(work + QStringLiteral("/logged")).contains(u"invalid HOSTNAME, keeping the default"));
        QVERIFY(!exists(work + QStringLiteral("/wembley-boot.early")));
    }

    void messagesAfterSyslogdGoToLogger()
    {
        setStub("watchdog", QStringLiteral("exit 1"));
        runBoot(QString());
        QVERIFY(calls.contains(QStringLiteral("logger -t wembley-boot could not start the watchdog")));
    }

    void syslogdFailureIsOnlyLoggedAndNoHeartbeatRuns()
    {
        setStub("syslogd", QStringLiteral("exit 1"));
        runBoot(QString());
        QVERIFY(out.contains(u"could not start syslogd"));
        QVERIFY(!anyStartsWith(calls, QStringLiteral("wembley-heartbeat")));
        QVERIFY(!anyStartsWith(calls, QStringLiteral("logger")));
        QCOMPARE(calls.last(), kWatchdog);
    }

    void syslogStartsWithoutData()
    {
        setStub("mount", QStringLiteral("exit 32"));
        runBoot(QStringLiteral("SYSLOG_SERVER=logs\n"));
        QVERIFY(anyStartsWith(calls, QStringLiteral("syslogd -s")));
        QVERIFY(!syslogConf().contains(u'@'));
    }

    void ntpdUsesThePoolByDefaultOrTheConfiguredServer()
    {
        runBoot(QString());
        QVERIFY(calls.contains(QStringLiteral("ntpd -p pool.ntp.org")));
        runBoot(QStringLiteral("NTP_SERVER=192.168.1.1\n"));
        QVERIFY(calls.contains(QStringLiteral("ntpd -p 192.168.1.1")));
    }

    void invalidNtpServerKeepsThePool()
    {
        for (const char *bad : {"ntp:123", "-ntp", "n tp"}) {
            runBoot(QStringLiteral("NTP_SERVER=%1\n").arg(QString::fromLatin1(bad)));
            QVERIFY2(out.contains(u"invalid NTP_SERVER"), bad);
            QVERIFY2(calls.contains(QStringLiteral("ntpd -p pool.ntp.org")), bad);
        }
    }

    void wpaSupplicantNeverLogsToSyslog()
    {
        // Its log can repeat the passphrase, so it stays in its own file in RAM.
        runBoot(QStringLiteral("WIFI_SSID=net\nWIFI_PSK=passphrase1\n"));
        int n = 0;
        for (const QString &c : calls) {
            if (!c.startsWith(u"wpa_supplicant"))
                continue;
            ++n;
            QVERIFY(!c.contains(u" -s"));
            QVERIFY(c.contains(u" -f "));
        }
        QVERIFY(n > 0);
    }

    void aSettingsTrialStartsItsWatchOnlyWhenPending()
    {
        runBoot(QStringLiteral("NETWORK=wired\n"));
        QVERIFY(!anyStartsWith(calls, QStringLiteral("wembley-config")));
        writeText(data + QStringLiteral("/wembley.conf.trial"), QString());
        runBoot();
        QVERIFY(calls.contains(QStringLiteral("wembley-config trial-watch")));
        QVERIFY(out.contains(u"settings trial pending"));
        // After the network, so a rollback can't come before the unit could be reached.
        QVERIFY(calls.indexOf(QStringLiteral("wembley-config trial-watch")) > calls.indexOf(QRegularExpression(QStringLiteral("^udhcpc"))));
        QVERIFY(calls.contains(kWatchdog));
    }

    void aSettingsTrialFailureIsOnlyLogged()
    {
        writeText(data + QStringLiteral("/wembley.conf.trial"), QString());
        setStub("wembley-config", QStringLiteral("exit 1"));
        runBoot(QStringLiteral("NETWORK=wired\n"));
        QVERIFY(out.contains(u"could not start the settings trial"));
        QVERIFY(calls.contains(kWatchdog));
    }

    void aMissingConfigLibraryBootsOnDefaults()
    {
        runBoot(QStringLiteral("HOSTNAME=kitchen\nWIFI_SSID=net\nWIFI_PSK=secret-passphrase\n"),
                {{QStringLiteral("WEMBLEY_CONF_LIB"), work + QStringLiteral("/missing.sh")}});
        QVERIFY(out.contains(u"missing, ignoring wembley.conf"));
        QVERIFY(!anyStartsWith(calls, QStringLiteral("hostname kitchen")));
        QVERIFY(!anyStartsWith(calls, QStringLiteral("wpa_supplicant")));
        QVERIFY(anyStartsWith(calls, QStringLiteral("dropbear ")));
        QVERIFY(anyStartsWith(calls, QStringLiteral("udhcpc")));
        QVERIFY(calls.contains(kWatchdog));
        QVERIFY(!out.contains(u"secret-passphrase"));
    }

    void ntpdFailureIsOnlyLogged()
    {
        setStub("ntpd", QStringLiteral("exit 1"));
        runBoot(QString());
        QVERIFY(out.contains(u"could not start ntpd"));
        QCOMPARE(calls.last(), kWatchdog);
    }
};

// --- udhcpc.script: what it adds and removes, not real routing ------------------------------

class UdhcpcScriptTest : public QObject {
    Q_OBJECT

    std::unique_ptr<QTemporaryDir> m_tmp;
    QString work;

    QStringList runEvent(const char *event, const Env &vars)
    {
        QFile::remove(work + QStringLiteral("/calls"));
        Env env{{QStringLiteral("PATH"), work + QStringLiteral(":/usr/bin:/bin")},
                {QStringLiteral("WORK"), work},
                {QStringLiteral("WEMBLEY_RUN"), work}};
        for (auto it = vars.cbegin(); it != vars.cend(); ++it)
            env.insert(it.key(), it.value());
        const Result r = run({QStringLiteral("sh"), script("udhcpc.script"), QString::fromLatin1(event)}, env);
        [&] { QCOMPARE(r.code, 0); }();
        return lines(readText(work + QStringLiteral("/calls")));
    }

    QString resolv() const { return readText(work + QStringLiteral("/resolv.conf")); }

    static Env lease(const char *iface, const char *ip, const char *mask, const char *router = nullptr,
                     const char *dns = nullptr, const char *domain = nullptr)
    {
        Env e{{QStringLiteral("interface"), QString::fromLatin1(iface)},
              {QStringLiteral("ip"), QString::fromLatin1(ip)},
              {QStringLiteral("mask"), QString::fromLatin1(mask)}};
        if (router)
            e.insert(QStringLiteral("router"), QString::fromLatin1(router));
        if (dns)
            e.insert(QStringLiteral("dns"), QString::fromLatin1(dns));
        if (domain)
            e.insert(QStringLiteral("domain"), QString::fromLatin1(domain));
        return e;
    }

private slots:
    void init()
    {
        m_tmp = std::make_unique<QTemporaryDir>();
        work = m_tmp->path();
        writeExec(work + QStringLiteral("/ip"), stub(QStringLiteral("ip"), QString()));
    }

    void cleanup() { m_tmp.reset(); }

    void leaseIsAddedBesideStaticAddresses()
    {
        const QStringList calls =
            runEvent("bound", lease("br0", "192.168.1.50", "24", "192.168.1.1", "192.168.1.1 9.9.9.9", "lan"));
        QCOMPARE(calls, (QStringList{QStringLiteral("ip addr replace 192.168.1.50/24 dev br0 metric 10"),
                                     QStringLiteral("ip route del default dev br0"),
                                     QStringLiteral("ip route add default via 192.168.1.1 dev br0 metric 10")}));
        QCOMPARE(resolv(), QStringLiteral("search lan # br0\nnameserver 192.168.1.1 # br0\n"
                                          "nameserver 9.9.9.9 # br0\n"));
        for (const QString &c : calls)
            QVERIFY(!c.contains(u"flush") && !c.contains(u"169.254"));
    }

    void wifiHasTheHigherMetricAndItsOwnDns()
    {
        runEvent("bound", lease("br0", "192.168.1.50", "24", "192.168.1.1", "192.168.1.1"));
        const QStringList calls = runEvent("bound", lease("wlan0", "192.168.1.60", "24", "192.168.1.1", "192.168.1.2"));
        QVERIFY(calls.contains(QStringLiteral("ip addr replace 192.168.1.60/24 dev wlan0 metric 20")));
        QVERIFY(calls.contains(QStringLiteral("ip route add default via 192.168.1.1 dev wlan0 metric 20")));
        QCOMPARE(resolv(), QStringLiteral("nameserver 192.168.1.1 # br0\nnameserver 192.168.1.2 # wlan0\n"));
    }

    void aNewAddressReplacesOnlyTheOldLease()
    {
        runEvent("bound", lease("wlan0", "10.0.0.5", "16", "10.0.0.1"));
        QStringList calls = runEvent("renew", lease("wlan0", "10.0.0.6", "16", "10.0.0.1"));
        QVERIFY(calls.contains(QStringLiteral("ip addr del 10.0.0.5/16 dev wlan0")));
        QVERIFY(calls.contains(QStringLiteral("ip addr replace 10.0.0.6/16 dev wlan0 metric 20")));
        calls = runEvent("renew", lease("wlan0", "10.0.0.6", "16", "10.0.0.1"));
        QVERIFY(!anyStartsWith(calls, QStringLiteral("ip addr del")));
    }

    void deconfigDropsOnlyItsOwnLease()
    {
        runEvent("bound", lease("br0", "192.168.1.50", "24", "192.168.1.1", "1.1.1.1"));
        runEvent("bound", lease("wlan0", "192.168.1.60", "24", nullptr, "1.0.0.1"));
        const Env br0{{QStringLiteral("interface"), QStringLiteral("br0")}};
        QCOMPARE(runEvent("deconfig", br0),
                 (QStringList{QStringLiteral("ip link set br0 up"), QStringLiteral("ip addr del 192.168.1.50/24 dev br0"),
                              QStringLiteral("ip route del default dev br0")}));
        QCOMPARE(resolv(), QStringLiteral("nameserver 1.0.0.1 # wlan0\n"));
        QCOMPARE(runEvent("deconfig", br0),
                 (QStringList{QStringLiteral("ip link set br0 up"), QStringLiteral("ip route del default dev br0")}));
    }
};

// --- wembley-frontpanel ---------------------------------------------------------------------

class FrontpanelRunnerTest : public QObject {
    Q_OBJECT

private slots:
    void cleanup() { killGroups(); }

    void restartsAndKeepsOneRunsLog()
    {
        QTemporaryDir tmp;
        const QString work = tmp.path();
        // Fails twice, then runs.
        writeExec(work + QStringLiteral("/panel"),
                  QStringLiteral("#!/bin/sh\necho x >> \"$WORK/runs\"\necho started\n"
                                 "[ \"$(wc -l < \"$WORK/runs\")\" -ge 3 ] && exec sleep 30\nexit 1\n"));
        const Env env{{QStringLiteral("PATH"), QStringLiteral("/usr/bin:/bin")},
                      {QStringLiteral("WORK"), work},
                      {QStringLiteral("WEMBLEY_RUNTIME"), work},
                      {QStringLiteral("WEMBLEY_PANEL_BIN"), work + QStringLiteral("/panel")},
                      {QStringLiteral("WEMBLEY_PANEL_DELAY"), QStringLiteral("0")}};
        QCOMPARE(startDetached({QStringLiteral("sh"), script("wembley-frontpanel")}, env), 0);
        const QString log = work + QStringLiteral("/frontpanel.log");
        waitFor([&] {
            return readText(work + QStringLiteral("/runs")).split(u'\n', Qt::SkipEmptyParts).size() == 3 &&
                   readText(log) == u"started\n";
        });
        QCOMPARE(readText(log), QStringLiteral("started\n"));
        killGroups();
    }
};

// --- wembley-netcheck in virtual minutes: the stubbed sleep counts checks -------------------

class NetcheckTest : public QObject {
    Q_OBJECT

    std::unique_ptr<QTemporaryDir> m_tmp;
    std::unique_ptr<QProcess> m_daemon;
    QList<QPair<QString, QString>> m_calls;   // (check number, call)
    QString m_log;
    bool m_udhcpcSignalled = false;

    // Actions as (check number, what). down: first and last check without a router.
    QList<QPair<int, QString>> simulate(int checks, QPair<int, int> down, int uptime = 7200, const QString &ping = {},
                                        const QString &route = QStringLiteral("default via 10.0.0.1 metric 20"))
    {
        m_tmp = std::make_unique<QTemporaryDir>();
        const QString work = m_tmp->path();
        const QString stubs = work + QStringLiteral("/bin");
        QDir().mkpath(stubs);
        const QString isUp = QStringLiteral("n=$(cat \"$WORK/n\"); [ \"$n\" -lt %1 ] || [ \"$n\" -gt %2 ]")
                                 .arg(down.first)
                                 .arg(down.second);
        const QList<QPair<QString, QString>> bodies{
            // The interval advances one check; after the last, stop the loop.
            {QStringLiteral("sleep"), QStringLiteral("[ \"$1\" = 60 ] || exit 0\nn=$(($(cat \"$WORK/n\") + 1))\n"
                                                     "[ \"$n\" -gt %1 ] && { touch \"$WORK/done\"; exec /bin/sleep 30; }\n"
                                                     "echo \"$n\" > \"$WORK/n\"")
                                          .arg(checks)},
            {QStringLiteral("ping"), ping.isEmpty() ? isUp : ping},
            {QStringLiteral("arping"), isUp},
            {QStringLiteral("ip"), QStringLiteral("[ \"$1\" = route ] && echo \"%1\"; exit 0").arg(route)},
            // Nothing here may reach the host's own programs.
            {QStringLiteral("killall"), QStringLiteral("[ \"$1\" = -0 ] && exit 1; exit 0")},
            {QStringLiteral("iw"), QString()},
            {QStringLiteral("wpa_supplicant"), QString()},
            {QStringLiteral("reboot"), QString()},
            {QStringLiteral("logger"), QString()},
        };
        for (const auto &b : bodies)
            writeExec(stubs + u'/' + b.first,
                      QStringLiteral("#!/bin/sh\necho \"$(cat \"$WORK/n\") %1 $*\" >> \"$WORK/calls\"\n%2\n")
                          .arg(b.first, b.second));
        writeText(work + QStringLiteral("/n"), QStringLiteral("0\n"));
        writeText(work + QStringLiteral("/uptime"), QStringLiteral("%1.25 1.00\n").arg(uptime));
        m_daemon = std::make_unique<QProcess>();   // stands in for udhcpc
        m_daemon->start(QStringLiteral("/bin/sleep"), {QStringLiteral("30")});
        m_daemon->waitForStarted();
        writeText(work + QStringLiteral("/udhcpc.wlan0.pid"), QStringLiteral("%1\n").arg(m_daemon->processId()));
        const Env env{{QStringLiteral("PATH"), stubs + QStringLiteral(":/usr/bin:/bin")},
                      {QStringLiteral("WORK"), work},
                      {QStringLiteral("WEMBLEY_RUN"), work},
                      {QStringLiteral("WEMBLEY_RUNTIME"), work},
                      {QStringLiteral("WEMBLEY_UPTIME"), work + QStringLiteral("/uptime")}};
        [&] { QCOMPARE(startDetached({QStringLiteral("sh"), script("wembley-netcheck")}, env), 0); }();   // returns at once
        const bool done = waitFor([&] { return exists(work + QStringLiteral("/done")); }, 300);
        [&] { QVERIFY(done); }();
        m_calls.clear();
        for (const QString &c : lines(readText(work + QStringLiteral("/calls"))))
            m_calls.append({c.section(u' ', 0, 0), c.section(u' ', 1)});
        m_log = readText(work + QStringLiteral("/netcheck.log"));
        m_udhcpcSignalled = m_daemon->waitForFinished(100);
        QList<QPair<int, QString>> actions;
        for (const auto &c : std::as_const(m_calls)) {
            const QString first = c.second.section(u' ', 0, 0, QString::SectionSkipEmpty);
            if (first == u"wpa_supplicant")
                actions.append({c.first.toInt(), QStringLiteral("wifi")});
            else if (first == u"reboot")
                actions.append({c.first.toInt(), QStringLiteral("reboot")});
        }
        return actions;
    }

    using Actions = QList<QPair<int, QString>>;
    static QPair<int, QString> wifi(int n) { return {n, QStringLiteral("wifi")}; }
    static QPair<int, QString> reboot(int n) { return {n, QStringLiteral("reboot")}; }

private slots:
    void cleanup()
    {
        killGroups();
        if (m_daemon) {
            m_daemon->kill();
            m_daemon->waitForFinished(2000);
            m_daemon.reset();
        }
        m_tmp.reset();
    }

    void aWorkingNetworkIsLeftAlone()
    {
        QCOMPARE(simulate(70, {999, 999}), Actions{});
        QCOMPARE(m_log, QString());
    }

    void aShortOutageDoesNothing()
    {
        QCOMPARE(simulate(20, {3, 6}), Actions{});
        QVERIFY(m_log.contains(u"answers again after 4 failed checks"));
    }

    void wifiRestartsAfterFiveMinutes()
    {
        QCOMPARE(simulate(20, {3, 8}), Actions{wifi(7)});
        QStringList calls;
        for (const auto &c : std::as_const(m_calls))
            if (c.first == u"7")
                calls << c.second;
        QList<qsizetype> order;
        for (const char *x : {"killall wpa_supplicant", "ip link set wlan0 down", "ip link set wlan0 up",
                              "wpa_supplicant -B -i wlan0 -D nl80211 -c "}) {
            qsizetype i = 0;
            while (i < calls.size() && !calls[i].startsWith(QString::fromLatin1(x)))
                ++i;
            QVERIFY2(i < calls.size(), x);
            order << i;
        }
        QVERIFY(std::is_sorted(order.begin(), order.end()));
        QVERIFY(m_udhcpcSignalled);   // DHCP was signalled
    }

    void rebootsAfterTenMinutes()
    {
        QCOMPARE(simulate(12, {3, 99}).mid(0, 2), (Actions{wifi(7), reboot(12)}));
    }

    void noRebootIfTheRouterNeverAnswered()
    {
        // As after a reboot into a router outage: no reboot loop, only Wi-Fi restarts.
        QCOMPARE(simulate(95, {0, 999}), (Actions{wifi(5), wifi(10), wifi(30), wifi(60), wifi(90)}));
    }

    void noRebootInTheFirstHour()
    {
        QCOMPARE(simulate(12, {3, 99}, 3599), (Actions{wifi(7), wifi(12)}));
    }

    void aRouterThatIgnoresPingsCountsByArp()
    {
        QCOMPARE(simulate(20, {999, 999}, 7200, QStringLiteral("exit 1")), Actions{});
    }

    void noDefaultRouteIsAFailure()
    {
        QCOMPARE(simulate(6, {999, 999}, 7200, {}, QString()), Actions{wifi(5)});
    }
};

// --- wembley-snapclient with a stubbed snapclient: arguments, restarts, log rotation --------

class SnapclientRunnerTest : public QObject {
    Q_OBJECT

private slots:
    void cleanup() { killGroups(); }

    void runsRestartsAndRotatesTheLog()
    {
        QTemporaryDir tmp;
        const QString work = tmp.path();
        // Logs 40 KiB and exits; after three runs, blocks so the loop stops.
        writeExec(work + QStringLiteral("/snapclient"),
                  QStringLiteral("#!/bin/sh\necho \"$*\" >> \"$WORK/args\"\n"
                                 "head -c 40960 /dev/zero | tr \"\\0\" x\necho\n"
                                 "[ \"$(wc -l < \"$WORK/args\")\" -ge 3 ] && sleep 30\nexit 1\n"));
        const QString stubs = work + QStringLiteral("/bin");
        QDir().mkpath(stubs);
        writeExec(stubs + QStringLiteral("/logger"),
                  QStringLiteral("#!/bin/sh\necho \"$*\" > \"$WORK/logger-args\"\ncat >> \"$WORK/syslog\"\n"));
        const Env env{{QStringLiteral("PATH"), stubs + QStringLiteral(":/usr/bin:/bin")},
                      {QStringLiteral("WORK"), work},
                      {QStringLiteral("WEMBLEY_RUNTIME"), work},
                      {QStringLiteral("WEMBLEY_SNAPCLIENT_BIN"), work + QStringLiteral("/snapclient")},
                      {QStringLiteral("WEMBLEY_SNAPCLIENT_DELAY"), QStringLiteral("0")}};
        QCOMPARE(startDetached({QStringLiteral("sh"), script("wembley-snapclient"), QStringLiteral("tcp://snap:1704"),
                                QStringLiteral("25")},
                               env),
                 0);
        const QString args = work + QStringLiteral("/args");
        waitFor([&] { return lines(readText(args)).size() >= 3; });
        const QStringList l = lines(readText(args));
        QVERIFY(l.size() >= 3);
        QCOMPARE(l[0], QStringLiteral("--logsink stderr --logfilter *:notice --player alsa:clock_steer=/data/audio-clock "
                                      "--mixer hardware:Speaker --latency 25 tcp://snap:1704"));
        QVERIFY(exists(work + QStringLiteral("/snapclient.log.old")));
        QVERIFY(QFileInfo(work + QStringLiteral("/snapclient.log")).size() <= 2 * 40962 + 200);
        // Every run also goes to syslog, with the restart notices.
        QCOMPARE(readText(work + QStringLiteral("/logger-args")).trimmed(), QStringLiteral("-t snapclient -p daemon.notice"));
        const auto restarts = [&] {
            return readText(work + QStringLiteral("/syslog")).count(u"snapclient exited (1), restarting");
        };
        waitFor([&] { return restarts() >= 2; });
        QVERIFY(restarts() >= 2);
        killGroups();
    }

    void snapclientRunsOnWhenLoggerFails()
    {
        QTemporaryDir tmp;
        const QString work = tmp.path();
        // Writes more than a pipe holds, so it would block if nothing drained the pipe.
        writeExec(work + QStringLiteral("/snapclient"),
                  QStringLiteral("#!/bin/sh\nhead -c 200000 /dev/zero | tr \"\\0\" x\necho\n"
                                 "echo done >> \"$WORK/finished\"\nsleep 30\n"));
        const QString stubs = work + QStringLiteral("/bin");
        QDir().mkpath(stubs);
        writeExec(stubs + QStringLiteral("/logger"), QStringLiteral("#!/bin/sh\nexit 1\n"));
        const Env env{{QStringLiteral("PATH"), stubs + QStringLiteral(":/usr/bin:/bin")},
                      {QStringLiteral("WORK"), work},
                      {QStringLiteral("WEMBLEY_RUNTIME"), work},
                      {QStringLiteral("WEMBLEY_SNAPCLIENT_BIN"), work + QStringLiteral("/snapclient")},
                      {QStringLiteral("WEMBLEY_SNAPCLIENT_DELAY"), QStringLiteral("0")}};
        QCOMPARE(startDetached({QStringLiteral("sh"), script("wembley-snapclient"), QStringLiteral("tcp://snap:1704"),
                                QStringLiteral("0")},
                               env),
                 0);
        waitFor([&] { return exists(work + QStringLiteral("/finished")); });
        QVERIFY(exists(work + QStringLiteral("/finished")));
        QVERIFY(QFileInfo(work + QStringLiteral("/snapclient.log")).size() > 200000);
        killGroups();
    }

    // The server's client ID is the factory MAC, whichever interface carries the stream; without
    // one, snapclient's own default.
    void theHostIdIsTheFactoryMac_data()
    {
        QTest::addColumn<QString>("macBody");
        QTest::addColumn<QString>("expected");
        QTest::newRow("factory MAC") << QStringLiteral("[ \"$1\" = 0 ] && echo 00:0e:58:12:34:56")
                                     << QStringLiteral("--mixer hardware:Speaker --hostID 00:0e:58:12:34:56 "
                                                       "--latency 0 tcp://snap:1704");
        QTest::newRow("no factory MAC") << QStringLiteral("exit 1")
                                        << QStringLiteral("--mixer hardware:Speaker --latency 0 tcp://snap:1704");
    }

    void theHostIdIsTheFactoryMac()
    {
        QFETCH(QString, macBody);
        QFETCH(QString, expected);
        QTemporaryDir tmp;
        const QString work = tmp.path();
        writeExec(work + QStringLiteral("/snapclient"),
                  QStringLiteral("#!/bin/sh\necho \"$*\" >> \"$WORK/args\"\nsleep 30\n"));
        writeExec(work + QStringLiteral("/wembley-mac"), QStringLiteral("#!/bin/sh\n") + macBody + u'\n');
        const QString stubs = work + QStringLiteral("/bin");
        QDir().mkpath(stubs);
        writeExec(stubs + QStringLiteral("/logger"), QStringLiteral("#!/bin/sh\ncat >/dev/null\n"));
        const Env env{{QStringLiteral("PATH"), stubs + QStringLiteral(":/usr/bin:/bin")},
                      {QStringLiteral("WORK"), work},
                      {QStringLiteral("WEMBLEY_RUNTIME"), work},
                      {QStringLiteral("WEMBLEY_MAC"), work + QStringLiteral("/wembley-mac")},
                      {QStringLiteral("WEMBLEY_SNAPCLIENT_BIN"), work + QStringLiteral("/snapclient")},
                      {QStringLiteral("WEMBLEY_SNAPCLIENT_DELAY"), QStringLiteral("0")}};
        QCOMPARE(startDetached({QStringLiteral("sh"), script("wembley-snapclient"), QStringLiteral("tcp://snap:1704"),
                                QStringLiteral("0")},
                               env),
                 0);
        const QString args = work + QStringLiteral("/args");
        waitFor([&] { return !readText(args).isEmpty(); });
        const QString l = lines(readText(args)).value(0);
        QVERIFY2(l.endsWith(expected), qPrintable(l));
        killGroups();
    }

    void noServerIsAUsageError()
    {
        const Result r = run({QStringLiteral("sh"), script("wembley-snapclient")},
                             {{QStringLiteral("PATH"), QStringLiteral("/usr/bin:/bin")}});
        QCOMPARE(r.code, 2);
    }
};

// --- S40network against a stubbed ip: the commands it issues, not real bridging -------------

class NetworkTest : public QObject {
    Q_OBJECT

    QString out;
    QStringList calls;

    void runStart(const QString &ipBody, const QString &macBody = kFactoryMac)
    {
        QTemporaryDir tmp;
        const QString work = tmp.path();
        writeExec(work + QStringLiteral("/ip"), stub(QStringLiteral("ip"), ipBody));
        writeExec(work + QStringLiteral("/wembley-mac"), stub(QStringLiteral("wembley-mac"), macBody));
        const Result r = run({QStringLiteral("sh"), script("S40network"), QStringLiteral("start")},
                             {{QStringLiteral("PATH"), work + QStringLiteral(":/usr/bin:/bin")},
                              {QStringLiteral("WORK"), work},
                              {QStringLiteral("WEMBLEY_MAC"), work + QStringLiteral("/wembley-mac")}});
        out = r.out;
        calls = lines(readText(work + QStringLiteral("/calls")));
    }

    qsizetype at(const QString &call) const
    {
        const qsizetype i = calls.indexOf(call);
        if (i < 0)
            qWarning("missing call: %s", qPrintable(call));
        return i;
    }

private slots:
    void portsAndBridgeGetTheFactoryMacBeforeComingUp()
    {
        runStart(QString());
        QVERIFY(out.contains(u"OK"));
        QVERIFY(calls.contains(QStringLiteral("wembley-mac 0")));
        for (const char *dev : {"eth0", "eth1", "br0"}) {
            const qsizetype setMac = at(QStringLiteral("ip link set %1 address 00:0e:58:12:34:56").arg(QLatin1StringView(dev)));
            const qsizetype up = at(QStringLiteral("ip link set %1 up").arg(QLatin1StringView(dev)));
            QVERIFY(setMac >= 0 && up >= 0 && setMac < up);
        }
        QVERIFY(at(QStringLiteral("ip link set br0 address 00:0e:58:12:34:56")) <
                at(QStringLiteral("ip link set eth0 master br0")));
    }

    void noFactoryMacKeepsThePlaceholder()
    {
        runStart(QString(), QStringLiteral("exit 1"));
        QVERIFY(out.contains(u"no factory MAC"));
        QVERIFY(out.contains(u"OK"));
        for (const QString &c : calls)
            QVERIFY(!c.contains(u" address "));
        QVERIFY(calls.contains(QStringLiteral("ip addr add 169.254.1.1/16 dev br0")));
    }

    void aPortRefusingTheMacStillComesUp()
    {
        runStart(QStringLiteral("[ \"$*\" = \"link set eth0 address 00:0e:58:12:34:56\" ] && exit 2; exit 0"));
        QVERIFY(out.contains(u"could not set eth0's MAC"));
        QVERIFY(out.contains(u"OK"));
        QVERIFY(calls.contains(QStringLiteral("ip link set eth1 address 00:0e:58:12:34:56")));
        QVERIFY(calls.contains(QStringLiteral("ip link set eth0 master br0")));
    }

    void withoutABridgeThePortsStillGetTheMac()
    {
        runStart(kNoBridge);
        QVERIFY(calls.contains(QStringLiteral("ip link set eth1 address 00:0e:58:12:34:56")));
        QVERIFY(!calls.contains(QStringLiteral("ip link set br0 address 00:0e:58:12:34:56")));
    }

    void bothPortsJoinTheBridgeWithStp()
    {
        runStart(QString());
        QVERIFY(out.contains(u"OK"));
        QVERIFY(calls.contains(QStringLiteral("ip link set lo up")));
        QVERIFY(calls.contains(QStringLiteral("ip link add br0 type bridge stp_state 1 forward_delay 200 "
                                              "hello_time 200 max_age 600")));
        QVERIFY(calls.contains(QStringLiteral("ip link set eth0 master br0")));
        QVERIFY(calls.contains(QStringLiteral("ip link set eth1 master br0")));
        QVERIFY(calls.contains(QStringLiteral("ip addr add 169.254.1.1/16 dev br0")));
    }

    void noBridgeSupportFallsBackToEth1()
    {
        runStart(kNoBridge);
        QVERIFY(out.contains(u"OK"));
        QVERIFY(calls.contains(QStringLiteral("ip addr add 169.254.1.1/16 dev eth1")));
        QVERIFY(!calls.contains(QStringLiteral("ip link set eth0 up")));
    }

    void aPortFailingKeepsTheOtherAndTheAddress()
    {
        runStart(QStringLiteral("[ \"$*\" = \"link set eth0 up\" ] && exit 2; exit 0"));
        QVERIFY(out.contains(u"OK"));
        QVERIFY(calls.contains(QStringLiteral("ip link set eth1 master br0")));
        QVERIFY(calls.contains(QStringLiteral("ip addr add 169.254.1.1/16 dev br0")));
    }

    void addressFailureReportsFail()
    {
        runStart(QStringLiteral("case \"$*\" in \"addr add\"*) exit 2 ;; esac"));
        QVERIFY(out.contains(u"FAIL"));
    }
};

// --- wembley-heartbeat --once against a recorded amp state and stubbed tools ---------------

class HeartbeatTest : public QObject {
    Q_OBJECT

    static constexpr const char *kAmpState =
        "phase RUNNING gen 7 step 3 dead 0 live 1 armed 0\n"
        "latched 0 shutdown_pending 0 user_mute 0 thermal 0 wanted 1 trips 2\n"
        "temps cpu 38.2 cpu2 19.7 audio 41.1 trip 80 cool 65\n";

    QMap<QString, QString> status(bool wifiUp = true)
    {
        QTemporaryDir tmp;
        const QString work = tmp.path();
        const QString stubs = work + QStringLiteral("/bin");
        QDir().mkpath(stubs);
        const QList<QPair<QString, QString>> bodies{
            {QStringLiteral("wembley-mac"), QStringLiteral("echo 00:0e:58:12:34:56")},
            {QStringLiteral("amixer"), QStringLiteral("case \"$*\" in *Trim*) echo \"  : values=142\" ;;"
                                                      " *) echo \"  Front Left: Playback 65 [52%] [-30.50dB] [on]\" ;; esac")},
            {QStringLiteral("ip"), QStringLiteral("echo \"3: wlan0: <UP> mtu 1500 state %1\"")
                                       .arg(wifiUp ? QStringLiteral("UP") : QStringLiteral("DOWN"))},
            {QStringLiteral("iw"), QStringLiteral("printf \"Connected to 02:00:00:00:00:01 (on wlan0)\\n\\tSSID: secretnet\\n"
                                                  "\\tsignal: -53 dBm\\n\"")},
        };
        for (const auto &b : bodies)
            writeExec(stubs + u'/' + b.first, QStringLiteral("#!/bin/sh\n%1\n").arg(b.second));
        writeText(work + QStringLiteral("/state"), QString::fromLatin1(kAmpState));
        writeText(work + QStringLiteral("/fault"), QStringLiteral("0\n"));
        writeText(work + QStringLiteral("/release"), QStringLiteral("rel1\n"));
        writeText(work + QStringLiteral("/snapclient.log"), QStringLiteral("Connected to x\nXRUN\nConnected to x\n"));
        writeText(work + QStringLiteral("/netcheck.log"), QStringLiteral("120 router not answering\n"));
        const Result r = run({QStringLiteral("sh"), script("wembley-heartbeat"), QStringLiteral("--once")},
                             {{QStringLiteral("PATH"), stubs + QStringLiteral(":/usr/bin:/bin")},
                              {QStringLiteral("WEMBLEY_RUNTIME"), work},
                              {QStringLiteral("WEMBLEY_AMP_STATE"), work + QStringLiteral("/state")},
                              {QStringLiteral("WEMBLEY_AMP_FAULT"), work + QStringLiteral("/fault")},
                              {QStringLiteral("WEMBLEY_RELEASE"), work + QStringLiteral("/release")},
                              {QStringLiteral("WEMBLEY_MAC"), stubs + QStringLiteral("/wembley-mac")}});
        [&] { QCOMPARE(r.code, 0); }();
        QMap<QString, QString> fields;
        for (const QString &f : r.out.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts))
            fields.insert(f.section(u'=', 0, 0), f.section(u'=', 1));
        return fields;
    }

private slots:
    void fields()
    {
        const auto f = status();
        const QList<QPair<const char *, const char *>> want{
            {"release", "rel1"}, {"mac", "00:0e:58:12:34:56"}, {"cpu", "38.2"}, {"cpu2", "19.7"},
            {"audio", "41.1"}, {"amp", "RUNNING"}, {"amp_trips", "2"}, {"amp_fault", "0"},
            {"trim", "142"}, {"volume", "-30.50dB"}, {"wifi_dbm", "-53"}, {"xruns", "1"},
            {"connects", "2"}, {"netcheck", "1"}};
        for (const auto &w : want)
            QVERIFY2(f.value(QString::fromLatin1(w.first)) == QString::fromLatin1(w.second), w.first);
        for (const char *key : {"up", "kernel", "load", "mem_kb", "stream"})
            QVERIFY2(f.contains(QString::fromLatin1(key)), key);
        QVERIFY(!f.contains(QStringLiteral("trip")));
        QVERIFY(!f.contains(QStringLiteral("cool")));
    }

    void neverTheNetworkName()
    {
        const auto f = status();
        for (auto it = f.cbegin(); it != f.cend(); ++it)
            QVERIFY(!it.key().contains(u"secretnet") && !it.value().contains(u"secretnet"));
    }

    void noWifiFieldWhileWifiIsDown()
    {
        QVERIFY(!status(false).contains(QStringLiteral("wifi_dbm")));
    }
};

// --- wembley-logreplay against a recorded local log and kernel log, in the foreground -------

class LogReplayTest : public QObject {
    Q_OBJECT

    static constexpr qint64 kNow = 1797670000;
    static constexpr double kUptime = 100.5;   // so the boot was at kNow - 100.5
    const QString sd = QStringLiteral("[origin software=\"wembley\" swVersion=\"rel1 6.18.68 #1\"]");

    // As the Python test: the same double arithmetic, rounded half to even.
    static QString iso(double sinceBoot)
    {
        const double t = double(kNow) - kUptime + sinceBoot;
        const qint64 whole = qint64(t);
        const auto micros = qint64(std::nearbyint((t - double(whole)) * 1e6));
        return QDateTime::fromSecsSinceEpoch(whole, QTimeZone::UTC).toString(QStringLiteral("yyyy-MM-ddTHH:mm:ss")) +
               QString::asprintf(".%06lldZ", static_cast<long long>(micros));
    }

    static QString e(double s) { return QString::asprintf("1970-01-01T00:00:%09.6f+00:00", s); }

    QStringList bootLog() const
    {
        return {
            e(10.0001) + QStringLiteral(" wembley-den syslogd 88 - - syslogd v2.8.0: restart."),
            e(10.0002) + QStringLiteral(" wembley-den syslogd 88 - - Failed resolving 'logs.lan:514': Temporary failure"),
            e(12.5) + QStringLiteral(" wembley-den wembley-boot - - - invalid HOSTNAME, keeping the default"),
            e(20) + QStringLiteral(" wembley-den kernel - - - wlan0: associated"),
            e(25) + QStringLiteral(" wembley-den syslogd 88 - - Successfully resolved 'logs.lan:514', initiating forwarding."),
            e(26) + QStringLiteral(" wembley-den snapclient - - - Connected to  server"),
            iso(40).chopped(1) + QStringLiteral("+00:00 wembley-den ntpd 120 - - setting time"),
            iso(50).chopped(1) + QStringLiteral("+00:00 wembley-den snapclient - - - after the clock was set"),
        };
    }

    const QStringList kmsg{QStringLiteral("6,1,5000000,-;Linux version 6.18.68"),
                           QStringLiteral("7,2,6000000,-;a debug message"),
                           QStringLiteral(" SUBSYSTEM=platform"),
                           QStringLiteral("3,3,30000000,-;eth1:\\x09transmit timeout"),
                           QStringLiteral("6,4,45000000,-;after the clock was set")};

    struct Replay {
        int status = -1;
        std::optional<QStringList> sent;
        std::optional<QString> args;
        QString logged;
    };

    Replay replay(const QStringList &messages, const QStringList &kmsgLines, int tries = 1, bool kmsgStaysOpen = false)
    {
        QTemporaryDir tmp;
        const QString work = tmp.path();
        const QString stubs = work + QStringLiteral("/bin");
        QDir().mkpath(stubs);
        const QList<QPair<QString, QString>> bodies{
            {QStringLiteral("date"), QStringLiteral("echo %1").arg(kNow)},
            {QStringLiteral("logger"), QStringLiteral("echo \"$*\" >> \"$WORK/logged\"")},
            // The poll waits are skipped; the kernel log read keeps a real (shortened) limit.
            {QStringLiteral("sleep"), QStringLiteral("[ \"$1\" = 3 ] && exec /bin/sleep 1; exit 0")},
            {QStringLiteral("udpsend"), QStringLiteral("echo \"$*\" > \"$WORK/udpsend-args\"; cat > \"$WORK/sent\"")},
        };
        for (const auto &b : bodies)
            writeExec(stubs + u'/' + b.first, QStringLiteral("#!/bin/sh\n%1\n").arg(b.second));
        const auto joined = [](const QStringList &l) {
            QString s;
            for (const QString &x : l)
                s += x + u'\n';
            return s;
        };
        writeText(work + QStringLiteral("/messages"), joined(messages));
        const QString kmsgPath = work + QStringLiteral("/kmsg");
        int fifo = -1;
        QProcess writer;
        if (kmsgStaysOpen) {
            // Like /dev/kmsg, a read past the last record waits instead of ending. Opened
            // read-write here, which doesn't wait for a reader (Linux), and kept open.
            ::mkfifo(kmsgPath.toLocal8Bit().constData(), 0600);
            fifo = ::open(kmsgPath.toLocal8Bit().constData(), O_RDWR);
            writeText(work + QStringLiteral("/kmsg-data"), joined(kmsgLines));
            writer.start(QStringLiteral("sh"), {QStringLiteral("-c"), QStringLiteral("cat \"$1\" > \"$2\"; exec sleep 30"),
                                               QStringLiteral("sh"), work + QStringLiteral("/kmsg-data"), kmsgPath});
            writer.waitForStarted();
        } else {
            writeText(kmsgPath, joined(kmsgLines));
        }
        writeText(work + QStringLiteral("/uptime"), QStringLiteral("%1 50.00\n").arg(kUptime));
        const Result r = run({QStringLiteral("sh"), script("wembley-logreplay"), QStringLiteral("logs.lan:514"),
                              QStringLiteral("wembley-den"), QStringLiteral("rel1 6.18.68 #1")},
                             {{QStringLiteral("PATH"), stubs + QStringLiteral(":/usr/bin:/bin")},
                              {QStringLiteral("WORK"), work},
                              {QStringLiteral("WEMBLEY_RUNTIME"), work},
                              {QStringLiteral("WEMBLEY_KMSG"), kmsgPath},
                              {QStringLiteral("WEMBLEY_UPTIME"), work + QStringLiteral("/uptime")},
                              {QStringLiteral("WEMBLEY_UDPSEND"), stubs + QStringLiteral("/udpsend")},
                              {QStringLiteral("WEMBLEY_REPLAY_FOREGROUND"), QStringLiteral("1")},
                              {QStringLiteral("WEMBLEY_REPLAY_TRIES"), QString::number(tries)}},
                             20000);
        if (kmsgStaysOpen) {
            writer.kill();
            writer.waitForFinished(2000);
            ::close(fifo);
        }
        Replay result;
        result.status = r.code;
        if (exists(work + QStringLiteral("/sent")))
            result.sent = lines(readText(work + QStringLiteral("/sent")));
        if (exists(work + QStringLiteral("/udpsend-args")))
            result.args = readText(work + QStringLiteral("/udpsend-args")).trimmed();
        result.logged = readText(work + QStringLiteral("/logged"));
        [&] { QCOMPARE(QDir(work).entryList({QStringLiteral("logreplay*")}, QDir::AllEntries | QDir::Hidden), QStringList()); }();
        return result;
    }

private slots:
    void sendsWhatCameBeforeForwardingWithItsRealTime()
    {
        const Replay r = replay(bootLog(), kmsg);
        QCOMPARE(r.status, 0);
        QCOMPARE(r.args.value_or(QString()), QStringLiteral("logs.lan 514"));
        QVERIFY(r.sent);
        const QStringList want{
            QStringLiteral("<13>1 %1 wembley-den syslogd 88 boot-replay %2 syslogd v2.8.0: restart.").arg(iso(10.0001), sd),
            QStringLiteral("<13>1 %1 wembley-den syslogd 88 boot-replay %2 Failed resolving 'logs.lan:514': Temporary failure")
                .arg(iso(10.0002), sd),
            QStringLiteral("<13>1 %1 wembley-den wembley-boot - boot-replay %2 invalid HOSTNAME, keeping the default")
                .arg(iso(12.5), sd),
            QStringLiteral("<13>1 %1 wembley-den syslogd 88 boot-replay %2 Successfully resolved 'logs.lan:514', "
                           "initiating forwarding.")
                .arg(iso(25), sd),
            // After forwarding began but before the clock was set: sent with a 1970 time, so lost.
            QStringLiteral("<13>1 %1 wembley-den snapclient - boot-replay %2 Connected to  server").arg(iso(26), sd),
            // Kernel lines come from the kernel log with their own priority; no debug.
            QStringLiteral("<6>1 %1 wembley-den kernel - boot-replay %2 Linux version 6.18.68").arg(iso(5), sd),
            QStringLiteral("<3>1 %1 wembley-den kernel - boot-replay %2 eth1: transmit timeout").arg(iso(30), sd),
        };
        QCOMPARE(*r.sent, want);
        QVERIFY(r.logged.contains(u"-t wembley-logreplay sent 7 boot log lines"));
    }

    void waitsForForwarding()
    {
        QStringList log;
        for (const QString &line : bootLog())
            if (!line.contains(u"initiating forwarding"))
                log << line;
        const Replay r = replay(log, kmsg, 3);
        QCOMPARE(r.status, 1);
        QVERIFY(!r.sent);
        QVERIFY(r.logged.contains(u"boot log not sent"));
    }

    void withoutASetClockInTheLogNothingIsSent()
    {
        QStringList log;
        for (const QString &line : bootLog())
            if (!line.startsWith(u'2'))
                log << line;
        const Replay r = replay(log, kmsg);
        QCOMPARE(r.status, 1);
        QVERIFY(!r.sent);
        QVERIFY(r.logged.contains(u"could not find where forwarding began"));
    }

    void aKernelLogThatDoesNotEndIsCutOff()
    {
        QElapsedTimer timer;
        timer.start();
        const Replay r = replay(bootLog(), kmsg, 1, true);
        QVERIFY(timer.elapsed() < 10000);
        QCOMPARE(r.status, 0);
        QVERIFY(r.sent);
        QCOMPARE(r.sent->size(), 7);
    }
};

// --- wembley-mac against files shaped like mtd0. Says nothing about reading real NAND ------

class WembleyMacTest : public QObject {
    Q_OBJECT

    // A first page shaped like a unit's MDP container, padded with erased bytes.
    static QByteArray mdpPage(const QByteArray &mac = QByteArray::fromHex("000e58123456"),
                              const QByteArray &magic = QByteArray::fromHex("ce10e47d"))
    {
        QByteArray head = magic + QByteArray::fromHex("00000001000000100000000300000001") + mac;
        head += QByteArray::fromHex("000000000001ffffffff") + QByteArray("Copyright 2006 Sonos, Inc.", 26) + '\0';
        return head + QByteArray(512 - head.size(), '\xff');
    }

    QPair<int, QString> runMac(const std::optional<QByteArray> &page, const QStringList &args = {})
    {
        QTemporaryDir tmp;
        const QString mtd = tmp.path() + QStringLiteral("/mtd0");
        if (page)
            writeBytes(mtd, *page);
        const Result r = run(QStringList{QStringLiteral("sh"), script("wembley-mac")} + args,
                             {{QStringLiteral("PATH"), QStringLiteral("/usr/bin:/bin")}, {QStringLiteral("WEMBLEY_MTD0"), mtd}});
        return {r.code, r.out};
    }

    static QPair<int, QString> ok(const char *mac) { return {0, QString::fromLatin1(mac) + u'\n'}; }

private slots:
    void offsetsFollowStockSetmac()
    {
        QCOMPARE(runMac(mdpPage()), ok("00:0e:58:12:34:56"));
        QCOMPARE(runMac(mdpPage(), {QStringLiteral("0")}), ok("00:0e:58:12:34:56"));
        QCOMPARE(runMac(mdpPage(), {QStringLiteral("1")}), ok("00:0e:58:12:34:57"));
        QCOMPARE(runMac(mdpPage(), {QStringLiteral("2")}), ok("00:0e:58:12:34:58"));
    }

    void offsetCarriesButNeverIntoTheVendorPrefix()
    {
        QCOMPARE(runMac(mdpPage(QByteArray::fromHex("000e5812feff")), {QStringLiteral("1")}), ok("00:0e:58:12:ff:00"));
        QCOMPARE(runMac(mdpPage(QByteArray::fromHex("000e58ffffff")), {QStringLiteral("1")}), ok("00:0e:58:00:00:00"));
    }

    void invalidContainersPrintNothing_data()
    {
        QTest::addColumn<QByteArray>("page");
        QTest::newRow("wrong magic") << mdpPage(QByteArray::fromHex("000e58123456"), QByteArray::fromHex("ce10e47c"));
        QTest::newRow("zero MAC") << mdpPage(QByteArray(6, '\0'));
        QTest::newRow("multicast MAC") << mdpPage(QByteArray::fromHex("010e58123456"));
        QTest::newRow("erased") << QByteArray(512, '\xff');
        QTest::newRow("short read") << mdpPage().left(100);
        QTest::newRow("empty") << QByteArray();
    }

    void invalidContainersPrintNothing()
    {
        QFETCH(QByteArray, page);
        QCOMPARE(runMac(page), (QPair<int, QString>{1, QString()}));
    }

    void missingDevicePrintsNothing()
    {
        QCOMPARE(runMac(std::nullopt), (QPair<int, QString>{1, QString()}));
    }

    void otherOffsetsAreAUsageError()
    {
        for (const char *arg : {"3", "-1", "x", ""}) {
            const auto got = runMac(mdpPage(), {QString::fromLatin1(arg)});
            if (*arg)
                QVERIFY2((got == QPair<int, QString>{2, QString()}), arg);
            else
                QCOMPARE(got, ok("00:0e:58:12:34:56"));
        }
    }

    void theGoldDump()
    {
        QFile gold(kRepo + QStringLiteral("/firmware/NAND256W3A2B@TSOP48_1.BIN"));
        if (!gold.open(QIODevice::ReadOnly) || gold.size() < 1024 * 1024)
            QSKIP("gold NAND dump not checked out (LFS)");
        const QByteArray page = gold.read(512);
        QCOMPARE(runMac(page), ok("00:0e:58:12:34:56"));
        QCOMPARE(runMac(page, {QStringLiteral("1")}), ok("00:0e:58:12:34:57"));
    }
};

// --- wembley-config against a data directory: what it shows, writes, keeps and rolls back ----

class ConfigTest : public QObject {
    Q_OBJECT

    std::unique_ptr<QTemporaryDir> m_tmp;
    QString work, data, stubs;

    QString conf() const { return data + QStringLiteral("/wembley.conf"); }

    Env env(const Env &extra = {}) const
    {
        Env e{
            {QStringLiteral("PATH"), stubs + QStringLiteral(":/usr/bin:/bin")},
            {QStringLiteral("WORK"), work},
            {QStringLiteral("TMPDIR"), work},
            {QStringLiteral("WEMBLEY_DATA"), data},
            {QStringLiteral("WEMBLEY_CONF_LIB"), script("wembley-conf.sh")},
            {QStringLiteral("WEMBLEY_REBOOT"), stubs + QStringLiteral("/reboot")},
        };
        for (auto it = extra.cbegin(); it != extra.cend(); ++it)
            e.insert(it.key(), it.value());
        return e;
    }

    Result config(const QStringList &args, const QString &input = {}, const Env &extra = {}) const
    {
        return run(QStringList{QStringLiteral("sh"), script("wembley-config")} + args, env(extra), 20000,
                   input.toUtf8());
    }

    Result set(const QString &input, const QStringList &flags = {}) const
    {
        return config(QStringList{QStringLiteral("set")} + flags, input);
    }

    QStringList show() const { return lines(config({QStringLiteral("show")}).out); }

private slots:
    void init()
    {
        m_tmp = std::make_unique<QTemporaryDir>();
        work = m_tmp->path();
        data = work + QStringLiteral("/data");
        stubs = work + QStringLiteral("/bin");
        QDir().mkpath(data);
        QDir().mkpath(stubs);
        writeExec(stubs + QStringLiteral("/reboot"), stub(QStringLiteral("reboot"), QString()));
        writeExec(stubs + QStringLiteral("/logger"), stub(QStringLiteral("logger"), QString()));
    }

    void cleanup()
    {
        killGroups();
        m_tmp.reset();
    }

    void showClassifiesEachLineAndNeverThePassphrase()
    {
        writeText(conf(), QStringLiteral("# a comment\n"
                                         "HOSTNAME=kitchen\n"
                                         "\n"
                                         "SNAPCAST_LATENCY=5000\n"
                                         "WIFI_SSID=My Net=2\n"
                                         "WIFI_PSK=correct horse battery\n"
                                         "WIFI_PKS=typo-secret\n"
                                         "no equals here\n"
                                         "NTP_SERVER=ntp.example:123\n"));
        const Result r = config({QStringLiteral("show")});
        QCOMPARE(r.code, 0);
        QCOMPARE(lines(r.out), (QStringList{QStringLiteral("ok HOSTNAME=kitchen"),
                                            QStringLiteral("invalid SNAPCAST_LATENCY=5000"),
                                            QStringLiteral("ok WIFI_SSID=My Net=2"),
                                            QStringLiteral("secret WIFI_PSK"),
                                            QStringLiteral("unknown WIFI_PKS"),
                                            QStringLiteral("malformed 8"),
                                            QStringLiteral("invalid NTP_SERVER=ntp.example:123")}));
        QVERIFY(!r.out.contains(u"horse"));
        QVERIFY(!r.out.contains(u"typo-secret"));
    }

    void anInvalidPassphraseIsNotShownEither()
    {
        writeText(conf(), QStringLiteral("WIFI_PSK=short\n"));
        QCOMPARE(show(), QStringList{QStringLiteral("invalid WIFI_PSK")});
    }

    void showWithoutAFile()
    {
        const Result r = config({QStringLiteral("show")});
        QCOMPARE(r.code, 0);
        QCOMPARE(r.out, QString());
    }

    void setReplacesInPlaceKeepsCommentsAndAppendsNewKeys()
    {
        writeText(conf(), QStringLiteral("# name\nHOSTNAME=old\n\n# server\nSNAPCAST_SERVER=a.example\nHOSTNAME=older\n"));
        ::chmod(conf().toLocal8Bit().constData(), 0600);
        const Result r = set(QStringLiteral("HOSTNAME=kitchen\nSNAPCAST_LATENCY=40\n"));
        QCOMPARE(r.code, 0);
        QCOMPARE(lines(r.out), (QStringList{QStringLiteral("changed HOSTNAME"), QStringLiteral("changed SNAPCAST_LATENCY")}));
        QCOMPARE(readText(conf()),
                 QStringLiteral("# name\nHOSTNAME=kitchen\n\n# server\nSNAPCAST_SERVER=a.example\nSNAPCAST_LATENCY=40\n"));
        QCOMPARE(mode(conf()), 0600);
        QCOMPARE(readText(conf() + QStringLiteral(".prev")),
                 QStringLiteral("# name\nHOSTNAME=old\n\n# server\nSNAPCAST_SERVER=a.example\nHOSTNAME=older\n"));
        QVERIFY(!exists(conf() + QStringLiteral(".trial")));
        QVERIFY(!exists(conf() + QStringLiteral(".new")));
    }

    void aNewFileIsPrivate()
    {
        QCOMPARE(set(QStringLiteral("WIFI_SSID=net\nWIFI_PSK=a good passphrase\n")).code, 0);
        QCOMPARE(readText(conf()), QStringLiteral("WIFI_SSID=net\nWIFI_PSK=a good passphrase\n"));
        QCOMPARE(mode(conf()), 0600);
        QCOMPARE(readText(conf() + QStringLiteral(".prev")), QString());   // the defaults to go back to
    }

    void anEmptyValueRemovesTheKeyEvenAnUnknownOne()
    {
        writeText(conf(), QStringLiteral("HOSTNAME=kitchen\nWIFI_PKS=typo\nNTP_SERVER=ntp.example\n"));
        const Result r = set(QStringLiteral("WIFI_PKS=\nNTP_SERVER=\nSYSLOG_SERVER=\n"));
        QCOMPARE(r.code, 0);
        QCOMPARE(lines(r.out), (QStringList{QStringLiteral("changed WIFI_PKS"), QStringLiteral("changed NTP_SERVER")}));
        QCOMPARE(readText(conf()), QStringLiteral("HOSTNAME=kitchen\n"));
    }

    void anyBadLineRefusesTheWholeSetAndWritesNothing()
    {
        const QString before = QStringLiteral("HOSTNAME=kitchen\n");
        writeText(conf(), before);
        const struct {
            const char *input;
            const char *message;
        } cases[] = {
            {"HOSTNAME=new\nSNAPCAST_LATENCY=5000\n", "invalid SNAPCAST_LATENCY"},
            {"HOSTNAME=new\nWIFI_PSK=short\n", "invalid WIFI_PSK"},
            {"HOSTNAME=new\nCOLOUR=blue\n", "unknown COLOUR"},
            {"HOSTNAME=new\njust text\n", "malformed line"},
            {"HOSTNAME=new\nHOSTNAME=other\n", "duplicate HOSTNAME"},
            {"HOSTNAME=new\nbad key=x\n", "malformed line"},
            {"HOSTNAME=new\nNTP_SERVER=ntp.example:123\n", "invalid NTP_SERVER"},
        };
        for (const auto &c : cases) {
            const Result r = set(QString::fromLatin1(c.input));
            QVERIFY2(r.code == 1, c.input);
            QVERIFY2(r.out.contains(QString::fromLatin1(c.message)), qPrintable(r.out));
            QVERIFY2(!r.out.contains(u"changed"), c.input);
            QCOMPARE(readText(conf()), before);
            QVERIFY(!exists(conf() + QStringLiteral(".prev")));
            QVERIFY(!exists(conf() + QStringLiteral(".trial")));
        }
        const Result r = set(QStringLiteral("WIFI_PSK=bad\xc3\xa9passphrase\n"));
        QVERIFY(!r.out.contains(u"passphrase"));
    }

    void checkAndUnchangedWriteNothing()
    {
        writeText(conf(), QStringLiteral("HOSTNAME=kitchen\nWIFI_PSK=a good passphrase\n"));
        const auto before = QFileInfo(conf()).lastModified();
        QThread::msleep(20);
        Result r = set(QStringLiteral("HOSTNAME=study\n"), {QStringLiteral("--check")});
        QCOMPARE(r.code, 0);
        QCOMPARE(lines(r.out), QStringList{QStringLiteral("changed HOSTNAME")});
        r = set(QStringLiteral("HOSTNAME=kitchen\nWIFI_PSK=a good passphrase\nNTP_SERVER=\n"));
        QCOMPARE(r.code, 0);
        QCOMPARE(lines(r.out), QStringList{QStringLiteral("unchanged")});
        r = set(QString());
        QCOMPARE(lines(r.out), QStringList{QStringLiteral("unchanged")});
        QCOMPARE(QFileInfo(conf()).lastModified(), before);
        QCOMPARE(readText(conf()), QStringLiteral("HOSTNAME=kitchen\nWIFI_PSK=a good passphrase\n"));
        QVERIFY(!exists(conf() + QStringLiteral(".prev")));
    }

    void aNewPassphraseIsReportedOnlyByName()
    {
        writeText(conf(), QStringLiteral("WIFI_PSK=a good passphrase\n"));
        const Result r = set(QStringLiteral("WIFI_PSK=another passphrase\n"));
        QCOMPARE(lines(r.out), (QStringList{QStringLiteral("changed WIFI_PSK"), QStringLiteral("trial 600")}));
        QVERIFY(!r.out.contains(u"passphrase"));
        QVERIFY(!r.err.contains(u"passphrase"));
    }

    void networkKeysStartATrialOthersDoNot()
    {
        for (const char *key : {"NETWORK=wired", "ETH_DHCP=off", "WIFI_SSID=net", "WIFI_PSK=a good passphrase",
                                "WIFI_SECURITY=wpa3", "WIFI_COUNTRY=SE"}) {
            QFile::remove(conf());
            QFile::remove(conf() + QStringLiteral(".trial"));
            const Result r = set(QString::fromLatin1(key) + u'\n');
            QVERIFY2(r.out.contains(u"trial 600"), key);
            QVERIFY2(exists(conf() + QStringLiteral(".trial")), key);
        }
        for (const char *key : {"HOSTNAME=kitchen", "ETH1_ADDR=10.0.0.2/24", "SNAPCAST_SERVER=a.example",
                                "SNAPCAST_LATENCY=40", "SYSLOG_SERVER=log.example", "NTP_SERVER=ntp.example"}) {
            QFile::remove(conf());
            QFile::remove(conf() + QStringLiteral(".trial"));
            const Result r = set(QString::fromLatin1(key) + u'\n');
            QVERIFY2(r.code == 0 && !r.out.contains(u"trial"), key);
            QVERIFY2(!exists(conf() + QStringLiteral(".trial")), key);
        }
        QFile::remove(conf());
        const Result r = set(QStringLiteral("NETWORK=wired\n"), {QStringLiteral("--no-trial")});
        QCOMPARE(lines(r.out), QStringList{QStringLiteral("changed NETWORK")});
        QVERIFY(!exists(conf() + QStringLiteral(".trial")));
    }

    void aSecondChangeDuringATrialKeepsTheConfirmedFile()
    {
        writeText(conf(), QStringLiteral("NETWORK=wired\n"));
        QCOMPARE(set(QStringLiteral("NETWORK=wifi\n")).code, 0);
        // It joins the trial, and says so: the tool confirms only what it is told about.
        QCOMPARE(lines(set(QStringLiteral("HOSTNAME=kitchen\n")).out),
                 (QStringList{QStringLiteral("changed HOSTNAME"), QStringLiteral("trial 600")}));
        QCOMPARE(readText(conf() + QStringLiteral(".prev")), QStringLiteral("NETWORK=wired\n"));
        QCOMPARE(readText(conf()), QStringLiteral("NETWORK=wifi\nHOSTNAME=kitchen\n"));
        QVERIFY(lines(config({QStringLiteral("show")}).out).contains(QStringLiteral("trial pending")));
    }

    void noTrialEndsAPendingOne()
    {
        QCOMPARE(set(QStringLiteral("NETWORK=wifi\n")).code, 0);
        QCOMPARE(lines(set(QStringLiteral("HOSTNAME=kitchen\n"), {QStringLiteral("--no-trial")}).out),
                 QStringList{QStringLiteral("changed HOSTNAME")});
        QVERIFY(!exists(conf() + QStringLiteral(".trial")));
        // Also when the values are already set, but not with --check.
        QCOMPARE(set(QStringLiteral("NETWORK=wired\n")).code, 0);
        QCOMPARE(set(QStringLiteral("NETWORK=wired\n"), {QStringLiteral("--check"), QStringLiteral("--no-trial")}).code, 0);
        QVERIFY(exists(conf() + QStringLiteral(".trial")));
        QCOMPARE(lines(set(QStringLiteral("NETWORK=wired\n"), {QStringLiteral("--no-trial")}).out),
                 QStringList{QStringLiteral("unchanged")});
        QVERIFY(!exists(conf() + QStringLiteral(".trial")));
    }

    void aRunningTimerLeavesALaterTrialAlone()
    {
        const Env fast{{QStringLiteral("WEMBLEY_TRIAL_SECONDS"), QStringLiteral("1")}};
        const QStringList watch{QStringLiteral("sh"), script("wembley-config"), QStringLiteral("trial-watch")};
        for (const bool confirmed : {true, false}) {
            QCOMPARE(set(QStringLiteral("NETWORK=wifi\n")).code, 0);
            QCOMPARE(startDetached(watch, env(fast)), 0);
            if (confirmed)
                QCOMPARE(lines(config({QStringLiteral("confirm")}).out), QStringList{QStringLiteral("confirmed")});
            QCOMPARE(set(QStringLiteral("NETWORK=wired\n")).code, 0);   // for the next boot to try
            QThread::msleep(2000);
            QVERIFY(!readText(work + QStringLiteral("/calls")).contains(u"reboot"));
            QCOMPARE(readText(conf()), QStringLiteral("NETWORK=wired\n"));
            QVERIFY(exists(conf() + QStringLiteral(".trial")));
        }
    }

    void confirmEndsTheTrial()
    {
        QCOMPARE(lines(config({QStringLiteral("confirm")}).out), QStringList{QStringLiteral("no trial")});
        QCOMPARE(set(QStringLiteral("NETWORK=wifi\n")).code, 0);
        QCOMPARE(lines(config({QStringLiteral("confirm")}).out), QStringList{QStringLiteral("confirmed")});
        QVERIFY(!exists(conf() + QStringLiteral(".trial")));
        QVERIFY(!lines(config({QStringLiteral("show")}).out).contains(QStringLiteral("trial pending")));
    }

    void anUnconfirmedTrialGoesBackAndReboots()
    {
        writeText(conf(), QStringLiteral("NETWORK=wired\n"));
        ::chmod(conf().toLocal8Bit().constData(), 0644);   // a file someone wrote by hand
        QCOMPARE(set(QStringLiteral("NETWORK=wifi\nWIFI_SSID=net\nWIFI_PSK=a good passphrase\n")).code, 0);
        QCOMPARE(mode(conf() + QStringLiteral(".prev")), 0600);
        QCOMPARE(mode(conf()), 0600);
        const Env fast{{QStringLiteral("WEMBLEY_TRIAL_SECONDS"), QStringLiteral("1")}};
        QCOMPARE(startDetached({QStringLiteral("sh"), script("wembley-config"), QStringLiteral("trial-watch")}, env(fast)), 0);
        QVERIFY(waitFor([&] { return readText(work + QStringLiteral("/calls")).contains(u"reboot"); }));
        QCOMPARE(readText(conf()), QStringLiteral("NETWORK=wired\n"));
        QCOMPARE(readText(conf() + QStringLiteral(".rejected")),
                 QStringLiteral("NETWORK=wifi\nWIFI_SSID=net\nWIFI_PSK=a good passphrase\n"));
        QCOMPARE(mode(conf() + QStringLiteral(".rejected")), 0600);
        QCOMPARE(mode(conf()), 0600);
        QVERIFY(!exists(conf() + QStringLiteral(".trial")));
        QVERIFY(lines(readText(work + QStringLiteral("/calls"))).contains(QStringLiteral("logger -t wembley-config trial not confirmed, back to the previous settings")));
    }

    void aConfirmedTrialIsLeftAlone()
    {
        writeText(conf(), QStringLiteral("NETWORK=wired\n"));
        QCOMPARE(set(QStringLiteral("NETWORK=wifi\n")).code, 0);
        const Env fast{{QStringLiteral("WEMBLEY_TRIAL_SECONDS"), QStringLiteral("1")}};
        QCOMPARE(startDetached({QStringLiteral("sh"), script("wembley-config"), QStringLiteral("trial-watch")}, env(fast)), 0);
        QCOMPARE(lines(config({QStringLiteral("confirm")}).out), QStringList{QStringLiteral("confirmed")});
        QThread::msleep(2000);
        QVERIFY(!readText(work + QStringLiteral("/calls")).contains(u"reboot"));
        QCOMPARE(readText(conf()), QStringLiteral("NETWORK=wifi\n"));
    }

    void trialWatchWithoutATrialDoesNothing()
    {
        const Env fast{{QStringLiteral("WEMBLEY_TRIAL_SECONDS"), QStringLiteral("0")}};
        QCOMPARE(startDetached({QStringLiteral("sh"), script("wembley-config"), QStringLiteral("trial-watch")}, env(fast)), 0);
        QThread::msleep(500);
        QVERIFY(!exists(work + QStringLiteral("/calls")));
    }

    void keyOnlyNeedsAKeyAndStartsATrial()
    {
        const QString off = QStringLiteral("SSH_PASSWORD=off\n");
        Result r = set(off);
        QCOMPARE(r.code, 1);
        QVERIFY(r.out.contains(u"needs an SSH key"));
        QVERIFY(!exists(conf()));
        QDir().mkpath(data + QStringLiteral("/ssh"));
        ::chmod((data + QStringLiteral("/ssh")).toLocal8Bit().constData(), 0700);
        writeText(data + QStringLiteral("/ssh/authorized_keys"), kPublicKey);
        ::chmod((data + QStringLiteral("/ssh/authorized_keys")).toLocal8Bit().constData(), 0600);
        r = set(off);
        QCOMPARE(r.code, 0);
        QVERIFY(lines(r.out).contains(QStringLiteral("trial 600")));
        QCOMPARE(readText(conf()), off);
    }

    void whatSetWritesTheBootApplies()
    {
        QCOMPARE(set(QStringLiteral("HOSTNAME=kitchen\nSNAPCAST_SERVER=snap.example\nSNAPCAST_LATENCY=40\n"
                                    "WIFI_SSID=My Net\nWIFI_PSK=a good passphrase\n"),
                     {QStringLiteral("--no-trial")})
                     .code,
                 0);
        // Every line it wrote is one the boot's own check accepts.
        for (const QString &l : show())
            QVERIFY2(l.startsWith(u"ok ") || l.startsWith(u"secret "), qPrintable(l));
    }

    void usage()
    {
        QCOMPARE(config({}).code, 2);
        QCOMPARE(config({QStringLiteral("frobnicate")}).code, 2);
        QCOMPARE(config({QStringLiteral("set"), QStringLiteral("--force")}).code, 2);
        QCOMPARE(config({QStringLiteral("show")}, {}, {{QStringLiteral("WEMBLEY_CONF_LIB"), work + QStringLiteral("/none")}}).code, 1);
    }
};

// --- wembley-passwd ------------------------------------------------------------------------

class PasswdTest : public QObject {
    Q_OBJECT

    std::unique_ptr<QTemporaryDir> m_tmp;
    QString work, data, stubs;
    const QString hash = QStringLiteral("$6$saltsalt$") + QString(86, u'a');
    const QString hash2 = QStringLiteral("$6$other./9$") + QString(86, u'b');

    QString stored() const { return data + QStringLiteral("/etc/root-password"); }
    QString live() const { return readText(work + QStringLiteral("/run/wembley-shadow")); }
    QString called() const { return readText(work + QStringLiteral("/calls")); }

    void setHash(const QString &h)
    {
        writeExec(stubs + QStringLiteral("/mkpasswd"),
                  stub(QStringLiteral("mkpasswd"), QStringLiteral("cat >\"$WORK/typed\"; echo '%1'").arg(h)));
    }

    Result passwd(const QStringList &args = {}, const QByteArray &input = {}) const
    {
        const Env env{
            {QStringLiteral("PATH"), stubs + QStringLiteral(":/usr/bin:/bin")},
            {QStringLiteral("WORK"), work},
            {QStringLiteral("WEMBLEY_DATA"), data},
            {QStringLiteral("WEMBLEY_RUN"), work + QStringLiteral("/run")},
            {QStringLiteral("WEMBLEY_SHADOW"), work + QStringLiteral("/shadow")},
            {QStringLiteral("WEMBLEY_MOUNTS"), work + QStringLiteral("/mounts")},
        };
        return run(QStringList{QStringLiteral("sh"), script("wembley-passwd")} + args, env, 20000, input);
    }

private slots:
    void init()
    {
        m_tmp = std::make_unique<QTemporaryDir>();
        work = m_tmp->path();
        data = work + QStringLiteral("/data");
        stubs = work + QStringLiteral("/bin");
        for (const QString &d : {data, stubs, work + QStringLiteral("/run")})
            QDir().mkpath(d);
        writeText(work + QStringLiteral("/shadow"), QStringLiteral("root:$5$default:::::::\ndaemon:*:::::::\n"));
        writeText(work + QStringLiteral("/mounts"), QString());
        for (const char *name : {"mount", "umount"})
            writeExec(stubs + u'/' + QLatin1String(name), stub(QLatin1String(name), QString()));
        setHash(hash);
    }

    void setsStoresAndApplies()
    {
        const Result r = passwd({}, " a pass word \n");
        QCOMPARE(r.code, 0);
        QCOMPARE(readText(work + QStringLiteral("/typed")), QStringLiteral(" a pass word \n"));
        QVERIFY(!called().contains(u"pass word"));   // never in a command line
        QCOMPARE(readText(stored()), hash + u'\n');
        QCOMPARE(mode(stored()), 0600);
        QCOMPARE(live(), QStringLiteral("root:%1:::::::\ndaemon:*:::::::\n").arg(hash));
        QCOMPARE(mode(work + QStringLiteral("/run/wembley-shadow")), 0600);
        QVERIFY(called().contains(QStringLiteral("mount --bind %1/run/wembley-shadow %1/shadow").arg(work)));
    }

    void aSecondChangeUpdatesTheMountedFile()
    {
        QCOMPARE(passwd({}, "password one\n").code, 0);
        writeText(work + QStringLiteral("/mounts"), QStringLiteral("tmpfs %1/shadow tmpfs rw 0 0\n").arg(work));
        QFile::remove(work + QStringLiteral("/calls"));
        const QByteArray file = (work + QStringLiteral("/run/wembley-shadow")).toLocal8Bit();
        struct stat before {}, after {};
        ::stat(file.constData(), &before);
        setHash(hash2);
        QCOMPARE(passwd({}, "password two\n").code, 0);
        ::stat(file.constData(), &after);
        QCOMPARE(after.st_ino, before.st_ino);
        QVERIFY(live().contains(hash2));
        QVERIFY(!called().contains(u"mount --bind"));
    }

    void refusesBadPasswordsAndHashes()
    {
        for (const QByteArray &bad : {QByteArray("short\n"), QByteArray(64, 'x') + '\n', QByteArray("tab\there okay\n"),
                                      QByteArray("p\xc3\xa5ssword123\n"), QByteArray()}) {
            QCOMPARE(passwd({}, bad).code, 1);
            QVERIFY(!exists(stored()));
        }
        setHash(QStringLiteral("$1$weak$hash"));
        QCOMPARE(passwd({}, "good password\n").code, 1);
        QVERIFY(!exists(stored()));
        QVERIFY(!called().contains(u"mount "));
    }

    void applyIgnoresADamagedHash()
    {
        QCOMPARE(passwd({QStringLiteral("--apply")}).code, 0);   // none stored
        QDir().mkpath(data + QStringLiteral("/etc"));
        for (const QString &bad : {QString(), QStringLiteral("$6$salt$tooshort\n"), hash + QStringLiteral(":0:0\n"),
                                   hash.left(90) + QStringLiteral("|e reboot\n")}) {
            writeText(stored(), bad);
            QCOMPARE(passwd({QStringLiteral("--apply")}).code, 1);
            QVERIFY(!called().contains(u"mount "));
        }
        writeText(stored(), hash + u'\n');
        QCOMPARE(passwd({QStringLiteral("--apply")}).code, 0);
        QVERIFY(live().contains(hash));
    }

    void resetGoesBackToTheDefault()
    {
        QCOMPARE(passwd({}, "password one\n").code, 0);
        writeText(work + QStringLiteral("/mounts"), QStringLiteral("tmpfs %1/shadow tmpfs rw 0 0\n").arg(work));
        QCOMPARE(passwd({QStringLiteral("--reset")}).code, 0);
        QVERIFY(!exists(stored()));
        QVERIFY(called().contains(QStringLiteral("umount %1/shadow").arg(work)));
    }

    void usage()
    {
        QCOMPARE(passwd({QStringLiteral("--frobnicate")}).code, 2);
        QCOMPARE(passwd({QStringLiteral("--reset"), QStringLiteral("x")}).code, 2);
    }
};

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    int failed = 0;
    BootTest boot;
    UdhcpcScriptTest udhcpc;
    FrontpanelRunnerTest frontpanel;
    NetcheckTest netcheck;
    SnapclientRunnerTest snapclient;
    NetworkTest network;
    HeartbeatTest heartbeat;
    LogReplayTest logreplay;
    WembleyMacTest mac;
    ConfigTest config;
    PasswdTest passwd;
    for (QObject *t : std::initializer_list<QObject *>{&boot, &udhcpc, &frontpanel, &netcheck, &snapclient, &network,
                                                       &heartbeat, &logreplay, &mac, &config, &passwd})
        failed += QTest::qExec(t, argc, argv);
    return failed ? 1 : 0;
}

#include "test_wembley_boot.moc"
