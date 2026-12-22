// SPDX-License-Identifier: GPL-3.0-only
// The stock loader's partition table and .upd install container, for installing our firmware
// on a unit through the NOR U-Boot's update path (_recoverme). The formats
// are in docs/flash-layout.md.
//
// Standard C++ only, like safeimage.h.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wembley::upd {

constexpr std::size_t kBlock = 16384;
constexpr std::size_t kPtableSize = 512;
constexpr std::uint32_t kPtableMagic = 0x653503e4;

enum PartitionType : std::uint32_t {
    Loader = 0x01,   // kept, never rewritten
    Kernel = 0x10,   // every 0x10 entry gets the kernel image
    Rootfs = 0x11,   // every 0x11 entry gets the rootfs image
    Data = 0x12,
    Jffs = 0x40,     // erased by every stock update
};

struct Partition {
    std::uint32_t start;    // erase block
    std::uint32_t blocks;
    std::uint32_t type;
};

// Where /data (JFFS2, blocks 1024-2046) starts. It is deliberately not an entry: the boot
// scan would require its record generation to match the kernel's, and every JFFS2 write
// changes the OOB stamps.
constexpr std::uint32_t kDataStart = 1024;
// Blocks layout v3 leaves between the rootfs slot and /data. The loader numbers only good
// blocks, so each bad block below /data moves the rootfs slot's end one block up; the
// margin is how many it survives (docs/flash-layout.md, "Bad blocks").
constexpr std::uint32_t kBadBlockMargin = 32;

// Layout v3: loader 0-15, kernel 16-319 (4.75 MiB), rootfs 320-991, then
// the margin up to /data.
const std::vector<Partition> &wembleyLayout();
// Layout v2, on units installed before v3: loader 0-15, kernel 16-303, rootfs 304-1023.
// No margin: a bad block below /data puts the rootfs slot's end inside it.
const std::vector<Partition> &wembleyLayoutV2();

// The blocks between the end of the last slot below /data and /data itself: how many bad
// blocks below /data the table survives. Negative if a slot reaches into /data.
int dataMargin(std::string_view table);

// A 512-byte table in NAND (big-endian) form: the magic, then 12-byte records
// {span of the previous entry, type, start}, with the last span in a zero terminator.
std::string makePtable(const std::vector<Partition> &partitions = wembleyLayout());

struct PtableRecord {
    std::uint32_t field0;   // span of the previous entry
    std::uint32_t type;
    std::uint32_t start;
};

// The records up to and including the terminator; nothing if the magic is wrong.
std::optional<std::vector<PtableRecord>> parsePtable(std::string_view table);

// Partitions from parsed records (an entry's span is in the next record's field 0).
std::vector<Partition> partitions(const std::vector<PtableRecord> &records);

// Contiguous from block 0, within 2048 blocks, loader first. Empty if fine.
std::string checkPtable(std::string_view table);

// One error for each image larger than its smallest slot: the writer fills only the slot
// range, so an oversized image would be cut and the unit left unbootable.
std::vector<std::string> checkFit(std::string_view table, std::string_view kernel, std::string_view rootfs);

// The NAND partitions in the device tree a kernel payload embeds (the cuboot wrapper keeps
// it uncompressed): label, byte offset, size, and whether the driver is told to take them from
// the ptable instead ("wembley,ptable-partitions", as current kernels are). Nothing if there is no
// device tree with partitions.
struct DtbPartition {
    std::string label;
    std::uint64_t offset = 0;
    std::uint64_t size = 0;
};
struct DtbNand {
    std::vector<DtbPartition> partitions;
    bool fromPtable = false;
};
std::optional<DtbNand> dtbNand(std::string_view kernel);

// Whether the kernel will find the slots where the table puts them: it reads the table
// itself, or its device tree's kernel and rootfs partitions start where the table's slots do.
// A kernel that doesn't would mount the wrong blocks as its root. Empty if it will.
std::string checkKernelPartitions(std::string_view table, std::string_view kernel);

// Whether the image is a whole squashfs: its magic, and as many bytes as it says it has. The
// kernel can't mount anything else, and the unit would then need the serial cable. Empty if it is.
std::string checkRootfs(std::string_view rootfs);

// Everything the images have to pass before they go into a unit with this table: checkFit,
// checkRootfs and checkKernelPartitions.
std::vector<std::string> checkImages(std::string_view table, std::string_view kernel, std::string_view rootfs);

struct Version {
    std::uint32_t major = 57, minor = 23, build = 74170;   // the stock specimen's
};

// Version record (unless omitted), ptable record (little-endian words), kernel (type 6),
// rootfs (type 4). Each record: magic 49 7f 16 35, type u16 LE, pad, delta u32 LE
// (16 + payload size), a zero word, the payload.
std::string buildUpd(std::string_view table, std::string_view kernel, std::string_view rootfs,
                     std::optional<Version> version = Version{});

struct UpdRecord {
    std::uint16_t type;
    std::uint32_t delta;
    std::size_t offset;
};

// Walks the record chain as the loader does; nothing if it breaks.
std::optional<std::vector<UpdRecord>> walkUpd(std::string_view upd);

}  // namespace wembley::upd
