// SPDX-License-Identifier: GPL-3.0-only
// Where a unit's kernel and rootfs slots are and what an update must write, from the flash
// agent's reports (tools/flash/flash-agent.c). Pure logic, tested against a simulated chip.
//
// The loader numbers only good blocks, from block 0 across the chip, and the ptable's slots
// are in those numbers; it reads each slot to its last page, which carries the swapped stamp,
// and counts page indices over good pages only (docs/flash-layout.md, "Bad
// blocks"). A bad-block-aware kernel registers mtd0 as the loader area's 16 good blocks,
// mtd1 from there to the kernel slot's last block, and mtd2 from there to /data. Together
// mtd1 and mtd2 are one run of blocks whose good ones hold the kernel slot, then the rootfs
// slot, then spare blocks up to /data.
#pragma once

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QPair>
#include <QString>
#include <QStringList>
#include <optional>

namespace wembley {

constexpr qsizetype kBlock = 16384;   // NAND erase block
constexpr int kPagesPerBlock = 32;

struct BlockRecord {
    int index = 0;
    QString state;    // good | bad
    QString sha;      // SHA-256 of the block's data, hex
    QString result;   // stamps-ok | stamps-end | stamps-page-P | read-error | bad
};

// The agent's "hash" output: one "block ..." line per erase block and a final "end" line.
// Returns nothing, with the reason in *error, for anything else or a missing "end".
std::optional<QList<BlockRecord>> parseReport(const QString &text, QString *error);

// The agent's "layout" output, and the slots from the ptable in it.
struct UnitLayout {
    int loaderBlocks = 0;      // mtd0's size in blocks
    QList<int> loaderBad;      // bad blocks in mtd0
    qint64 offset1 = -1;       // mtd1's and mtd2's offsets, bytes
    qint64 offset2 = -1;
    int kernelStart = 0, kernelLen = 0;   // logical blocks, from the ptable
    int rootfsStart = 0, rootfsLen = 0;
    QByteArray ptable;         // the table itself
};
std::optional<UnitLayout> parseLayout(const QString &text, QString *error);

// Image block i, filled with 0xff past the end of the image (also the tail of a slot).
QByteArray padBlock(const QByteArray &image, int i);

// A block in mtd1 (dev 0) or mtd2 (dev 1).
struct DeviceBlock {
    int dev = 0;
    int block = 0;
    bool operator==(const DeviceBlock &) const = default;
};
inline size_t qHash(const DeviceBlock &b, size_t seed = 0)
{
    return ::qHash(QPair<int, int>(b.dev, b.block), seed);
}

// What a block holds: slot block `index`, and whether it ends the slot.
struct Assignment {
    int slot = -1;          // 0 kernel, 1 rootfs
    int index = -1;
    bool endsSlot = false;  // its last page carries the swapped pair
    bool operator==(const Assignment &) const = default;
};

struct SlotSummary {
    QString label;          // kernel | rootfs
    int imageBlocks = 0;
    int slotBlocks = 0;     // the ptable's length
    int badInSlot = 0;      // bad blocks the slot's span skips
    int differing = 0;      // blocks to write now
};

// One update: works out which blocks to write, and moves the rest of the slots on when the
// agent reports a block it had to mark bad.
class SlotPlan {
public:
    SlotPlan(const UnitLayout &layout, const QList<BlockRecord> &mtd1, const QList<BlockRecord> &mtd2,
             const QByteArray &kernel, const QByteArray &rootfs);

    // Why the unit can't be written: partitions that don't match the loader, images that
    // don't fit, too few good blocks before /data, read errors. Empty if it can.
    QString refusal() const { return m_refusal; }

    SlotSummary summary(int slot) const;
    int badBlocks() const;     // in mtd1 and mtd2, including those marked in this run
    // Good blocks after the rootfs slot, before /data: how many more bad blocks below /data
    // the layout survives.
    int spareBlocks() const;

    struct Step {
        DeviceBlock at;
        Assignment as;
        quint32 firstPage = 0;   // the loader's index of its first page
        QByteArray data;
    };
    // The next block to write, rootfs slot first, then kernel; nothing when every block
    // matches. Only when refusal() is empty.
    std::optional<Step> next() const;
    int remaining() const;
    void written(const Step &step);   // the agent wrote and read it back
    // Count nothing on the chip as matching: rewrite every slot block, tails included.
    void rewriteAll() { m_boot.clear(); }
    // The agent marked it bad: every slot block from there on moves one good block along.
    // Sets refusal() if the slots no longer fit before /data.
    void failed(const Step &step);

private:
    void place();
    bool satisfied(const DeviceBlock &at, const Assignment &as) const;
    QByteArray content(const Assignment &as) const;

    QList<BlockRecord> m_dev[2];
    QByteArray m_images[2];   // kernel, rootfs
    int m_len[2] = {0, 0};
    QHash<DeviceBlock, Assignment> m_boot;      // what each block held when scanned
    QHash<DeviceBlock, Assignment> m_written;   // written in this run
    QList<DeviceBlock> m_bad;                   // marked bad in this run
    QList<DeviceBlock> m_slots[2];              // where each slot's blocks are now
    int m_spare = 0;
    QString m_refusal;
};

}  // namespace wembley
