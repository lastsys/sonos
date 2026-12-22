// SPDX-License-Identifier: GPL-3.0-only
// The safe-initramfs check on made-up archives, and on real kernels when they are built.
#include "safeimage.h"

#include <QByteArray>

#include <QFile>
#include <QTest>
#include <zlib.h>

using namespace wembley;

namespace {
bool isSafe(const QByteArray &data)
{
    return hasSafeInitramfs(std::string_view(data.constData(), std::size_t(data.size())));
}
}  // namespace

namespace {

QByteArray cpioEntry(const QByteArray &name, const QByteArray &body)
{
    QByteArray h("070701");
    auto hex = [](qsizetype v) { return QByteArray::number(qlonglong(v), 16).rightJustified(8, '0'); };
    h += hex(0) + hex(0100644) + hex(0) + hex(0) + hex(1) + hex(0) + hex(body.size()) + hex(0) + hex(0) +
         hex(0) + hex(0) + hex(name.size() + 1) + hex(0);
    h += name + '\0';
    while (h.size() % 4)
        h += '\0';
    h += body;
    while (h.size() % 4)
        h += '\0';
    return h;
}

QByteArray cpio(const QList<QPair<QByteArray, QByteArray>> &files)
{
    QByteArray out;
    for (const auto &f : files)
        out += cpioEntry(f.first, f.second);
    return out + cpioEntry("TRAILER!!!", {});
}

QByteArray gzip(const QByteArray &data)
{
    z_stream z{};
    deflateInit2(&z, 9, Z_DEFLATED, 31, 8, Z_DEFAULT_STRATEGY);
    QByteArray out(int(deflateBound(&z, uLong(data.size()))) + 64, '\0');
    z.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(data.constData()));
    z.avail_in = uInt(data.size());
    z.next_out = reinterpret_cast<Bytef *>(out.data());
    z.avail_out = uInt(out.size());
    deflate(&z, Z_FINISH);
    out.resize(qsizetype(z.total_out));
    deflateEnd(&z);
    return out;
}

const QByteArray kSafeInit("\x7f" "ELF....safe-init: %s: %s; halted, no fallback....");
const QByteArray kInittab("# comment\n::sysinit:/bin/mount -t proc proc /proc\n"
                          "::once:/sbin/wembley-boot\n");

}  // namespace

class SafeImageTest : public QObject {
    Q_OBJECT
private slots:
    void safeArchiveInsideTwoGzipStreams()
    {
        const QByteArray archive = cpio({{"/init", kSafeInit}, {"safe-inittab", kInittab}});
        QVERIFY(isSafe(archive));
        // A kernel image: the wrapper's gzip payload holds the kernel, which holds the
        // initramfs as another gzip stream.
        const QByteArray image = QByteArray(300, 'w') + gzip(QByteArray(1000, 'k') + gzip(archive) + "tail");
        QVERIFY(isSafe(image));
    }

    void unsafeInittabs()
    {
        for (const QByteArray &tab : {QByteArray("::sysinit:/sbin/jffs2-prep /dev/mtd3\n"),
                                      QByteArray("::sysinit:/bin/mount -a\n"), QByteArray("# only a comment\n\n")}) {
            QVERIFY(!isSafe(cpio({{"init", kSafeInit}, {"safe-inittab", tab}})));
        }
        // A commented-out hazard doesn't count.
        QVERIFY(isSafe(cpio({{"init", kSafeInit}, {"safe-inittab", "# mount -a\n" + kInittab}})));
    }

    void otherInitOrNoInittab()
    {
        QVERIFY(!isSafe(cpio({{"init", "busybox"}, {"safe-inittab", kInittab}})));
        QVERIFY(!isSafe(cpio({{"init", kSafeInit}})));
    }

    void brokenInputIsUnsafe()
    {
        QVERIFY(!isSafe(QByteArray()));
        QVERIFY(!isSafe(QByteArray("070701garbage")));
        QByteArray truncated = cpio({{"init", kSafeInit}, {"safe-inittab", kInittab}});
        truncated.chop(120);   // no trailer
        QVERIFY(!isSafe(truncated));
        QByteArray corrupt = gzip(cpio({{"init", kSafeInit}, {"safe-inittab", kInittab}}));
        corrupt[20] = char(corrupt[20] ^ 0x55);
        QVERIFY(!isSafe(corrupt));
    }

    void realKernels_data()
    {
        QTest::addColumn<QString>("path");
        QTest::addColumn<bool>("safe");
        QTest::newRow("normal build") << QStringLiteral(WEMBLEY_REPO_DIR "/out/cuimage-test.bin") << true;
        QTest::newRow("RAM test build") << QStringLiteral(WEMBLEY_REPO_DIR "/out/cuimage-ramtest.bin") << true;
        QTest::newRow("pre-initramfs") << QStringLiteral(WEMBLEY_REPO_DIR "/out/cuimage-compressed.bin") << false;
    }

    void realKernels()
    {
        QFETCH(QString, path);
        QFETCH(bool, safe);
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly))
            QSKIP("image not built here");
        QCOMPARE(isSafe(file.readAll()), safe);
    }
};

QTEST_APPLESS_MAIN(SafeImageTest)
#include "test_safeimage.moc"
