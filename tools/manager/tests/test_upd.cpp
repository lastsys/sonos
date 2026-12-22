// SPDX-License-Identifier: GPL-3.0-only
// The partition table and .upd container, against the files the Python builders made and
// against the stock table decoded from the gold NAND dump.
#include "upd.h"

#include <QFile>
#include <QTest>

using namespace wembley;

namespace {

std::string readRepo(const char *path)
{
    QFile file(QStringLiteral(WEMBLEY_REPO_DIR "/") + QString::fromUtf8(path));
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const QByteArray data = file.readAll();
    return std::string(data.constData(), std::size_t(data.size()));
}

std::string be(std::initializer_list<std::uint32_t> words)
{
    std::string out;
    for (std::uint32_t w : words)
        for (int shift = 24; shift >= 0; shift -= 8)
            out.push_back(char(w >> shift));
    return out;
}

// A flattened device tree with a NAND partitions node, as the wembley DTS has it: kernel and
// rootfs at the given blocks, with #address-cells 2 and #size-cells 1.
std::string dtb(std::uint32_t kernelBlock, std::uint32_t rootfsBlock, bool fromPtable = false)
{
    std::string strings = std::string("label\0reg\0wembley,ptable-partitions\0", 36);
    std::string structs;
    const auto node = [&](const std::string &name) {
        structs += be({1});
        structs += name;
        structs.append(4 - name.size() % 4, '\0');
    };
    const auto prop = [&](std::uint32_t nameAt, const std::string &value) {
        structs += be({3, std::uint32_t(value.size()), nameAt});
        structs += value;
        structs.append((4 - value.size() % 4) % 4, '\0');
    };
    const auto part = [&](const char *name, const char *label, std::uint32_t block, std::uint32_t blocks) {
        node(name);
        prop(0, std::string(label) + '\0');
        prop(6, be({0, block * 16384, blocks * 16384}));
        structs += be({2});
    };
    node("");
    node("nand@0");
    if (fromPtable)
        prop(10, std::string());
    node("partitions");
    part("loader@0", "loader-diags", 0, 16);
    part("kernel@40000", "kernel", kernelBlock, 288);
    part("rootfs@4c0000", "rootfs", rootfsBlock, 720);
    structs += be({2, 2, 2, 9});
    const std::uint32_t total = 40 + std::uint32_t(structs.size() + strings.size());
    return be({0xd00dfeed, total, 40, 40 + std::uint32_t(structs.size()), 40, 17, 16, 0, std::uint32_t(strings.size()),
               std::uint32_t(structs.size())}) +
           structs + strings;
}

}  // namespace

class UpdTest : public QObject {
    Q_OBJECT

private slots:
    void ptableLayout()
    {
        const std::string table = upd::makePtable();
        QCOMPARE(table.size(), upd::kPtableSize);
        // v3: loader 0-15, kernel 16-319, rootfs 320-991, 32 blocks to /data.
        const std::string head = be({0x653503e4, 1, 0x01, 0, 16, 0x10, 16, 304, 0x11, 320, 672, 0, 0});
        QCOMPARE(table.substr(0, head.size()), head);
        QVERIFY(table.find_first_not_of('\0', head.size()) == std::string::npos);
        QVERIFY(upd::checkPtable(table).empty());
        QCOMPARE(upd::dataMargin(table), 32);
    }

    void kernelDeviceTreeMustMatchTheTable()
    {
        const std::string v2 = upd::makePtable(upd::wembleyLayoutV2()), v3 = upd::makePtable();
        const std::string kernelV2 = std::string(1000, 'x') + dtb(16, 304) + std::string(100, 'y');
        const auto nand = upd::dtbNand(kernelV2);
        QVERIFY(nand.has_value());
        QVERIFY(!nand->fromPtable);
        const auto *parts = &nand->partitions;
        QCOMPARE(parts->size(), std::size_t(3));
        QCOMPARE(parts->at(2).label, std::string("rootfs"));
        QCOMPARE(parts->at(2).offset, std::uint64_t(304 * 16384));
        QVERIFY(upd::checkKernelPartitions(v2, kernelV2).empty());
        QVERIFY(upd::checkKernelPartitions(v3, kernelV2).find("block 304, the table at block 320") != std::string::npos);
        QVERIFY(upd::checkKernelPartitions(v3, dtb(16, 320)).empty());
        QVERIFY(!upd::checkKernelPartitions(v3, std::string(5000, 'x')).empty());
        // A truncated tree isn't read.
        QVERIFY(!upd::dtbNand(dtb(16, 304).substr(0, 120)).has_value());
        // A kernel that reads the table is right for either layout.
        const std::string reader = dtb(16, 320, true);
        QVERIFY(upd::dtbNand(reader)->fromPtable);
        QVERIFY(upd::checkKernelPartitions(v2, reader).empty());
        QVERIFY(upd::checkKernelPartitions(v3, reader).empty());
    }

    void builtKernelMatchesOneLayout()
    {
        // Older kernels have the v2 partitions fixed; current ones read the table, so either fits.
        const std::string kernel = readRepo("out/cuimage-test.bin");
        if (kernel.empty())
            QSKIP("out/cuimage-test.bin isn't built");
        const auto nand = upd::dtbNand(kernel);
        QVERIFY(nand.has_value());
        const bool v2 = upd::checkKernelPartitions(upd::makePtable(upd::wembleyLayoutV2()), kernel).empty();
        const bool v3 = upd::checkKernelPartitions(upd::makePtable(), kernel).empty();
        QVERIFY(nand->fromPtable ? v2 && v3 : v2 != v3);
    }

    void v2HasNoMargin()
    {
        const std::string table = upd::makePtable(upd::wembleyLayoutV2());
        QVERIFY(upd::checkPtable(table).empty());
        QCOMPARE(upd::dataMargin(table), 0);
        QCOMPARE(upd::dataMargin(upd::makePtable({{0, 16, 1}, {16, 288, 0x10}, {304, 721, 0x11}})), -1);
        QCOMPARE(upd::dataMargin(std::string(512, '\0')), -1);
    }

    void ptableMatchesPythonOutput()
    {
        // out/wembley-ptable-single.bin is an independently made table for the v2 layout.
        const std::string py = readRepo("out/wembley-ptable-single.bin");
        if (py.empty())
            QSKIP("out/wembley-ptable-single.bin not present");
        QCOMPARE(upd::makePtable(upd::wembleyLayoutV2()), py);
    }

    void stockTableParses()
    {
        // The stock table in block 1 of the gold dump (the same on every unit seen).
        const std::vector<upd::Partition> stock{
            {0, 16, 0x01}, {16, 96, 0x10}, {112, 544, 0x11}, {656, 716, 0x40},
            {1372, 96, 0x10}, {1468, 544, 0x11}};
        const std::string table = upd::makePtable(stock);
        const auto records = upd::parsePtable(table);
        QVERIFY(records);
        const auto parts = upd::partitions(*records);
        QCOMPARE(parts.size(), stock.size());
        for (std::size_t i = 0; i < parts.size(); ++i) {
            QCOMPARE(parts[i].start, stock[i].start);
            QCOMPARE(parts[i].blocks, stock[i].blocks);
            QCOMPARE(parts[i].type, stock[i].type);
        }
        QVERIFY(upd::checkPtable(table).empty());
    }

    void badTablesAreRefused()
    {
        QVERIFY(!upd::checkPtable(std::string(512, '\0')).empty());
        QVERIFY(!upd::checkPtable(upd::makePtable().substr(0, 100)).empty());
        // A gap between kernel and rootfs.
        QVERIFY(!upd::checkPtable(upd::makePtable({{0, 16, 1}, {16, 288, 0x10}, {305, 719, 0x11}})).empty());
        // Past the end of the NAND.
        QVERIFY(!upd::checkPtable(upd::makePtable({{0, 16, 1}, {16, 288, 0x10}, {304, 1745, 0x11}})).empty());
        // Loader not first.
        QVERIFY(!upd::checkPtable(upd::makePtable({{0, 16, 0x10}, {16, 288, 1}})).empty());
    }

    void fit()
    {
        const std::string table = upd::makePtable();
        QVERIFY(upd::checkFit(table, std::string(304 * upd::kBlock, 'k'), std::string(672 * upd::kBlock, 'r')).empty());
        QCOMPARE(upd::checkFit(table, std::string(304 * upd::kBlock + 1, 'k'), "r").size(), std::size_t(1));
        QCOMPARE(upd::checkFit(table, "k", std::string(672 * upd::kBlock + 1, 'r')).size(), std::size_t(1));
        // The smallest slot counts when there are two (stock A/B).
        const std::string ab = upd::makePtable({{0, 16, 1}, {16, 96, 0x10}, {112, 544, 0x11}, {656, 90, 0x10}});
        QCOMPARE(upd::checkFit(ab, std::string(91 * upd::kBlock, 'k'), "r").size(), std::size_t(1));
        QCOMPARE(upd::checkFit(upd::makePtable({{0, 16, 1}, {16, 96, 0x10}}), "k", "r").size(), std::size_t(1));
    }

    void rootfsMustBeAWholeSquashfs()
    {
        std::string image(5000, 'x');
        image.replace(0, 4, "hsqs");
        image.replace(40, 8, std::string("\x88\x13\0\0\0\0\0\0", 8));   // 5000
        QVERIFY(upd::checkRootfs(image).empty());
        QVERIFY(upd::checkRootfs(image + std::string(96, '\0')).empty());   // padded
        QVERIFY(!upd::checkRootfs(image.substr(0, 4999)).empty());
        QVERIFY(!upd::checkRootfs({}).empty());
        QVERIFY(!upd::checkRootfs("a text file\n").empty());
        QVERIFY(!upd::checkRootfs(std::string(5000, 'x')).empty());
        image.replace(40, 8, std::string(8, '\0'));
        QVERIFY(!upd::checkRootfs(image).empty());
        // All of it together: a bad rootfs and a kernel without partitions are two errors.
        QCOMPARE(upd::checkImages(upd::makePtable(), "k", "r").size(), std::size_t(2));
    }

    void containerLayout()
    {
        const std::string table = upd::makePtable();
        const std::string upd = upd::buildUpd(table, "KERNEL", "ROOTFS!");
        const auto records = upd::walkUpd(upd);
        QVERIFY(records);
        QCOMPARE(records->size(), std::size_t(4));
        const std::uint16_t types[] = {1, 10, 6, 4};
        const std::uint32_t deltas[] = {28, 528, 22, 23};
        for (std::size_t i = 0; i < 4; ++i) {
            QCOMPARE((*records)[i].type, types[i]);
            QCOMPARE((*records)[i].delta, deltas[i]);
        }
        // Version 57.23.74170, little-endian.
        QCOMPARE(upd.substr(0, 28), std::string("\x49\x7f\x16\x35\x01\0\0\0\x1c\0\0\0\0\0\0\0"
                                                "\x39\0\0\0\x17\0\0\0\xba\x21\x01\0", 28));
        // The table goes in little-endian words.
        QCOMPARE(upd.substr(28 + 16, 4), std::string("\xe4\x03\x35\x65", 4));
        QCOMPARE(upd.substr(upd.size() - 7), std::string("ROOTFS!"));

        const auto bare = upd::walkUpd(upd::buildUpd(table, "K", "R", std::nullopt));
        QVERIFY(bare);
        QCOMPARE(bare->size(), std::size_t(3));
        QCOMPARE(bare->front().type, std::uint16_t(10));
    }

    void brokenChainIsRefused()
    {
        std::string upd = upd::buildUpd(upd::makePtable(), "K", "R");
        QVERIFY(!upd::walkUpd(upd.substr(0, upd.size() - 1)));
        upd[28] = 'X';
        QVERIFY(!upd::walkUpd(upd));
        QVERIFY(!upd::walkUpd({}));
    }

    void rebuildsPythonContainer()
    {
        // Take the images out of the .upd build_upd.py made and build it again. Not
        // out/wembley-single.upd: make-upd and serve-tftp.sh --flash use that name.
        const std::string py = readRepo("out/upd-fixture-python-101.upd");
        if (py.empty())
            QSKIP("out/upd-fixture-python-101.upd not present");
        const auto records = upd::walkUpd(py);
        QVERIFY(records);
        QCOMPARE(records->size(), std::size_t(4));
        const auto payload = [&](std::size_t i) {
            return py.substr((*records)[i].offset + 16, (*records)[i].delta - 16);
        };
        const std::string kernel = payload(2), rootfs = payload(3);
        const std::string v2 = upd::makePtable(upd::wembleyLayoutV2());
        QVERIFY(upd::checkFit(v2, kernel, rootfs).empty());
        QVERIFY(upd::buildUpd(v2, kernel, rootfs) == py);
    }
};

QTEST_GUILESS_MAIN(UpdTest)
#include "test_upd.moc"
