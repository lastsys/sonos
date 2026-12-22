// SPDX-License-Identifier: GPL-3.0-only
// The update plan against a simulated chip: partitions placed as a bad-block-aware kernel
// places them, writes as the agent does them (marking a failing block bad), and the result
// checked the way the loader reads it (docs/flash-layout.md, "Bad blocks").
// Says nothing about real NAND beyond that model.
#include "flashplan.h"
#include "upd.h"

#include <QCryptographicHash>
#include <QSet>
#include <QTest>

using namespace wembley;

namespace {

constexpr int kChip = 2048;
constexpr int kLoader = 16;

QString sha(const QByteArray &data)
{
    return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}

QByteArray image(char c, int blocks)
{
    QByteArray data;
    for (int i = 0; i < blocks; ++i)
        data += QByteArray(kBlock, char(c + i % 7));
    return data.left(data.size() - 100);   // a partial last block
}

struct Stamp {
    quint32 firstPage = 0;
    bool ends = false;
};

// A chip with bad blocks, what each block holds, and the partitions a kernel registers.
struct Chip {
    QSet<int> bad;
    QSet<int> failOnWrite;              // blocks that fail their next write
    QHash<int, QByteArray> data;
    QHash<int, Stamp> stamps;
    int kernelLen = 304, rootfsLen = 672;
    bool fixedPartitions = false;       // as older kernels: 0-15, then the slots at fixed blocks
    int writes = 0;
    QList<int> writtenAbove;            // writes at or past /data: must stay empty

    // The physical block of the n-th good block.
    int phys(int logical) const
    {
        for (int b = 0, good = 0; b < kChip; ++b)
            if (!bad.contains(b) && good++ == logical)
                return b;
        return -1;
    }
    // Partition boundaries: mtd0 [0, p1), mtd1 [p1, p2), mtd2 [p2, 1024).
    int p1() const { return fixedPartitions ? kLoader : phys(kLoader - 1) + 1; }
    int p2() const { return fixedPartitions ? kLoader + kernelLen : phys(kLoader + kernelLen - 1) + 1; }

    QList<BlockRecord> hash(int dev) const
    {
        const int from = dev == 0 ? p1() : p2(), to = dev == 0 ? p2() : int(upd::kDataStart);
        QList<BlockRecord> out;
        quint32 logical = 0;
        for (int b = from; b < to; ++b) {
            BlockRecord r;
            r.index = b - from;
            if (bad.contains(b)) {
                r.state = r.result = QStringLiteral("bad");
                r.sha = QStringLiteral("-");
                out.append(r);
                continue;
            }
            r.state = QStringLiteral("good");
            r.sha = sha(data.value(b, QByteArray(kBlock, char(0xff))));
            if (!stamps.contains(b) || stamps[b].firstPage != logical)
                r.result = QStringLiteral("stamps-page-0");
            else
                r.result = stamps[b].ends ? QStringLiteral("stamps-end") : QStringLiteral("stamps-ok");
            logical += kPagesPerBlock;
            out.append(r);
        }
        return out;
    }

    UnitLayout layout() const
    {
        UnitLayout l;
        l.loaderBlocks = p1();
        for (int b = 0; b < p1(); ++b)
            if (bad.contains(b))
                l.loaderBad.append(b);
        l.offset1 = qint64(p1()) * kBlock;
        l.offset2 = qint64(p2()) * kBlock;
        l.kernelStart = kLoader;
        l.kernelLen = kernelLen;
        l.rootfsStart = kLoader + kernelLen;
        l.rootfsLen = rootfsLen;
        return l;
    }

    // Writes everything the plan asks for, as Flasher does, within one boot (the partitions
    // stay where they were at the scan). Returns the refusal.
    QString update(const QByteArray &kernel, const QByteArray &rootfs, int *steps = nullptr)
    {
        const UnitLayout l = layout();
        const int base[2] = {p1(), p2()};
        SlotPlan plan(l, hash(0), hash(1), kernel, rootfs);
        if (!plan.refusal().isEmpty())
            return plan.refusal();
        int n = 0;
        while (const auto step = plan.next()) {
            if (++n > 5000)
                return QStringLiteral("no end");
            // Writes go where the partitions were at boot, even after a block went bad.
            const bool ok = writeAt(base[step->at.dev] + step->at.block, *step);
            if (ok)
                plan.written(*step);
            else
                plan.failed(*step);
            if (!plan.refusal().isEmpty())
                return plan.refusal();
        }
        if (steps)
            *steps = n;
        return {};
    }

    // As the agent: false if the block failed and was marked bad.
    bool writeAt(int b, const SlotPlan::Step &step)
    {
        if (b >= int(upd::kDataStart))
            writtenAbove.append(b);
        ++writes;
        if (failOnWrite.remove(b)) {
            bad.insert(b);
            data.remove(b);
            stamps.remove(b);
            return false;
        }
        data[b] = step.data;
        stamps[b] = {step.firstPage, step.as.endsSlot};
        return true;
    }

    // What the loader would find: each slot's logical blocks, stamped in sequence, ending
    // with the swapped pair, holding the image. Empty if it boots.
    QString loaderReads(const QByteArray &kernel, const QByteArray &rootfs) const
    {
        const struct {
            int start, len;
            const QByteArray &img;
        } spans[] = {{kLoader, kernelLen, kernel}, {kLoader + kernelLen, rootfsLen, rootfs}};
        for (const auto &s : spans) {
            for (int i = 0; i < s.len; ++i) {
                const int b = phys(s.start + i);
                if (b < 0 || b >= int(upd::kDataStart))
                    return QStringLiteral("slot block %1 at %2, past /data").arg(i).arg(b);
                const Stamp st = stamps.value(b, {quint32(-1), false});
                if (st.firstPage != quint32(i * kPagesPerBlock) || st.ends != (i == s.len - 1))
                    return QStringLiteral("block %1 (slot block %2) stamped %3%4")
                        .arg(b)
                        .arg(i)
                        .arg(st.firstPage)
                        .arg(st.ends ? QStringLiteral(" end") : QString());
                if (qsizetype(i) * kBlock < s.img.size() && data.value(b) != padBlock(s.img, i))
                    return QStringLiteral("block %1 (slot block %2) holds the wrong data").arg(b).arg(i);
            }
        }
        return {};
    }
};

QByteArray touched(QByteArray img, int blocks)
{
    for (int i = 0; i < blocks; ++i)
        img[qsizetype(i) * kBlock] = '\x01';   // no image block is filled with it
    return img;
}

}  // namespace

class FlashPlanTest : public QObject {
    Q_OBJECT

    const QByteArray kernel = image('k', 276);
    const QByteArray rootfs = image('r', 609);

private slots:
    void freshChipIsWrittenAndBoots()
    {
        Chip chip;
        QCOMPARE(chip.update(kernel, rootfs), QString());
        QCOMPARE(chip.writes, 304 + 672);   // every slot block, tails included
        QCOMPARE(chip.loaderReads(kernel, rootfs), QString());
        QVERIFY(chip.writtenAbove.isEmpty());
    }

    void aMatchingUnitNeedsNothing()
    {
        Chip chip;
        chip.update(kernel, rootfs);
        int steps = -1;
        QCOMPARE(chip.update(kernel, rootfs, &steps), QString());
        QCOMPARE(steps, 0);
        SlotPlan plan(chip.layout(), chip.hash(0), chip.hash(1), kernel, rootfs);
        QCOMPARE(plan.remaining(), 0);
        QCOMPARE(plan.spareBlocks(), 32);
    }

    void onlyChangedBlocksAreWritten()
    {
        Chip chip;
        chip.update(kernel, rootfs);
        QByteArray changed = rootfs;
        changed[5 * kBlock + 3] = 'x';
        int steps = 0;
        QCOMPARE(chip.update(kernel, changed, &steps), QString());
        QCOMPARE(steps, 1);
        QCOMPARE(chip.loaderReads(kernel, changed), QString());
    }

    void factoryBadBlocksAreSkippedEverywhere()
    {
        // One in the loader area, one in each slot: every slot moves, as the loader expects.
        Chip chip;
        chip.bad = {3, 100, 700};
        QCOMPARE(chip.update(kernel, rootfs), QString());
        QCOMPARE(chip.loaderReads(kernel, rootfs), QString());
        QVERIFY(chip.writtenAbove.isEmpty());
        SlotPlan plan(chip.layout(), chip.hash(0), chip.hash(1), kernel, rootfs);
        QCOMPARE(plan.remaining(), 0);
        QCOMPARE(plan.spareBlocks(), 32 - 3);
        QCOMPARE(plan.summary(0).badInSlot, 1);
        QCOMPARE(plan.summary(1).badInSlot, 1);
    }

    void aBlockFailingInTheRootfsMovesTheRestOn()
    {
        Chip chip;
        chip.update(kernel, rootfs);
        const QByteArray changed = touched(rootfs, 609);
        const int failing = chip.phys(16 + 304 + 200);   // rootfs slot block 200
        chip.failOnWrite = {failing};
        QCOMPARE(chip.update(kernel, changed), QString());
        QVERIFY(chip.bad.contains(failing));
        // After the reboot the kernel places the partitions again; the loader reads it right.
        QCOMPARE(chip.loaderReads(kernel, changed), QString());
        QVERIFY(chip.writtenAbove.isEmpty());
        SlotPlan plan(chip.layout(), chip.hash(0), chip.hash(1), kernel, changed);
        QCOMPARE(plan.remaining(), 0);
        QCOMPARE(plan.spareBlocks(), 31);
    }

    void aBlockFailingInTheKernelSlotMovesTheRootfs()
    {
        // The rootfs is written first; the kernel block that fails then moves every rootfs
        // block on by one, so the rootfs is written again in its new place.
        Chip chip;
        chip.update(kernel, rootfs);
        const QByteArray changed = touched(kernel, 11);
        chip.failOnWrite = {chip.phys(16 + 10)};
        chip.writes = 0;
        QCOMPARE(chip.update(changed, rootfs), QString());
        QCOMPARE(chip.loaderReads(changed, rootfs), QString());
        QVERIFY2(chip.writes > 600, qPrintable(QString::number(chip.writes)));
        QVERIFY(chip.writtenAbove.isEmpty());
    }

    void tooManyBadBlocksAreRefusedBeforeWriting()
    {
        Chip chip;
        for (int b = 500; b < 533; ++b)   // 33 bad blocks below /data: one more than the margin
            chip.bad.insert(b);
        const QString refusal = chip.update(kernel, rootfs);
        QVERIFY2(refusal.contains(u"good blocks before /data"), qPrintable(refusal));
        QCOMPARE(chip.writes, 0);
    }

    void runningOutMidWriteStops()
    {
        Chip chip;
        for (int b = 500; b < 532; ++b)   // exactly the margin
            chip.bad.insert(b);
        QCOMPARE(chip.update(kernel, rootfs), QString());
        QCOMPARE(chip.loaderReads(kernel, rootfs), QString());
        chip.failOnWrite = {chip.phys(16 + 304)};
        const QString refusal = chip.update(kernel, touched(rootfs, 1));
        QVERIFY2(refusal.contains(u"good blocks before /data"), qPrintable(refusal));
        QVERIFY(chip.writtenAbove.isEmpty());
    }

    void anOlderKernelWithBadBlocksIsRefused()
    {
        // Older kernels register fixed partitions: right only on a chip without bad blocks.
        Chip clean;
        clean.fixedPartitions = true;
        QCOMPARE(clean.update(kernel, rootfs), QString());
        QCOMPARE(clean.loaderReads(kernel, rootfs), QString());
        for (const QSet<int> &bad : {QSet<int>{3}, QSet<int>{100}}) {
            Chip chip;
            chip.fixedPartitions = true;
            chip.bad = bad;
            const QString refusal = chip.update(kernel, rootfs);
            QVERIFY2(refusal.contains(u"partitions aren't where the loader reads"), qPrintable(refusal));
            QCOMPARE(chip.writes, 0);
        }
    }

    void layoutV2HasNoMargin()
    {
        // Layout v2: no spare blocks before /data, so one bad block below it is too many.
        Chip chip;
        chip.kernelLen = 288;
        chip.rootfsLen = 720;
        QCOMPARE(chip.update(kernel, rootfs), QString());
        SlotPlan plan(chip.layout(), chip.hash(0), chip.hash(1), kernel, rootfs);
        QCOMPARE(plan.spareBlocks(), 0);
        chip.bad = {700};
        QVERIFY(!chip.update(kernel, rootfs).isEmpty());
    }

    void imagesThatDontFitAreRefused()
    {
        Chip chip;
        QVERIFY(chip.update(image('k', 305), rootfs).contains(u"kernel"));
        QVERIFY(chip.update(kernel, image('r', 673)).contains(u"rootfs"));
        QCOMPARE(chip.writes, 0);
    }

    void layoutIsParsed()
    {
        const QByteArray table = QByteArray::fromStdString(upd::makePtable());
        QString error;
        const auto l = parseLayout(QStringLiteral("blocks0 17\nbad0 3\nptable %1\noffset mtd1 278528\n"
                                                  "offset mtd2 5259264\nend\n")
                                       .arg(QString::fromLatin1(table.toHex())),
                                   &error);
        QVERIFY2(l.has_value(), qPrintable(error));
        QCOMPARE(l->loaderBlocks, 17);
        QCOMPARE(l->loaderBad, QList<int>{3});
        QCOMPARE(l->kernelStart, 16);
        QCOMPARE(l->kernelLen, 304);
        QCOMPARE(l->rootfsLen, 672);
        QCOMPARE(l->offset2, 5259264);
        QVERIFY(!parseLayout(QStringLiteral("blocks0 16\nbad0\nend\n"), &error));
        const QByteArray ab = QByteArray::fromStdString(
            upd::makePtable({{0, 16, 1}, {16, 96, 0x10}, {112, 544, 0x11}, {656, 96, 0x10}}));
        QVERIFY(!parseLayout(QStringLiteral("blocks0 16\nbad0\nptable %1\noffset mtd1 0\noffset mtd2 0\nend\n")
                                 .arg(QString::fromLatin1(ab.toHex())),
                             &error));
        QVERIFY(error.contains(u"isn't this firmware's"));
    }

    void reportIsParsed()
    {
        QString error;
        const auto blocks = parseReport(QStringLiteral("block 0 good aa bb cc stamps-ok\n"
                                                       "block 1 bad - - - bad\nend pages=32\n"),
                                        &error);
        QVERIFY2(blocks.has_value(), qPrintable(error));
        QCOMPARE(blocks->size(), 2);
        QCOMPARE(blocks->at(1).state, QStringLiteral("bad"));
        QCOMPARE(blocks->at(0).sha, QStringLiteral("aa"));
    }

    void truncatedReportIsRejected()
    {
        QString error;
        QVERIFY(!parseReport(QStringLiteral("block 0 good aa bb cc stamps-ok\n"), &error));
        QVERIFY(error.contains(u"truncated"));
    }

    void garbageReportIsRejected()
    {
        QString error;
        QVERIFY(!parseReport(QStringLiteral("something else\nend pages=32\n"), &error));
        QVERIFY(error.contains(u"unexpected"));
    }
};

QTEST_APPLESS_MAIN(FlashPlanTest)
#include "test_flashplan.moc"
