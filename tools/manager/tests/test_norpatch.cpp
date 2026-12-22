// SPDX-License-Identifier: GPL-3.0-only
// The NOR patch: on a made-up dump with the patch sites of the tested build, and on a real dump
// and its patched images. Those are Sonos code and not in the public tree, where the tests that
// need them skip.
#include "norpatch.h"

#include <QCryptographicHash>
#include <QFile>
#include <QTest>

using namespace wembley;

namespace {

QByteArray readRepo(const char *path)
{
    QFile file(QStringLiteral(WEMBLEY_REPO_DIR "/") + QString::fromUtf8(path));
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

QByteArray gold()
{
    const QByteArray d = readRepo("firmware/nor-stock.bin");
    return d.size() == 2 * nor::k64K ? d : QByteArray();   // not an LFS pointer
}

// 64 KiB with what the patcher looks for, and nothing else, from a real dump: the branch with
// its neighbours, the boot delay, and six command records {name pointer, ..., level}.
QByteArray madeUp()
{
    QByteArray d(nor::k64K, '\xff');
    const auto put = [&d](qsizetype at, const QByteArray &bytes) { d.replace(at, bytes.size(), bytes); };
    put(0xae48, QByteArray::fromHex("2f83000041befe58807e8128"));
    put(0xf2f5, QByteArray("bootdelay=0\0", 12));
    const QList<QPair<qsizetype, QByteArray>> commands{{0xfb3f, "reset"}, {0xfb57, "go"}, {0xfb6f, "tftpboot"},
                                                       {0xfb87, "bootp"}, {0xfb9f, "setenv"}, {0xfbb7, "printenv"}};
    qsizetype name = 0x2000;
    for (const auto &[level, text] : commands) {
        put(name, text + '\0');
        const quint32 pointer = 0xfff00000u + quint32(name);
        put(level - 0x17, QByteArray::fromHex(QByteArray::number(pointer, 16)));
        put(level - 3, QByteArray(4, '\0'));
        name += 16;
    }
    return d;
}

}  // namespace

class NorPatchTest : public QObject {
    Q_OBJECT

private slots:
    void madeUpDumpGetsExactlyTheNineBytes()
    {
        const QMap<qsizetype, char> expected{{0xae4c, '\x4b'}, {0xae4d, '\xff'}, {0xf2ff, '5'},
                                             {0xfb3f, '\x01'}, {0xfb57, '\x01'}, {0xfb6f, '\x01'},
                                             {0xfb87, '\x01'}, {0xfb9f, '\x01'}, {0xfbb7, '\x01'}};
        for (const QByteArray &d : {madeUp(), madeUp() + QByteArray(nor::k64K, '\xff')}) {
            QVERIFY(nor::checkSites(d).isEmpty());
            QCOMPARE(nor::identify(d).kind, nor::Kind::Other);
            QVERIFY(!nor::patch(d, false).error.isEmpty());   // not the tested build
            const nor::PatchResult r = nor::patch(d, true);
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            QVERIFY(!r.testedBuild);
            QCOMPARE(r.image.size(), d.size());
            for (qsizetype i = 0; i < d.size(); ++i)
                QCOMPARE(r.image[i], expected.contains(i) ? expected[i] : d[i]);
            QVERIFY(!nor::patch(r.image, true).error.isEmpty());   // not twice
        }
    }

    void readbackAgainstTheImage()
    {
        const QByteArray image = nor::patch(madeUp(), true).image;
        const QByteArray empty(nor::k64K, '\xff');
        QCOMPARE(nor::compare(image, image).text, QStringLiteral("identical"));
        QVERIFY(nor::compare(image + empty, image).matches);   // a 64 KiB image on a 128 KiB chip
        QVERIFY(nor::compare(image, image + empty).matches);   // the first half of one
        QVERIFY(!nor::compare(image + image, image).matches);
        QByteArray wrong = image;
        wrong[0x1234] = 0;
        QVERIFY(nor::compare(wrong, image).text.contains(u"1 differing bytes (first at 0x1234)"));
        // A reference cut short must not pass because what is left of it matches.
        for (const qsizetype size : {qsizetype(0), qsizetype(10), nor::k64K - 1}) {
            QVERIFY(!nor::compare(image, image.first(size)).matches);
            QVERIFY(!nor::compare(image.first(size), image).matches);
        }
    }

    void madeUpBadDumpsAreRefused()
    {
        const QByteArray d = madeUp();
        QVERIFY(!nor::patch(d.first(1000), true).error.isEmpty());
        QVERIFY(!nor::patch(d + d, true).error.isEmpty());   // the upper half isn't erased
        // One wrong bit at any place the patcher relies on.
        for (const qsizetype at : {0xae48, 0xae4c, 0xae4d, 0xae53, 0xf2f5, 0xf2ff, 0xfb3c, 0xfb6f, 0xfb6f - 0x17 + 3,
                                   0x2000}) {
            QByteArray bad = d;
            bad[at] = char(bad[at] ^ 0x01);
            QVERIFY2(!nor::patch(bad, true).error.isEmpty(), qPrintable(QString::number(at, 16)));
        }
    }

    void goldIsStock()
    {
        const QByteArray d = gold();
        if (d.isEmpty())
            QSKIP("the gold NOR dump is not present");
        QCOMPARE(nor::identify(d).kind, nor::Kind::Stock);
        QCOMPARE(nor::identify(d.first(nor::k64K)).kind, nor::Kind::Stock);
        QVERIFY(nor::checkSites(d).isEmpty());
    }

    void patchesToTheTrackedImages()
    {
        const QByteArray d = gold();
        if (d.isEmpty())
            QSKIP("the gold NOR dump is not present");
        const nor::PatchResult big = nor::patch(d, false);
        QVERIFY2(big.error.isEmpty(), qPrintable(big.error));
        QVERIFY(big.testedBuild);
        QCOMPARE(big.image, readRepo("out/nor-boot-en29lv010-128k-patched.bin"));
        const nor::PatchResult small = nor::patch(d.first(nor::k64K), false);
        QVERIFY(small.error.isEmpty());
        QCOMPARE(small.image, readRepo("out/nor-boot-en29lv512-64k-patched.bin"));
        // Exactly nine bytes differ.
        int changed = 0;
        for (qsizetype i = 0; i < d.size(); ++i)
            changed += d[i] != big.image[i];
        QCOMPARE(changed, 9);
    }

    void patchedImagesAreRecognised()
    {
        const QByteArray p = readRepo("out/nor-boot-en29lv010-128k-patched.bin");
        if (p.isEmpty())
            QSKIP("the patched NOR images are not present");
        QCOMPARE(p.size(), 2 * nor::k64K);
        QCOMPARE(nor::identify(p).kind, nor::Kind::Patched);
        QCOMPARE(nor::identify(readRepo("out/nor-boot-en29lv512-64k-patched.bin")).kind, nor::Kind::Patched);
        // Patching twice is refused: the sites no longer hold the stock bytes.
        QVERIFY(nor::patch(p, true).error.contains(u"already patched"));
        // The DRAM-test variant is neither.
        QCOMPARE(nor::identify(readRepo("out/nor-boot-en29lv010-128k-dramtest-nop.bin")).kind, nor::Kind::Other);
    }

    void unknownBuild()
    {
        QByteArray d = gold();
        if (d.isEmpty())
            QSKIP("the gold NOR dump is not present");
        d[0x100] = char(d[0x100] ^ 0x01);   // away from every patch site
        QCOMPARE(nor::identify(d).kind, nor::Kind::Other);
        QVERIFY(!nor::patch(d, false).error.isEmpty());
        const nor::PatchResult r = nor::patch(d, true);
        QVERIFY(r.error.isEmpty());
        QVERIFY(!r.testedBuild);
        QCOMPARE(r.image[0xae4c], '\x4b');
    }

    void badDumpsAreRefused()
    {
        const QByteArray d = gold();
        if (d.isEmpty())
            QSKIP("the gold NOR dump is not present");
        QVERIFY(!nor::patch(d.first(1000), true).error.isEmpty());
        QVERIFY(!nor::identify(d + QByteArray(1, '\xff')).problem.isEmpty());
        QByteArray upper = d;
        upper[nor::k64K + 5] = 0;
        QVERIFY(!nor::identify(upper).problem.isEmpty());
        QVERIFY(!nor::patch(upper, true).error.isEmpty());
        // A changed site, or a site whose context moved, is refused even with allowUnknown.
        QByteArray site = d;
        site[0xae4d] = 0;
        QVERIFY(!nor::patch(site, true).error.isEmpty());
        QByteArray context = d;
        context[0xf2f5] = 'B';
        QVERIFY(!nor::patch(context, true).error.isEmpty());
        QByteArray command = d;
        command[0xfb6f - 0x17 + 3] = char(command[0xfb6f - 0x17 + 3] + 1);   // tftpboot's name pointer
        QVERIFY(!nor::checkSites(command).isEmpty());
    }
};

QTEST_GUILESS_MAIN(NorPatchTest)
#include "test_norpatch.moc"
