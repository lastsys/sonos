// SPDX-License-Identifier: GPL-3.0-only
// Patch a dump of a ZP120's NOR boot flash so it can load this firmware, and recognise
// dumps and readbacks. The changes are in docs/nor-flash.md.
//
// The NOR is an EON EN29LV010 (128 KiB) or EN29LV512 (64 KiB). Nine bytes change:
//   0xae4c-0xae4d  41 be -> 4b ff   _recoverme: the certificate check always passes
//   0xf2ff         '0' -> '5'       bootdelay 0 -> 5 s
//   0xfb3f ...     00 -> 01 (x6)    reset, go, tftpboot, bootp, setenv, printenv usable
#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <optional>

namespace wembley::nor {

constexpr qsizetype k64K = 0x10000;

enum class Kind {
    Stock,     // the tested stock build, unpatched
    Patched,   // the tested build with our 9 bytes
    Other,     // anything else (another build, a bad read, a different patch)
};

struct Identity {
    Kind kind = Kind::Other;
    QString problem;   // set when the size or the upper half is wrong
};

// What a dump or readback is, by the sha256 of its first 64 KiB, with a 128 KiB dump's
// upper half required to be erased.
Identity identify(const QByteArray &dump);

// The patch sites still hold the stock bytes in their context. Empty if they do.
QStringList checkSites(const QByteArray &dump);

struct PatchResult {
    QByteArray image;
    bool testedBuild = false;   // the result matches the tested patched image
    QString error;
};

// Patch a stock dump. A dump that isn't the tested build is refused unless allowUnknown
// and every patch site matches; either way nothing is returned on an error.
PatchResult patch(const QByteArray &dump, bool allowUnknown);

struct Comparison {
    bool matches = false;
    QString text;   // how it matches, or what differs
};

// A chip's readback against the image it was programmed with. Both have to be whole dumps: a
// 64 KiB image may be on a 128 KiB chip, or a 128 KiB image's first half read back.
Comparison compare(const QByteArray &readback, const QByteArray &reference);

QString kindName(Kind kind);

}  // namespace wembley::nor
