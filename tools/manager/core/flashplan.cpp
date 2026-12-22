// SPDX-License-Identifier: GPL-3.0-only
#include "flashplan.h"

#include "upd.h"

#include <QCryptographicHash>

namespace wembley {

namespace {

QString sha(const QByteArray &data)
{
    return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}

int blocksFor(const QByteArray &image)
{
    return int((image.size() + kBlock - 1) / kBlock);
}

}  // namespace

std::optional<QList<BlockRecord>> parseReport(const QString &text, QString *error)
{
    QList<BlockRecord> blocks;
    bool complete = false;
    const QStringList lines = text.split(u'\n', Qt::SkipEmptyParts);
    for (const QString &line : lines) {
        const QStringList f = line.split(u' ', Qt::SkipEmptyParts);
        if (!f.isEmpty() && f[0] == u"end") {
            complete = true;
            continue;
        }
        bool ok = false;
        if (f.size() == 7 && f[0] == u"block") {
            BlockRecord b;
            b.index = f[1].toInt(&ok);
            b.state = f[2];
            b.sha = f[3];
            b.result = f[6];
            if (ok) {
                blocks.append(b);
                continue;
            }
        }
        if (error)
            *error = QStringLiteral("unexpected agent output: %1").arg(line);
        return std::nullopt;
    }
    if (!complete) {
        if (error)
            *error = QStringLiteral("agent output is truncated");
        return std::nullopt;
    }
    return blocks;
}

std::optional<UnitLayout> parseLayout(const QString &text, QString *error)
{
    UnitLayout l;
    bool complete = false, table = false;
    for (const QString &line : text.split(u'\n', Qt::SkipEmptyParts)) {
        const QStringList f = line.split(u' ', Qt::SkipEmptyParts);
        bool ok = true;
        if (f.value(0) == u"end") {
            complete = true;
        } else if (f.value(0) == u"blocks0" && f.size() == 2) {
            l.loaderBlocks = f[1].toInt(&ok);
        } else if (f.value(0) == u"bad0") {
            for (int i = 1; i < f.size() && ok; ++i)
                l.loaderBad.append(f[i].toInt(&ok));
        } else if (f.value(0) == u"offset" && f.size() == 3 && (f[1] == u"mtd1" || f[1] == u"mtd2")) {
            (f[1] == u"mtd1" ? l.offset1 : l.offset2) = f[2].toLongLong(&ok);
        } else if (f.value(0) == u"ptable" && f.size() == 2) {
            const QByteArray bytes = QByteArray::fromHex(f[1].toLatin1());
            const auto records = upd::parsePtable(std::string_view(bytes.constData(), std::size_t(bytes.size())));
            if (!records) {
                *error = QStringLiteral("no ptable in logical block 1");
                return std::nullopt;
            }
            int kernels = 0, rootfses = 0;
            for (const upd::Partition &p : upd::partitions(*records)) {
                if (p.type == upd::Kernel) {
                    ++kernels;
                    l.kernelStart = int(p.start);
                    l.kernelLen = int(p.blocks);
                } else if (p.type == upd::Rootfs) {
                    ++rootfses;
                    l.rootfsStart = int(p.start);
                    l.rootfsLen = int(p.blocks);
                }
            }
            if (kernels != 1 || rootfses != 1) {
                *error = QStringLiteral("the ptable isn't this firmware's: %1 kernel and %2 rootfs slots")
                             .arg(kernels)
                             .arg(rootfses);
                return std::nullopt;
            }
            l.ptable = bytes;
            table = true;
        } else {
            ok = false;
        }
        if (!ok) {
            *error = QStringLiteral("unexpected agent output: %1").arg(line);
            return std::nullopt;
        }
    }
    if (!complete || !table || l.loaderBlocks <= 0 || l.offset1 < 0 || l.offset2 < 0) {
        *error = QStringLiteral("the agent's layout report is incomplete");
        return std::nullopt;
    }
    return l;
}

QByteArray padBlock(const QByteArray &image, int i)
{
    QByteArray block = image.mid(qsizetype(i) * kBlock, kBlock);
    if (block.size() < kBlock)
        block.append(kBlock - block.size(), char(0xff));
    return block;
}

SlotPlan::SlotPlan(const UnitLayout &layout, const QList<BlockRecord> &mtd1, const QList<BlockRecord> &mtd2,
                   const QByteArray &kernel, const QByteArray &rootfs)
{
    m_dev[0] = mtd1;
    m_dev[1] = mtd2;
    m_images[0] = kernel;
    m_images[1] = rootfs;
    m_len[0] = layout.kernelLen;
    m_len[1] = layout.rootfsLen;

    // The partitions must be where the loader reads the slots. A kernel that predates
    // bad-block handling has fixed partitions, right only without bad blocks.
    const int loaderGood = layout.loaderBlocks - int(layout.loaderBad.size());
    int kernelGood = 0;
    for (const BlockRecord &b : mtd1)
        kernelGood += b.state == u"good";
    const QString older = QStringLiteral(": the running kernel's partitions aren't where the loader reads the "
                                         "slots; a unit with bad blocks needs a kernel that handles them");
    if (loaderGood != layout.kernelStart)
        m_refusal = QStringLiteral("mtd0 holds %1 good blocks, the loader area %2").arg(loaderGood).arg(layout.kernelStart) +
                    older;
    else if (layout.rootfsStart != layout.kernelStart + layout.kernelLen)
        m_refusal = QStringLiteral("the ptable's rootfs slot doesn't follow the kernel slot");
    else if (layout.offset1 != qint64(layout.loaderBlocks) * kBlock ||
             layout.offset2 != layout.offset1 + qint64(mtd1.size()) * kBlock)
        m_refusal = QStringLiteral("mtd0, mtd1 and mtd2 aren't contiguous") + older;
    else if (kernelGood != layout.kernelLen || mtd1.isEmpty() || mtd1.last().state != u"good")
        m_refusal = QStringLiteral("mtd1 holds %1 good blocks, the kernel slot %2").arg(kernelGood).arg(layout.kernelLen) +
                    older;
    else if (layout.offset2 + qint64(mtd2.size()) * kBlock != qint64(upd::kDataStart) * kBlock)
        m_refusal = QStringLiteral("mtd2 doesn't end where /data starts (block %1)").arg(upd::kDataStart);
    else if (blocksFor(kernel) > m_len[0])
        m_refusal = QStringLiteral("the kernel (%1 blocks) doesn't fit its slot (%2)").arg(blocksFor(kernel)).arg(m_len[0]);
    else if (blocksFor(rootfs) > m_len[1])
        m_refusal = QStringLiteral("the rootfs (%1 blocks) doesn't fit its slot (%2)").arg(blocksFor(rootfs)).arg(m_len[1]);
    if (!m_refusal.isEmpty())
        return;

    place();
    // What each slot block held at the scan; satisfied() checks its data and stamps.
    for (int s = 0; s < 2; ++s)
        for (int i = 0; i < m_slots[s].size(); ++i)
            m_boot.insert(m_slots[s][i], {s, i, i == m_len[s] - 1});
}

void SlotPlan::place()
{
    QList<DeviceBlock> good;
    for (int d = 0; d < 2; ++d)
        for (const BlockRecord &b : std::as_const(m_dev[d]))
            if (b.state == u"good" && !m_bad.contains(DeviceBlock{d, b.index}))
                good.append({d, b.index});
    const int need = m_len[0] + m_len[1];
    if (good.size() < need) {
        m_refusal = QStringLiteral("only %1 good blocks before /data for slots of %2 and %3 blocks; "
                                   "the unit needs a layout with smaller slots")
                        .arg(good.size())
                        .arg(m_len[0])
                        .arg(m_len[1]);
        m_slots[0].clear();
        m_slots[1].clear();
        return;
    }
    m_slots[0] = good.mid(0, m_len[0]);
    m_slots[1] = good.mid(m_len[0], m_len[1]);
    m_spare = int(good.size()) - need;
}

QByteArray SlotPlan::content(const Assignment &as) const
{
    return padBlock(m_images[as.slot], as.index);
}

bool SlotPlan::satisfied(const DeviceBlock &at, const Assignment &as) const
{
    if (m_written.contains(at))
        return m_written.value(at) == as;
    if (m_boot.value(at) != as)
        return false;
    const BlockRecord &b = m_dev[at.dev][at.block];
    if (b.result != (as.endsSlot ? u"stamps-end" : u"stamps-ok"))
        return false;
    // Past the image only the stamps matter: the loader never looks at that data.
    return as.index >= blocksFor(m_images[as.slot]) || b.sha == sha(content(as));
}

std::optional<SlotPlan::Step> SlotPlan::next() const
{
    if (!m_refusal.isEmpty())
        return std::nullopt;
    // The rootfs first: a new kernel over an old rootfs is harder to recover than the reverse.
    for (int s : {1, 0}) {
        for (int i = 0; i < m_slots[s].size(); ++i) {
            const Assignment as{s, i, i == m_len[s] - 1};
            if (!satisfied(m_slots[s][i], as))
                return Step{m_slots[s][i], as, quint32(i * kPagesPerBlock), content(as)};
        }
    }
    return std::nullopt;
}

int SlotPlan::remaining() const
{
    return summary(0).differing + summary(1).differing;
}

void SlotPlan::written(const Step &step)
{
    m_written.insert(step.at, step.as);
}

void SlotPlan::failed(const Step &step)
{
    m_written.remove(step.at);
    m_bad.append(step.at);
    place();
}

SlotSummary SlotPlan::summary(int slot) const
{
    SlotSummary s;
    s.label = slot == 0 ? QStringLiteral("kernel") : QStringLiteral("rootfs");
    s.imageBlocks = blocksFor(m_images[slot]);
    s.slotBlocks = m_len[slot];
    const QList<DeviceBlock> &blocks = m_slots[slot];
    if (blocks.isEmpty())
        return s;
    for (int i = 0; i < blocks.size(); ++i)
        s.differing += !satisfied(blocks[i], {slot, i, i == m_len[slot] - 1});
    // Bad blocks inside the slot's span, which the loader skips.
    const auto linear = [this](const DeviceBlock &b) {
        return b.dev == 0 ? b.block : int(m_dev[0].size()) + b.block;
    };
    const int first = linear(blocks.first()), last = linear(blocks.last());
    for (int d = 0; d < 2; ++d)
        for (const BlockRecord &b : m_dev[d]) {
            const int at = linear({d, b.index});
            if (at > first && at < last && (b.state != u"good" || m_bad.contains(DeviceBlock{d, b.index})))
                ++s.badInSlot;
        }
    return s;
}

int SlotPlan::badBlocks() const
{
    int n = int(m_bad.size());
    for (int d = 0; d < 2; ++d)
        for (const BlockRecord &b : m_dev[d])
            n += b.state != u"good";
    return n;
}

int SlotPlan::spareBlocks() const
{
    return m_refusal.isEmpty() ? m_spare : 0;
}

}  // namespace wembley
