// SPDX-License-Identifier: GPL-3.0-only
#include "norpatch.h"

#include <QCryptographicHash>

namespace wembley::nor {

namespace {

// sha256 of the first 64 KiB of the tested stock build, U-Boot 1.1.1(1-16-3-0.9).
constexpr char kStock64[] = "e91d23e2051bb07e3eabc69712aad9e5f044f123c038643e64c48536caf4911b";
// The patched 64 KiB image and the patched 128 KiB image.
constexpr char kPatched64[] = "2597dbe0102f385985cecec7f5e3adc4ec760bace0033bf350c98669e4bf6033";
constexpr char kPatched128[] = "18d33f4648b9ccbb99fb2c451e30b74406887d18302f354860e66e66458abaff";

constexpr quint32 kBase = 0xfff00000;

struct Site {
    qsizetype offset;
    char from, to;
    qsizetype contextAt;      // -1: none
    const char *context;
    qsizetype contextSize;
};

const Site kSites[] = {
    {0xae4c, '\x41', '\x4b', 0xae48, "\x2f\x83\x00\x00\x41\xbe\xfe\x58\x80\x7e\x81\x28", 12},
    {0xae4d, '\xbe', '\xff', -1, nullptr, 0},
    {0xf2ff, '0', '5', 0xf2f5, "bootdelay=0\0", 12},
};

// The command table's level words (big-endian, 0 -> 1): the low byte of each.
const struct {
    qsizetype offset;
    const char *name;
} kCommands[] = {
    {0xfb3f, "reset"}, {0xfb57, "go"}, {0xfb6f, "tftpboot"},
    {0xfb87, "bootp"}, {0xfb9f, "setenv"}, {0xfbb7, "printenv"},
};

QByteArray sha256Hex(QByteArrayView data)
{
    return QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex();
}

QString hex(qsizetype v)
{
    return QStringLiteral("0x%1").arg(v, 0, 16);
}

// The name a command record points to; the record starts 0x17 bytes before the level byte.
QByteArray commandName(const QByteArray &d, qsizetype levelByte)
{
    const qsizetype rec = levelByte - 0x17;
    if (rec < 0 || rec + 4 > d.size())
        return {};
    const quint32 ptr = quint32(quint8(d[rec])) << 24 | quint32(quint8(d[rec + 1])) << 16 |
                        quint32(quint8(d[rec + 2])) << 8 | quint32(quint8(d[rec + 3]));
    if (ptr < kBase || ptr - kBase >= quint32(d.size()))
        return {};
    const QByteArray s = d.mid(qsizetype(ptr - kBase), 16);
    const qsizetype nul = s.indexOf('\0');
    return nul < 0 ? s : s.left(nul);
}

QString sizeProblem(const QByteArray &d)
{
    if (d.size() != k64K && d.size() != 2 * k64K)
        return QStringLiteral("%1 bytes: expected a 64 KiB or 128 KiB dump").arg(d.size());
    if (d.size() == 2 * k64K) {
        for (qsizetype i = k64K; i < d.size(); ++i)
            if (d[i] != '\xff')
                return QStringLiteral("the upper 64 KiB is not erased: not the expected chip contents");
    }
    return {};
}

}  // namespace

Identity identify(const QByteArray &dump)
{
    Identity id;
    id.problem = sizeProblem(dump);
    if (!id.problem.isEmpty())
        return id;
    const QByteArray low = sha256Hex(QByteArrayView(dump).first(k64K));
    if (low == kStock64)
        id.kind = Kind::Stock;
    else if (low == kPatched64)
        id.kind = Kind::Patched;
    return id;
}

QStringList checkSites(const QByteArray &d)
{
    QStringList problems;
    if (d.size() < k64K)
        return {QStringLiteral("too short")};
    for (const Site &s : kSites) {
        if (d[s.offset] != s.from)
            problems << QStringLiteral("%1: expected 0x%2, found 0x%3")
                            .arg(hex(s.offset))
                            .arg(quint8(s.from), 2, 16, u'0')
                            .arg(quint8(d[s.offset]), 2, 16, u'0');
        if (s.context && QByteArrayView(d).sliced(s.contextAt, s.contextSize) !=
                             QByteArrayView(s.context, s.contextSize))
            problems << QStringLiteral("%1: the surrounding bytes differ").arg(hex(s.contextAt));
    }
    for (const auto &c : kCommands) {
        if (QByteArrayView(d).sliced(c.offset - 3, 4) != QByteArrayView("\0\0\0\0", 4))
            problems << QStringLiteral("%1: %2 is not at level 0").arg(hex(c.offset), QLatin1StringView(c.name));
        if (commandName(d, c.offset) != c.name)
            problems << QStringLiteral("%1: the command table entry is not '%2'")
                            .arg(hex(c.offset), QLatin1StringView(c.name));
    }
    return problems;
}

PatchResult patch(const QByteArray &dump, bool allowUnknown)
{
    PatchResult result;
    result.error = sizeProblem(dump);
    if (!result.error.isEmpty())
        return result;
    const bool known = identify(dump).kind == Kind::Stock;
    if (identify(dump).kind == Kind::Patched) {
        result.error = QStringLiteral("this dump is already patched: there is nothing to do");
        return result;
    }
    const QStringList problems = checkSites(dump);
    if (!problems.isEmpty()) {
        result.error = QStringLiteral("the patch sites don't hold the expected bytes, so this is another build "
                                      "or a bad read:\n  ") +
                       problems.join(QStringLiteral("\n  "));
        return result;
    }
    if (!known && !allowUnknown) {
        result.error = QStringLiteral("this dump differs from the tested build (the patch sites do match). Read "
                                      "the chip again and compare two reads first; if they agree, see "
                                      "--unknown-build");
        return result;
    }
    QByteArray d = dump;
    for (const Site &s : kSites)
        d[s.offset] = s.to;
    for (const auto &c : kCommands)
        d[c.offset] = '\x01';
    if (known && sha256Hex(d) != (d.size() == k64K ? kPatched64 : kPatched128)) {
        result.error = QStringLiteral("internal error: the result doesn't match the tested image");
        return result;
    }
    result.image = d;
    result.testedBuild = known;
    return result;
}

Comparison compare(const QByteArray &readback, const QByteArray &reference)
{
    for (const auto &[data, name] : {std::pair(&readback, "the readback"), std::pair(&reference, "the reference file")}) {
        const QString problem = sizeProblem(*data);
        if (!problem.isEmpty())
            return {false, QStringLiteral("%1: %2").arg(QLatin1StringView(name), problem)};
    }
    // Past the shorter one, sizeProblem() found only erased bytes.
    const qsizetype n = std::min(readback.size(), reference.size());
    qsizetype differing = 0;
    QStringList first;
    for (qsizetype i = 0; i < n; ++i)
        if (readback[i] != reference[i] && ++differing <= 8)
            first << hex(i);
    if (differing)
        return {false, QStringLiteral("MISMATCH: %1 differing bytes (first at %2)")
                           .arg(differing)
                           .arg(first.join(QStringLiteral(", ")))};
    if (readback.size() < reference.size())
        return {true, QStringLiteral("matches the first %1 KiB").arg(n / 1024)};
    if (readback.size() > reference.size())
        return {true, QStringLiteral("matches; the rest of this larger chip is empty")};
    return {true, QStringLiteral("identical")};
}

QString kindName(Kind kind)
{
    switch (kind) {
    case Kind::Stock:
        return QStringLiteral("stock (the tested build, unpatched)");
    case Kind::Patched:
        return QStringLiteral("patched (the tested build, install-ready)");
    case Kind::Other:
        break;
    }
    return QStringLiteral("unknown (not the tested build, stock or patched)");
}

}  // namespace wembley::nor
