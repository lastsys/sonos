// SPDX-License-Identifier: GPL-3.0-only
// wembley-console-test: exercise the unit's serial console over the host's USB adapter.
// Writes no flash.
//
// Needs the port free (no picocom) and SSH to the unit, which it uses to stage files and
// to check what arrived. Logs in on the console as root, and leaves it logged out.
// Linux only (termios).
#include "ssh.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QElapsedTimer>
#include <QProcess>
#include <QRegularExpression>
#include <QThread>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <stdexcept>
#include <termios.h>
#include <unistd.h>

using namespace wembley;

namespace {

QList<bool> results;

void report(const QString &name, bool ok, const QString &detail = {})
{
    results << ok;
    std::printf("%s %s%s\n", ok ? "ok  " : "FAIL", qPrintable(name),
                detail.isEmpty() ? "" : qPrintable(QStringLiteral(": ") + detail));
    std::fflush(stdout);
}

void sleepMs(int ms)
{
    QThread::msleep(ms);
}

class Console {
public:
    explicit Console(const QString &path)
    {
        m_fd = ::open(path.toLocal8Bit().constData(), O_RDWR | O_NOCTTY);
        if (m_fd < 0)
            throw std::runtime_error(path.toStdString() + ": " + std::strerror(errno));
        termios t{};
        tcgetattr(m_fd, &t);
        cfmakeraw(&t);
        cfsetispeed(&t, B38400);
        cfsetospeed(&t, B38400);
        t.c_cflag = (t.c_cflag & ~CRTSCTS) | CLOCAL | CREAD;
        tcsetattr(m_fd, TCSANOW, &t);
        tcflush(m_fd, TCIOFLUSH);
    }
    ~Console() { ::close(m_fd); }
    Console(const Console &) = delete;
    Console &operator=(const Console &) = delete;

    int fd() const { return m_fd; }

    void send(const QByteArray &data)
    {
        qsizetype done = 0;
        while (done < data.size()) {
            const ssize_t n = ::write(m_fd, data.constData() + done, size_t(data.size() - done));
            if (n < 0 && errno != EINTR)
                throw std::runtime_error(std::string("write: ") + std::strerror(errno));
            if (n > 0)
                done += n;
        }
    }

    // Everything read, up to and including a match. Throws on timeout.
    QByteArray readUntil(const QString &pattern, int timeoutMs = 15000)
    {
        const QRegularExpression re(pattern);
        QByteArray out;
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < timeoutMs) {
            pollfd p{m_fd, POLLIN, 0};
            if (::poll(&p, 1, 200) > 0) {
                char buf[4096];
                const ssize_t n = ::read(m_fd, buf, sizeof buf);
                if (n > 0) {
                    out.append(buf, n);
                    if (re.match(QString::fromLatin1(out)).hasMatch())
                        return out;
                }
            }
        }
        throw std::runtime_error(QStringLiteral("no '%1' in '%2'")
                                     .arg(pattern, QString::fromLatin1(out.right(120)).toHtmlEscaped())
                                     .toStdString());
    }

    QByteArray cmd(const QString &line, int timeoutMs = 30000)
    {
        const QString marker = QStringLiteral("END%1").arg(QDateTime::currentMSecsSinceEpoch() % 100000);
        send(QStringLiteral("%1; echo %2$((1+1))\n").arg(line, marker).toLatin1());
        return readUntil(marker + u'2', timeoutMs);
    }

    void login()
    {
        send("\n");
        const QByteArray seen = readUntil(QStringLiteral("login: $|# $"), 10000);
        if (seen.endsWith("# "))
            return;
        send("root\n");
        readUntil(QStringLiteral("Password: "), 10000);
        send("wembley\n");
        readUntil(QStringLiteral("# $"), 15000);
    }

private:
    int m_fd = -1;
};

QByteArray patternLine(int i)
{
    return QStringLiteral("%1 console pattern line abcdefghijklmnop\n").arg(i, 7, 10, u'0').toLatin1();
}

// cat a known 32 KiB file: each byte must arrive, or count how many lines were damaged.
void largeOutput(Console &con, const Ssh &ssh, const QString &name, const QString &load = {})
{
    QByteArray payload;
    for (int i = 0; i < 700; ++i)
        payload += patternLine(i);
    ssh.run(QStringLiteral("cat > /tmp/ct-pattern"), payload);
    QProcess loadProc;
    if (!load.isEmpty()) {
        loadProc.setStandardOutputFile(QProcess::nullDevice());
        loadProc.start(QStringLiteral("ssh"), ssh.arguments(load));
        loadProc.waitForStarted();
    }
    QElapsedTimer timer;
    timer.start();
    const QByteArray got = con.cmd(QStringLiteral("cat /tmp/ct-pattern"), 120000);
    const double took = timer.elapsed() / 1000.0;
    if (!load.isEmpty()) {
        loadProc.kill();
        loadProc.waitForFinished(5000);
        ssh.run(QStringLiteral("killall -q dd; true"));
    }
    QByteArray want = payload;
    want.replace("\n", "\r\n");
    QByteArray body = got.mid(std::max<qsizetype>(got.indexOf("0000000 console"), 0));
    if (body.contains("\r\n"))
        body.truncate(body.lastIndexOf("\r\n") + 2);
    body.truncate(want.size());
    int damaged = 0;
    for (int i = 0; i < 700; ++i)
        damaged += !body.contains(patternLine(i).replace("\n", "\r\n"));
    report(name, body == want,
           QStringLiteral("%1 bytes in %2s, ideal %3s, damaged lines %4")
               .arg(want.size())
               .arg(took, 0, 'f', 1)
               .arg(want.size() * 10.0 / 38400, 0, 'f', 1)
               .arg(damaged));
}

double uptime(const Ssh &ssh)
{
    return QString::fromLatin1(ssh.run(QStringLiteral("cut -d' ' -f1 /proc/uptime")).out).trimmed().toDouble();
}

int runTests(const QString &port, const Ssh &ssh)
{
    Console con(port);
    con.login();
    report(QStringLiteral("login"), true);
    const QByteArray version = con.cmd(QStringLiteral("uname -v"), 10000);
    const auto build = QRegularExpression(QStringLiteral("#\\d+")).match(QString::fromLatin1(version));
    report(QStringLiteral("command round trip"), build.hasMatch(), build.captured());

    // Typed input, one character at a time, then echo.
    for (char ch : QByteArray("echo typed-slowly-ok")) {
        con.send(QByteArray(1, ch));
        sleepMs(30);
    }
    con.send("\n");
    con.readUntil(QStringLiteral("\r\ntyped-slowly-ok\r\n.*# $"), 10000);
    report(QStringLiteral("typing"), true);

    // Paste: bytes at full speed into a shell read. Lines stay under the tty's 4095-byte limit.
    QByteArray paste;
    for (int i = 0; i < 512; ++i)
        paste += QStringLiteral("%1paste-pattern-0123456789abcdef\n").arg(i, 4, 10, u'0').toLatin1();
    con.send("stty -echo; cat > /tmp/ct-paste; stty echo\n");
    sleepMs(500);
    con.send(paste);
    sleepMs(int(paste.size() * 10.0 / 38400 * 1000) + 3000);
    con.send("\x04");
    con.readUntil(QStringLiteral("# $"), 10000);
    const QByteArray stored = ssh.run(QStringLiteral("cat /tmp/ct-paste")).out;
    report(QStringLiteral("paste, at full speed"), stored == paste,
           QStringLiteral("%1 of %2 bytes, sha match %3")
               .arg(stored.size())
               .arg(paste.size())
               .arg(QCryptographicHash::hash(stored, QCryptographicHash::Sha256) ==
                            QCryptographicHash::hash(paste, QCryptographicHash::Sha256)
                        ? QStringLiteral("True")
                        : QStringLiteral("False")));

    largeOutput(con, ssh, QStringLiteral("large output, idle"));
    largeOutput(con, ssh, QStringLiteral("large output, SSH send running"),
                QStringLiteral("dd if=/dev/zero bs=65536 count=2000 2>/dev/null"));

    // Typing during output: echo must keep working, and nothing should wedge.
    con.send("i=0; while [ $i -lt 400 ]; do echo tick$i; i=$((i+1)); done; echo DONE$((40+2))\n");
    for (int i = 0; i < 10; ++i) {
        con.send("x");
        sleepMs(50);
    }
    con.readUntil(QStringLiteral("DONE42"), 30000);
    con.send("\x15");
    // Ctrl-U clears the line; the line editor redraws the prompt with "clear to end of line"
    // (ESC [ J).
    con.readUntil(QStringLiteral("# (\\x1b\\[J)?$|x"), 5000);
    con.send("\x15\n");
    report(QStringLiteral("typing during output"), true);

    // BREAK, as when a cable is unplugged. Sysrq on serial is off, so it must do nothing.
    const double up0 = uptime(ssh);
    for (int i = 0; i < 3; ++i) {
        tcsendbreak(con.fd(), 0);
        sleepMs(500);
    }
    con.send("h");   // would be sysrq help if BREAK armed it
    sleepMs(500);
    con.send("\x15\n");
    const QByteArray alive = con.cmd(QStringLiteral("echo after-break"), 15000);
    const QByteArray dmesg = ssh.run(QStringLiteral("dmesg | tail -5")).out;
    const double up1 = uptime(ssh);
    report(QStringLiteral("BREAK"), alive.contains("after-break") && up1 > up0 && !dmesg.toLower().contains("sysrq"),
           QStringLiteral("console alive, no sysrq, no reboot"));

    // Logout and back in, three times: getty respawn and the RX ring across reopen.
    for (int i = 0; i < 3; ++i) {
        con.send("exit\n");
        con.readUntil(QStringLiteral("login: $"), 15000);
        con.login();
        const QByteArray back = con.cmd(QStringLiteral("echo relogin%1").arg(i), 10000);
        report(QStringLiteral("logout and re-login %1").arg(i + 1), back.contains(QStringLiteral("relogin%1").arg(i).toLatin1()));
    }

    con.send("exit\n");
    con.readUntil(QStringLiteral("login: $"), 15000);
    ssh.run(QStringLiteral("rm -f /tmp/ct-pattern /tmp/ct-paste"));
    const bool all = !results.contains(false);
    std::printf("%s\n", all ? "all passed" : "FAILURES");
    return all ? 0 : 1;
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("wembley-console-test"));
    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral(
        "Exercise the unit's serial console (38400 8N1) over the host's USB adapter: login, typing, a\n"
        "paste at full speed, large output (idle and under SSH load), typing during output, BREAK,\n"
        "and logout/login. Writes no flash. Needs the port free (no picocom) and SSH to the unit.\n"
        "Logs in as root on the console and leaves it logged out. Exit 0 if every check passes."));
    parser.addHelpOption();
    parser.addPositionalArgument(QStringLiteral("port"), QStringLiteral("Serial port (default /dev/ttyUSB0)."),
                                 QStringLiteral("[port]"));
    const QCommandLineOption host(QStringLiteral("host"), QStringLiteral("The unit over SSH."),
                                  QStringLiteral("user@host"), QStringLiteral("root@169.254.1.1"));
    parser.addOption(host);
    parser.process(app);
    const QStringList args = parser.positionalArguments();
    if (args.size() > 1)
        parser.showHelp(2);
    const QString port = args.isEmpty() ? QStringLiteral("/dev/ttyUSB0") : args[0];
    // The unit may be RAM-booted, so no host key check.
    const Ssh ssh(parser.value(host), Ssh::HostKeys::Ephemeral);
    try {
        return runTests(port, ssh);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "FAIL %s\n", e.what());
        return 1;
    }
}
