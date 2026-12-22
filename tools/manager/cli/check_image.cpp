// SPDX-License-Identifier: GPL-3.0-only
// check-safe-image KERNEL-IMAGE: refuse a kernel image without the safe initramfs.
// Exit status: 0 safe, 1 unsafe or undecidable (fail closed), 2 usage or read error.
//
// Standard C++ and zlib only: tools/kernel/build-kernel.sh and tools/bench/serve-tftp.sh
// compile it with the host's c++ (tools/ramboot/build-check.sh), with no Qt or Python.
// wembley-manager-cli check-image runs the same code.
#include "safeimage.h"

#include <fstream>
#include <iostream>
#include <iterator>
#include <string_view>

namespace {

void usage(std::ostream &out)
{
    out << "Usage: check-safe-image KERNEL-IMAGE\n"
           "\n"
           "Checks that a kernel payload or a .upd embeds the safe initramfs, without which the\n"
           "kernel would run the on-flash init and jffs2-prep.\n"
           "Exit 0 safe, 1 unsafe or undecidable, 2 usage or read error.\n";
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc == 2 && (std::string_view(argv[1]) == "-h" || std::string_view(argv[1]) == "--help")) {
        usage(std::cout);
        return 0;
    }
    if (argc != 2 || argv[1][0] == '-') {
        usage(std::cerr);
        return 2;
    }
    std::ifstream file(argv[1], std::ios::binary);
    if (!file) {
        std::cerr << argv[1] << ": cannot read\n";
        return 2;
    }
    const std::string data{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    if (file.bad()) {
        std::cerr << argv[1] << ": read error\n";
        return 2;
    }
    if (wembley::hasSafeInitramfs(data)) {
        std::cout << argv[1] << ": safe initramfs present\n";
        return 0;
    }
    std::cerr << argv[1] << ": UNSAFE: no safe initramfs; this kernel would run the on-flash init and jffs2-prep\n";
    return 1;
}
