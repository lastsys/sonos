// SPDX-License-Identifier: GPL-3.0-only
#include "upd.h"

#include <algorithm>
#include <cstdio>

namespace wembley::upd {

namespace {

constexpr std::string_view kUpdMagic("\x49\x7f\x16\x35", 4);
constexpr std::uint32_t kTotalBlocks = 2048;

void putBe32(std::string &out, std::uint32_t v)
{
    out.push_back(char(v >> 24));
    out.push_back(char(v >> 16));
    out.push_back(char(v >> 8));
    out.push_back(char(v));
}

void putLe32(std::string &out, std::uint32_t v)
{
    out.push_back(char(v));
    out.push_back(char(v >> 8));
    out.push_back(char(v >> 16));
    out.push_back(char(v >> 24));
}

void putLe16(std::string &out, std::uint16_t v)
{
    out.push_back(char(v));
    out.push_back(char(v >> 8));
}

std::uint32_t be32(std::string_view s, std::size_t at)
{
    const auto b = [&](std::size_t i) { return std::uint32_t(std::uint8_t(s[at + i])); };
    return b(0) << 24 | b(1) << 16 | b(2) << 8 | b(3);
}

std::uint32_t le32(std::string_view s, std::size_t at)
{
    const auto b = [&](std::size_t i) { return std::uint32_t(std::uint8_t(s[at + i])); };
    return b(3) << 24 | b(2) << 16 | b(1) << 8 | b(0);
}

std::string record(std::uint16_t type, std::string_view payload)
{
    std::string out(kUpdMagic);
    putLe16(out, type);
    putLe16(out, 0);
    putLe32(out, std::uint32_t(0x10 + payload.size()));
    putLe32(out, 0);
    out.append(payload);
    return out;
}

}  // namespace

const std::vector<Partition> &wembleyLayout()
{
    static const std::vector<Partition> layout{
        {0, 16, Loader},
        {16, 304, Kernel},
        {320, kDataStart - kBadBlockMargin - 320, Rootfs},
    };
    return layout;
}

const std::vector<Partition> &wembleyLayoutV2()
{
    static const std::vector<Partition> layout{
        {0, 16, Loader},
        {16, 288, Kernel},
        {304, 720, Rootfs},
    };
    return layout;
}

int dataMargin(std::string_view table)
{
    const auto records = parsePtable(table);
    if (!records)
        return -1;
    std::int64_t end = 0;
    for (const Partition &p : partitions(*records))
        if (p.start < kDataStart)
            end = std::max<std::int64_t>(end, std::int64_t(p.start) + p.blocks);
    return int(std::int64_t(kDataStart) - end);
}

std::string makePtable(const std::vector<Partition> &parts)
{
    std::string out;
    putBe32(out, kPtableMagic);
    putBe32(out, 1);
    putBe32(out, parts.front().type);
    putBe32(out, parts.front().start);
    std::uint32_t prevSpan = parts.front().blocks;
    for (std::size_t i = 1; i < parts.size(); ++i) {
        putBe32(out, prevSpan);
        putBe32(out, parts[i].type);
        putBe32(out, parts[i].start);
        prevSpan = parts[i].blocks;
    }
    putBe32(out, prevSpan);   // the terminator carries the last span
    putBe32(out, 0);
    putBe32(out, 0);
    if (out.size() > kPtableSize)
        return {};
    out.resize(kPtableSize, '\0');
    return out;
}

std::optional<std::vector<PtableRecord>> parsePtable(std::string_view table)
{
    if (table.size() < 4 || be32(table, 0) != kPtableMagic)
        return std::nullopt;
    std::vector<PtableRecord> records;
    for (std::size_t at = 4; at + 12 <= table.size(); at += 12) {
        records.push_back({be32(table, at), be32(table, at + 4), be32(table, at + 8)});
        if (records.back().type == 0)
            break;
    }
    return records;
}

std::vector<Partition> partitions(const std::vector<PtableRecord> &records)
{
    std::vector<Partition> parts;
    for (std::size_t i = 0; i + 1 < records.size(); ++i)
        parts.push_back({records[i].start, records[i + 1].field0, records[i].type});
    return parts;
}

std::string checkPtable(std::string_view table)
{
    if (table.size() != kPtableSize)
        return "the table must be 512 bytes";
    const auto records = parsePtable(table);
    if (!records)
        return "the table's magic is missing";
    if (records->back().type != 0)
        return "the table has no terminator";
    const std::vector<Partition> parts = partitions(*records);
    if (parts.empty() || parts.front().type != Loader || parts.front().start != 0)
        return "the first entry must be the loader at block 0";
    std::uint32_t cursor = 0;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (parts[i].start != cursor)
            return "entry " + std::to_string(i) + " starts at block " + std::to_string(parts[i].start) +
                   ", not " + std::to_string(cursor);
        cursor = parts[i].start + parts[i].blocks;
        if (cursor > kTotalBlocks)
            return "entry " + std::to_string(i) + " ends past the NAND";
    }
    return {};
}

std::vector<std::string> checkFit(std::string_view table, std::string_view kernel, std::string_view rootfs)
{
    std::vector<std::string> errors;
    const auto records = parsePtable(table);
    if (!records) {
        errors.push_back("the table's magic is missing");
        return errors;
    }
    const std::vector<Partition> parts = partitions(*records);
    const struct {
        std::uint32_t type;
        const char *name;
        std::string_view image;
    } images[] = {{Kernel, "kernel", kernel}, {Rootfs, "rootfs", rootfs}};
    for (const auto &img : images) {
        std::optional<std::uint32_t> smallest;
        for (const Partition &p : parts)
            if (p.type == img.type)
                smallest = std::min(smallest.value_or(p.blocks), p.blocks);
        char hex[8];
        std::snprintf(hex, sizeof hex, "%#x", img.type);
        if (!smallest)
            errors.push_back(std::string("the table has no ") + hex + " entry for the " + img.name);
        else if (img.image.size() > *smallest * kBlock)
            errors.push_back(std::string(img.name) + " is " + std::to_string(img.image.size()) +
                             " bytes, its slot holds " + std::to_string(*smallest * kBlock));
    }
    return errors;
}

std::optional<DtbNand> dtbNand(std::string_view kernel)
{
    // Flattened device tree: header, then a token stream. Tokens: 1 begin node (name, padded
    // to 4), 2 end node, 3 property (length, name offset, value padded to 4), 4 nop, 9 end.
    const std::string_view magic("\xd0\x0d\xfe\xed", 4);
    for (std::size_t at = kernel.find(magic); at != std::string_view::npos; at = kernel.find(magic, at + 4)) {
        if (kernel.size() - at < 40)
            break;
        const std::string_view dtb = kernel.substr(at);
        const std::uint32_t total = be32(dtb, 4), structs = be32(dtb, 8), strings = be32(dtb, 12);
        if (total > dtb.size() || structs >= total || strings >= total)
            continue;
        std::vector<std::string> path;
        DtbNand found;
        DtbPartition current;
        bool ok = false;
        for (std::size_t p = structs; p + 4 <= total;) {
            const std::uint32_t token = be32(dtb, p);
            p += 4;
            if (token == 1) {
                const std::size_t end = dtb.find('\0', p);
                if (end == std::string_view::npos || end >= total)
                    break;
                path.emplace_back(dtb.substr(p, end - p));
                p = (end + 1 + 3) & ~std::size_t(3);
                current = {};
            } else if (token == 2) {
                if (path.empty())
                    break;
                if (path.size() >= 2 && path[path.size() - 2] == "partitions" && !current.label.empty())
                    found.partitions.push_back(current);
                path.pop_back();
                current = {};
            } else if (token == 3) {
                if (p + 8 > total)
                    break;
                const std::uint32_t len = be32(dtb, p), nameAt = be32(dtb, p + 4);
                p += 8;
                if (p + len > total || strings + nameAt >= total)
                    break;
                const std::string_view value = dtb.substr(p, len);
                const std::string_view rest = dtb.substr(strings + nameAt);
                const std::string_view name = rest.substr(0, rest.find('\0'));
                if (name == "wembley,ptable-partitions")
                    found.fromPtable = true;
                else if (name == "label" && len > 0)
                    current.label = std::string(value.substr(0, value.find('\0')));
                else if (name == "reg" && len == 12)   // #address-cells 2, #size-cells 1
                    current.offset = std::uint64_t(be32(value, 0)) << 32 | be32(value, 4), current.size = be32(value, 8);
                else if (name == "reg" && len == 8)
                    current.offset = be32(value, 0), current.size = be32(value, 4);
                p = (p + len + 3) & ~std::size_t(3);
            } else if (token == 4) {
            } else {
                ok = token == 9 && path.empty();
                break;
            }
        }
        if (ok && !found.partitions.empty())
            return found;
    }
    return std::nullopt;
}

std::string checkRootfs(std::string_view rootfs)
{
    // The superblock (little-endian, 96 bytes): the magic at 0, bytes_used (64 bits) at 40.
    if (rootfs.size() < 96 || rootfs.substr(0, 4) != "hsqs")
        return "the root filesystem image is not a squashfs";
    std::uint64_t used = 0;
    for (int i = 7; i >= 0; --i)
        used = used << 8 | static_cast<unsigned char>(rootfs[40 + std::size_t(i)]);
    if (used < 96 || used > rootfs.size())
        return "the root filesystem image is incomplete: it should have " + std::to_string(used) +
               " bytes and has " + std::to_string(rootfs.size());
    return {};
}

std::vector<std::string> checkImages(std::string_view table, std::string_view kernel, std::string_view rootfs)
{
    std::vector<std::string> errors = checkFit(table, kernel, rootfs);
    for (const std::string &problem : {checkRootfs(rootfs), checkKernelPartitions(table, kernel)})
        if (!problem.empty())
            errors.push_back(problem);
    return errors;
}

std::string checkKernelPartitions(std::string_view table, std::string_view kernel)
{
    const auto records = parsePtable(table);
    if (!records)
        return "the table's magic is missing";
    const auto nand = dtbNand(kernel);
    if (!nand)
        return "the kernel has no device tree with NAND partitions";
    if (nand->fromPtable)
        return {};
    const std::vector<DtbPartition> *dtb = &nand->partitions;
    for (const Partition &slot : partitions(*records)) {
        const char *label = slot.type == Kernel ? "kernel" : slot.type == Rootfs ? "rootfs" : nullptr;
        if (!label)
            continue;
        const auto it = std::find_if(dtb->begin(), dtb->end(), [label](const DtbPartition &d) { return d.label == label; });
        if (it == dtb->end())
            return std::string("the kernel's device tree has no ") + label + " partition";
        if (it->offset != std::uint64_t(slot.start) * kBlock)
            return std::string("the kernel's device tree puts the ") + label + " partition at block " +
                   std::to_string(it->offset / kBlock) + ", the table at block " + std::to_string(slot.start) +
                   " (a kernel built for another layout)";
    }
    return {};
}

std::string buildUpd(std::string_view table, std::string_view kernel, std::string_view rootfs,
                     std::optional<Version> version)
{
    std::string out;
    if (version) {
        std::string payload;
        putLe32(payload, version->major);
        putLe32(payload, version->minor);
        putLe32(payload, version->build);
        out += record(1, payload);
    }
    // The container carries the table little-endian: the loader byte-swaps the first 32 words,
    // checks the magic and writes the swapped (big-endian, NAND) form.
    std::string le(table);
    for (std::size_t i = 0; i + 4 <= le.size(); i += 4)
        std::reverse(le.begin() + std::ptrdiff_t(i), le.begin() + std::ptrdiff_t(i + 4));
    out += record(10, le);
    out += record(6, kernel);
    out += record(4, rootfs);
    return out;
}

std::optional<std::vector<UpdRecord>> walkUpd(std::string_view upd)
{
    std::vector<UpdRecord> records;
    std::size_t at = 0;
    while (at + 12 <= upd.size()) {
        if (upd.substr(at, 4) != kUpdMagic)
            return std::nullopt;
        const std::uint16_t type = std::uint16_t(std::uint8_t(upd[at + 4]) | std::uint8_t(upd[at + 5]) << 8);
        const std::uint32_t delta = le32(upd, at + 8);
        records.push_back({type, delta, at});
        if (delta < 0x10)
            break;
        at += delta;
    }
    if (records.empty() || at != upd.size())
        return std::nullopt;
    return records;
}

}  // namespace wembley::upd
