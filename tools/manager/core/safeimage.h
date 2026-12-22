// SPDX-License-Identifier: GPL-3.0-only
// Refuse a Wembley kernel image that does not embed the safe initramfs.
//
// A kernel without it follows root=/dev/mtdblock2 and runs the on-flash inittab, whose
// /sbin/jffs2-prep can erase the data partition. Matching strings in the image does not
// work: the wrapper payload and the initramfs are both gzip streams, so this unpacks them
// and inspects the actual cpio archive.
//
// Standard C++ and zlib only, so the kernel build can compile it without Qt
// (tools/manager/cli/check_image.cpp).
#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace wembley {

using CpioFiles = std::map<std::string, std::string, std::less<>>;   // name without '/' -> contents

// The newc archive at start, or nothing.
std::optional<CpioFiles> parseCpio(std::string_view data, std::size_t start);

// /init is safe-init and its inittab neither runs the erase helper nor mounts everything.
bool isSafeArchive(const CpioFiles &files);

// True if any cpio archive in the image, also inside gzip streams up to two deep, is safe.
// Fails closed: anything it can't read counts as unsafe.
bool hasSafeInitramfs(std::string_view image);

}  // namespace wembley
