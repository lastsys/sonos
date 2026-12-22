// SPDX-License-Identifier: GPL-3.0-only
#include "safeimage.h"

#include <algorithm>
#include <limits>
#include <vector>
#include <zlib.h>

namespace wembley {

namespace {

constexpr std::string_view kGzipMagic("\x1f\x8b\x08", 3);
constexpr std::string_view kCpioMagic("070701");
constexpr std::size_t kMaxOutput = 64 * 1024 * 1024;
constexpr int kMaxDepth = 2;

// One gzip stream starting at data[from], up to kMaxOutput bytes. Empty on a data error;
// a stream cut short gives what it has.
std::string gunzip(std::string_view data, std::size_t from)
{
    z_stream z{};
    if (inflateInit2(&z, 31) != Z_OK)
        return {};
    z.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(data.data() + from));
    z.avail_in = uInt(std::min<std::size_t>(data.size() - from, std::numeric_limits<uInt>::max()));
    std::string out;
    std::vector<char> chunk(65536);
    while (out.size() < kMaxOutput) {
        z.next_out = reinterpret_cast<Bytef *>(chunk.data());
        z.avail_out = uInt(chunk.size());
        const int ret = inflate(&z, Z_NO_FLUSH);
        const std::size_t produced = chunk.size() - z.avail_out;
        out.append(chunk.data(), std::min(produced, kMaxOutput - out.size()));
        if (ret == Z_STREAM_END)
            break;
        if (ret == Z_DATA_ERROR || ret == Z_NEED_DICT || ret == Z_MEM_ERROR) {
            out.clear();
            break;
        }
        if (ret == Z_BUF_ERROR || (z.avail_in == 0 && produced == 0))
            break;
    }
    inflateEnd(&z);
    return out;
}

bool hexField(std::string_view data, std::size_t at, std::size_t *value)
{
    if (at + 8 > data.size())
        return false;
    std::size_t v = 0;
    for (char c : data.substr(at, 8)) {
        int d;
        if (c >= '0' && c <= '9')
            d = c - '0';
        else if (c >= 'a' && c <= 'f')
            d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            d = c - 'A' + 10;
        else
            return false;
        v = v * 16 + std::size_t(d);
    }
    *value = v;
    return true;
}

bool anySafe(std::string_view data, int depth)
{
    for (std::size_t pos = data.find(kCpioMagic); pos != std::string_view::npos;
         pos = data.find(kCpioMagic, pos + 1)) {
        const auto files = parseCpio(data, pos);
        if (files && isSafeArchive(*files))
            return true;
    }
    if (depth >= kMaxDepth)
        return false;
    for (std::size_t pos = data.find(kGzipMagic); pos != std::string_view::npos;
         pos = data.find(kGzipMagic, pos + 1)) {
        const std::string inner = gunzip(data, pos);
        if (!inner.empty() && anySafe(inner, depth + 1))
            return true;
    }
    return false;
}

std::string_view trimmed(std::string_view s)
{
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f'; };
    while (!s.empty() && space(s.front()))
        s.remove_prefix(1);
    while (!s.empty() && space(s.back()))
        s.remove_suffix(1);
    return s;
}

}  // namespace

std::optional<CpioFiles> parseCpio(std::string_view data, std::size_t start)
{
    CpioFiles files;
    std::size_t pos = start;
    for (;;) {
        if (pos + 110 > data.size() || data.substr(pos, 6) != kCpioMagic)
            return std::nullopt;
        std::size_t fileSize = 0, nameSize = 0;
        if (!hexField(data, pos + 54, &fileSize) || !hexField(data, pos + 94, &nameSize) || nameSize < 1)
            return std::nullopt;
        const std::size_t nameEnd = pos + 110 + nameSize;
        if (nameEnd > data.size())
            return std::nullopt;
        std::string_view name = data.substr(pos + 110, nameSize - 1);
        const std::size_t body = (nameEnd + 3) & ~std::size_t(3);
        if (name == "TRAILER!!!")
            return files;
        while (!name.empty() && name.front() == '/')
            name.remove_prefix(1);
        files[std::string(name)] = body < data.size() ? std::string(data.substr(body, fileSize)) : std::string();
        pos = (body + fileSize + 3) & ~std::size_t(3);
    }
}

bool isSafeArchive(const CpioFiles &files)
{
    const auto init = files.find("init");
    const auto inittab = files.find("safe-inittab");
    if (init == files.end() || init->second.empty() || inittab == files.end() ||
        init->second.find("safe-init:") == std::string::npos)
        return false;
    bool anyActive = false;
    std::string_view rest = inittab->second;
    while (!rest.empty()) {
        const std::size_t nl = rest.find('\n');
        const std::string_view line = rest.substr(0, nl);
        rest = nl == std::string_view::npos ? std::string_view() : rest.substr(nl + 1);
        const std::string_view t = trimmed(line);
        if (t.empty() || t.front() == '#')
            continue;
        anyActive = true;
        if (line.find("jffs2-prep") != std::string_view::npos || line.find("mount -a") != std::string_view::npos)
            return false;
    }
    return anyActive;
}

bool hasSafeInitramfs(std::string_view image)
{
    return anySafe(image, 0);
}

}  // namespace wembley
