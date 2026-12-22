// SPDX-License-Identifier: GPL-3.0-only
#include "flasher.h"

#include "safeimage.h"
#include "upd.h"

#include <QCryptographicHash>
#include <QFile>
#include <QRandomGenerator>
#include <QHostAddress>
#include <QTcpSocket>
#include <QtEndian>

namespace wembley {

namespace {

const QString kAgent = QStringLiteral("/tmp/flash-agent");
constexpr quint16 kPort = 7777;

// One line from the writer, without its newline.
bool readReply(QTcpSocket &socket, QString *reply, int timeoutMs = 120000)
{
    while (!socket.canReadLine()) {
        if (socket.state() != QAbstractSocket::ConnectedState || !socket.waitForReadyRead(timeoutMs)) {
            if (socket.canReadLine())
                break;
            return false;
        }
    }
    *reply = QString::fromLatin1(socket.readLine()).trimmed();
    return true;
}

bool sendAll(QTcpSocket &socket, const QByteArray &data)
{
    if (socket.write(data) != data.size())
        return false;
    while (socket.bytesToWrite() > 0)
        if (!socket.waitForBytesWritten(60000))
            return false;
    return true;
}

}  // namespace

QList<SlotImage> slotImages(const QString &rootfsPath, const QString &kernelPath, QString *error)
{
    QList<SlotImage> images{
        {QStringLiteral("rootfs"), QStringLiteral("/dev/mtd2"), 'r', rootfsPath, {}},
        {QStringLiteral("kernel"), QStringLiteral("/dev/mtd1"), 'k', kernelPath, {}},
    };
    for (SlotImage &image : images) {
        QFile file(image.path);
        if (!file.open(QIODevice::ReadOnly)) {
            *error = QStringLiteral("%1: %2").arg(image.path, file.errorString());
            return {};
        }
        image.data = file.readAll();
    }
    return images;
}

static const QByteArray &imageData(const QList<SlotImage> &images, char tag)
{
    for (const SlotImage &image : images)
        if (image.tag == tag)
            return image.data;
    static const QByteArray none;
    return none;
}

QStringList describePlan(const SlotPlan &plan, const QList<SlotImage> &images)
{
    QStringList lines;
    if (!plan.refusal().isEmpty())
        return lines << QStringLiteral("CAN'T BE WRITTEN: %1").arg(plan.refusal());
    for (const SlotImage &image : images) {
        const SlotSummary s = plan.summary(image.tag == 'k' ? 0 : 1);
        lines << QStringLiteral("%1: %2 (%3 bytes, %4 blocks)")
                     .arg(image.label, image.path)
                     .arg(image.data.size())
                     .arg(s.imageBlocks)
              << QStringLiteral("  slot: %1 blocks, %2 bad blocks skipped inside it").arg(s.slotBlocks).arg(s.badInSlot)
              << QStringLiteral("  blocks to write: %1").arg(s.differing);
    }
    lines << QStringLiteral("bad blocks in the slots' partitions: %1; spare good blocks before /data: %2")
                 .arg(plan.badBlocks())
                 .arg(plan.spareBlocks());
    if (plan.spareBlocks() == 0)
        lines << QStringLiteral("  NO SPARE BLOCKS: one more bad block below /data and the slots no longer fit "
                                "(a layout v2 unit; install a v3 .upd)");
    return lines;
}

QString unitAddress(const QString &sshConnection)
{
    // "client-ip client-port server-ip server-port"
    const QStringList f = sshConnection.simplified().split(u' ');
    if (f.size() != 4)
        return {};
    QHostAddress a;
    return a.setAddress(f[2]) ? a.toString() : QString();
}

Flasher::Flasher(Ssh ssh, QByteArray agent) : m_ssh(std::move(ssh)), m_agent(std::move(agent)) {}

bool Flasher::installAgent(QString *error)
{
    if (m_agent.isEmpty()) {
        *error = QStringLiteral("no flash agent: build it with tools/flash/build.sh");
        return false;
    }
    const SshResult put = m_ssh.run(QStringLiteral("cat > %1 && chmod +x %1").arg(kAgent), m_agent);
    if (!put.ok()) {
        *error = QStringLiteral("could not install the agent: %1").arg(put.errorText());
        return false;
    }
    // The address this session reached, from the unit's side: the writer's TCP connection goes
    // there, so it reaches the unit whose host key ssh checked, also when --host is an ssh alias.
    const SshResult version = m_ssh.run(QStringLiteral("echo \"$SSH_CONNECTION\"; cat /proc/version"));
    const QString text = QString::fromUtf8(version.out);
    m_address = unitAddress(text.section(u'\n', 0, 0));
    if (m_address.isEmpty()) {
        *error = QStringLiteral("could not tell the unit's address from its SSH session");
        return false;
    }
    const qsizetype hash = text.lastIndexOf(u'#');
    m_kernel = hash < 0 ? QString() : text.mid(hash + 1).section(u' ', 0, 0);
    log(QStringLiteral("unit %1, kernel #%2").arg(m_ssh.host(), m_kernel));
    return true;
}

void Flasher::removeAgent()
{
    m_ssh.run(QStringLiteral("rm -f %1").arg(kAgent));
}

std::optional<SlotPlan> Flasher::scan(const QList<SlotImage> &images, QString *error)
{
    const SshResult layoutRun = m_ssh.run(QStringLiteral("%1 layout").arg(kAgent));
    if (!layoutRun.ok()) {
        *error = QStringLiteral("layout: %1").arg(layoutRun.errorText());
        return std::nullopt;
    }
    const auto layout = parseLayout(QString::fromUtf8(layoutRun.out), error);
    if (!layout)
        return std::nullopt;
    m_ptable = layout->ptable;
    QList<BlockRecord> devices[2];
    const QString names[2] = {QStringLiteral("kernel"), QStringLiteral("rootfs")};
    for (int d = 0; d < 2; ++d) {
        const SshResult hashed = m_ssh.run(QStringLiteral("%1 hash /dev/mtd%2 %3").arg(kAgent).arg(d + 1).arg(names[d]));
        if (!hashed.ok()) {
            *error = QStringLiteral("%1: %2").arg(names[d], hashed.errorText());
            return std::nullopt;
        }
        const auto blocks = parseReport(QString::fromUtf8(hashed.out), error);
        if (!blocks)
            return std::nullopt;
        for (const BlockRecord &b : *blocks)
            if (b.result == u"read-error") {
                *error = QStringLiteral("%1 partition: block %2 can't be read").arg(names[d]).arg(b.index);
                return std::nullopt;
            }
        devices[d] = *blocks;
    }
    SlotPlan plan(*layout, devices[0], devices[1], imageData(images, 'k'), imageData(images, 'r'));
    for (const QString &line : describePlan(plan, images))
        log(line);
    return plan;
}

bool Flasher::compare(const QList<SlotImage> &images, bool *writable, QString *error)
{
    if (!installAgent(error))
        return false;
    const auto plan = scan(images, error);
    removeAgent();
    if (!plan)
        return false;
    *writable = plan->refusal().isEmpty();
    return true;
}

bool Flasher::flash(const QList<SlotImage> &images, bool reboot, QString *error, bool allBlocks)
{
    for (const SlotImage &image : images) {
        if (image.label == u"kernel" &&
            !hasSafeInitramfs(std::string_view(image.data.constData(), std::size_t(image.data.size())))) {
            *error = QStringLiteral("refusing a kernel without the safe initramfs: %1").arg(image.path);
            return false;
        }
        if (image.label == u"rootfs") {
            const std::string problem =
                upd::checkRootfs(std::string_view(image.data.constData(), std::size_t(image.data.size())));
            if (!problem.empty()) {
                *error = QStringLiteral("refusing %1: %2").arg(image.path, QString::fromStdString(problem));
                return false;
            }
        }
    }
    if (!installAgent(error))
        return false;
    auto plan = scan(images, error);
    if (!plan || !plan->refusal().isEmpty()) {
        removeAgent();
        if (plan)
            *error = plan->refusal();
        return false;
    }
    const QByteArray &kernel = imageData(images, 'k');
    const std::string mismatch = upd::checkKernelPartitions(std::string_view(m_ptable.constData(), std::size_t(m_ptable.size())),
                                                            std::string_view(kernel.constData(), std::size_t(kernel.size())));
    if (!mismatch.empty()) {
        removeAgent();
        *error = QStringLiteral("refusing the kernel for this unit: %1").arg(QString::fromStdString(mismatch));
        return false;
    }
    if (allBlocks)
        plan->rewriteAll();
    const int total = plan->remaining();
    if (!total) {
        removeAgent();
        log(QStringLiteral("nothing to do: every block already matches"));
        return true;
    }
    log(QStringLiteral("writing %1 blocks%2. An interrupted run may need the serial cable.")
            .arg(total)
            .arg(allBlocks ? QStringLiteral(" (all of them, matching or not)") : QString()));
    if (!stream(*plan, reboot, error)) {
        *error += QStringLiteral(
            "\nThe slots may be partly written. If the unit is still up, run this again. "
            "Otherwise reinstall over the serial console with _recoverme.");
        return false;
    }
    return true;
}

bool Flasher::stream(SlotPlan &plan, bool reboot, QString *error)
{
    QByteArray tokenBytes(16, 0);
    QRandomGenerator::system()->generate(tokenBytes.begin(), tokenBytes.end());
    const QByteArray token = tokenBytes.toHex();
    const SshResult serve = m_ssh.run(QStringLiteral("%1 serve %2 %3").arg(kAgent).arg(kPort).arg(QString::fromLatin1(token)));
    if (!serve.ok() || !serve.out.contains("listening")) {
        *error = QStringLiteral("could not start the writer: %1").arg(serve.errorText());
        return false;
    }
    // It would be frozen with everything else, and softdog would reboot mid-write. If the
    // flash then fails, the unit runs without a watchdog until its next reboot.
    m_ssh.run(QStringLiteral("killall watchdog"));

    QTcpSocket socket;
    socket.connectToHost(m_address, kPort);
    if (!socket.waitForConnected(60000)) {
        *error = QStringLiteral("could not reach the writer: %1").arg(socket.errorString());
        return false;
    }
    QString answer;
    if (!sendAll(socket, token) || !readReply(socket, &answer)) {
        *error = QStringLiteral("the unit closed the connection");
        return false;
    }
    if (answer != u"frozen") {
        *error = QStringLiteral("the writer refused: %1").arg(answer);
        return false;
    }
    log(QStringLiteral("system frozen, writing"));
    const char tags[2] = {'k', 'r'};
    int done = 0, total = plan.remaining();
    while (const auto step = plan.next()) {
        QByteArray message;
        message.reserve(11 + step->data.size() + 64);
        message.append('W').append(tags[step->at.dev]);
        char be[4];
        qToBigEndian<quint32>(quint32(step->at.block), be);
        message.append(be, 4);
        qToBigEndian<quint32>(step->firstPage, be);
        message.append(be, 4).append(char(step->as.endsSlot ? 1 : 0)).append(step->data);
        message.append(QCryptographicHash::hash(step->data, QCryptographicHash::Sha256).toHex());
        const QString where = QStringLiteral("mtd%1 block %2").arg(step->at.dev + 1).arg(step->at.block);
        if (!sendAll(socket, message) || !readReply(socket, &answer)) {
            *error = QStringLiteral("%1: the unit closed the connection").arg(where);
            return false;
        }
        if (answer == u"ok") {
            plan.written(*step);
        } else if (answer.startsWith(u"bad ")) {
            log(QStringLiteral("%1 failed (%2) and is now marked bad; the slots move on past it")
                    .arg(where, answer.mid(4)));
            plan.failed(*step);
            if (!plan.refusal().isEmpty()) {
                *error = plan.refusal();
                return false;
            }
            total = done + plan.remaining();
        } else {
            *error = QStringLiteral("%1: %2").arg(where, answer);
            return false;
        }
        progress(QStringLiteral("blocks"), ++done, total);
    }
    if (reboot) {
        if (!sendAll(socket, QByteArrayLiteral("R")) || !readReply(socket, &answer)) {
            *error = QStringLiteral("every block written, but the reboot wasn't confirmed");
            return false;
        }
        log(QStringLiteral("unit: %1").arg(answer));
    } else {
        log(QStringLiteral("done; closing, the system resumes on the old in-memory state"));
    }
    return true;
}

}  // namespace wembley
