// SPDX-License-Identifier: MIT
// rompack -- put files into the root filesystem of a ROM-Linux image.
//
// The ROM (LiteX's xilinx_vc707_rom.init: one 32-bit word per line, little
// endian) is the BIOS followed by a payload the BIOS unpacks into RAM:
//
//   "LXRP", count, entry point, 0, then count x { load address, offset,
//   compressed size, size }, then the xz streams.
//
// The streams are the kernel, the root filesystem (a newc cpio, loaded where
// the device tree's linux,initrd-start says), the device tree and OpenSBI.
// rompack adds or replaces files in the cpio, moves linux,initrd-end to match,
// and writes the ROM back.  It prints the ROM's new size in words, which is
// the bound of the "rom" array in the SoC's Verilog.
//
// Usage: rompack <in.init> <out.init> [<host file>:<path in rootfs>:<octal mode>]...

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <lzma.h>
#include <sstream>
#include <string>
#include <vector>

namespace {

using Bytes = std::vector<uint8_t>;

[[noreturn]] void die(const std::string& msg) {
    fprintf(stderr, "rompack: %s\n", msg.c_str());
    exit(1);
}

uint32_t le32(const Bytes& b, size_t at) {
    return b[at] | (b[at + 1] << 8) | (b[at + 2] << 16) | (uint32_t(b[at + 3]) << 24);
}
void putLe32(Bytes& b, size_t at, uint32_t v) {
    for (int k = 0; k < 4; ++k) b[at + k] = uint8_t(v >> (8 * k));
}

Bytes readFile(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) die("cannot read " + path);
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string s = ss.str();
    return Bytes(s.begin(), s.end());
}

Bytes unxz(const uint8_t* in, size_t n) {
    lzma_stream s = LZMA_STREAM_INIT;
    if (lzma_stream_decoder(&s, UINT64_MAX, 0) != LZMA_OK) die("xz decoder");
    Bytes out(1 << 20);
    s.next_in = in;
    s.avail_in = n;
    s.next_out = out.data();
    s.avail_out = out.size();
    for (;;) {
        const lzma_ret r = lzma_code(&s, LZMA_FINISH);
        if (r == LZMA_STREAM_END) break;
        if (r != LZMA_OK) die("the payload is not an xz stream");
        if (s.avail_out == 0) {
            const size_t done = out.size();
            out.resize(done * 2);
            s.next_out = out.data() + done;
            s.avail_out = done;
        }
    }
    out.resize(s.total_out);
    lzma_end(&s);
    return out;
}

// The BIOS's decoder wants a single stream with CRC32 checks.
Bytes xz(const Bytes& in) {
    Bytes out(lzma_stream_buffer_bound(in.size()));
    size_t pos = 0;
    if (lzma_easy_buffer_encode(9 | LZMA_PRESET_EXTREME, LZMA_CHECK_CRC32, nullptr, in.data(), in.size(), out.data(),
                                &pos, out.size()) != LZMA_OK)
        die("xz encoder");
    out.resize(pos);
    return out;
}

struct Entry {
    std::string name;
    uint32_t mode = 0, ino = 0, nlink = 1, uid = 0, gid = 0, mtime = 0, rmajor = 0, rminor = 0;
    Bytes data;
};

uint32_t hex8(const Bytes& b, size_t at) {
    return static_cast<uint32_t>(strtoul(std::string(b.begin() + at, b.begin() + at + 8).c_str(), nullptr, 16));
}

std::vector<Entry> cpioRead(const Bytes& b) {
    std::vector<Entry> v;
    size_t at = 0;
    while (at + 110 <= b.size()) {
        if (memcmp(&b[at], "070701", 6) != 0) die("the root filesystem is not a newc cpio");
        Entry e;
        e.ino = hex8(b, at + 6);
        e.mode = hex8(b, at + 14);
        e.uid = hex8(b, at + 22);
        e.gid = hex8(b, at + 30);
        e.nlink = hex8(b, at + 38);
        e.mtime = hex8(b, at + 46);
        e.rmajor = hex8(b, at + 78);
        e.rminor = hex8(b, at + 86);
        const uint32_t size = hex8(b, at + 54), nameSize = hex8(b, at + 94);
        e.name.assign(reinterpret_cast<const char*>(&b[at + 110]), nameSize - 1);
        const size_t dataAt = (at + 110 + nameSize + 3) & ~size_t(3);
        if (e.name == "TRAILER!!!") break;
        e.data.assign(b.begin() + dataAt, b.begin() + dataAt + size);
        v.push_back(std::move(e));
        at = (dataAt + size + 3) & ~size_t(3);
    }
    return v;
}

Bytes cpioWrite(const std::vector<Entry>& v) {
    Bytes b;
    auto put = [&b](const Entry& e) {
        char h[111];
        snprintf(h, sizeof(h), "070701%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X", e.ino, e.mode, e.uid, e.gid, e.nlink,
                 e.mtime, static_cast<unsigned>(e.data.size()), 0, 0, e.rmajor, e.rminor, static_cast<unsigned>(e.name.size() + 1), 0);
        b.insert(b.end(), h, h + 110);
        b.insert(b.end(), e.name.begin(), e.name.end());
        b.push_back(0);
        while (b.size() & 3) b.push_back(0);
        b.insert(b.end(), e.data.begin(), e.data.end());
        while (b.size() & 3) b.push_back(0);
    };
    for (const Entry& e : v) put(e);
    Entry t;
    t.name = "TRAILER!!!";
    put(t);
    while (b.size() & 511) b.push_back(0);
    return b;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: rompack <in.init> <out.init> [<host file>:<path in rootfs>:<octal mode>]...\n");
        return 2;
    }
    // the ROM, as bytes
    Bytes rom;
    {
        std::ifstream f(argv[1]);
        if (!f) die(std::string("cannot read ") + argv[1]);
        std::string line;
        while (std::getline(f, line)) {
            if (line.empty()) continue;
            const uint32_t w = static_cast<uint32_t>(strtoul(line.c_str(), nullptr, 16));
            for (int k = 0; k < 4; ++k) rom.push_back(uint8_t(w >> (8 * k)));
        }
    }
    size_t base = 0;
    for (; base + 4 <= rom.size(); base += 4)
        if (memcmp(&rom[base], "LXRP", 4) == 0) break;
    if (base + 4 > rom.size()) die("no LXRP payload in the ROM");
    const uint32_t count = le32(rom, base + 4);
    if (count != 4) die("expected a payload of kernel, root filesystem, device tree and OpenSBI");
    const size_t hdr = 16 + 16 * count;
    struct Part {
        uint32_t dest;
        Bytes packed;
        uint32_t size;
    };
    std::vector<Part> parts;
    for (uint32_t k = 0; k < count; ++k) {
        const size_t e = base + 16 + 16 * k;
        const uint32_t off = le32(rom, e + 4), cs = le32(rom, e + 8);
        if (base + off + cs > rom.size()) die("a payload part runs past the end of the ROM");
        parts.push_back({le32(rom, e), Bytes(rom.begin() + base + off, rom.begin() + base + off + cs), le32(rom, e + 12)});
    }

    // the root filesystem
    std::vector<Entry> files = cpioRead(unxz(parts[1].packed.data(), parts[1].packed.size()));
    uint32_t ino = 0;
    for (const Entry& e : files) ino = e.ino > ino ? e.ino : ino;
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        const size_t c1 = a.find(':'), c2 = a.rfind(':');
        if (c1 == std::string::npos || c2 == c1) die("expected <host file>:<path in rootfs>:<octal mode>: " + a);
        Entry e;
        e.name = a.substr(c1 + 1, c2 - c1 - 1);
        while (!e.name.empty() && e.name[0] == '/') e.name.erase(0, 1);
        e.mode = 0100000 | static_cast<uint32_t>(strtoul(a.substr(c2 + 1).c_str(), nullptr, 8));
        e.data = readFile(a.substr(0, c1));
        bool replaced = false;
        for (Entry& old : files) {
            if (old.name != e.name) continue;
            e.ino = old.ino;
            old = e;
            replaced = true;
        }
        if (!replaced) {
            e.ino = ++ino;
            files.push_back(e);
        }
        printf("rompack: %s /%s, %zu bytes\n", replaced ? "replaced" : "added", e.name.c_str(), e.data.size());
    }
    const Bytes cpio = cpioWrite(files);
    const uint32_t oldEnd = parts[1].dest + parts[1].size, newEnd = parts[1].dest + static_cast<uint32_t>(cpio.size());
    parts[1].packed = xz(cpio);
    parts[1].size = static_cast<uint32_t>(cpio.size());

    // linux,initrd-end in the device tree: the one cell holding the old end
    Bytes dtb = unxz(parts[2].packed.data(), parts[2].packed.size());
    const uint8_t was[4] = {uint8_t(oldEnd >> 24), uint8_t(oldEnd >> 16), uint8_t(oldEnd >> 8), uint8_t(oldEnd)};
    int found = 0;
    for (size_t at = 0; at + 4 <= dtb.size(); at += 4) {
        if (memcmp(&dtb[at], was, 4) != 0) continue;
        dtb[at] = uint8_t(newEnd >> 24); dtb[at + 1] = uint8_t(newEnd >> 16);
        dtb[at + 2] = uint8_t(newEnd >> 8); dtb[at + 3] = uint8_t(newEnd);
        ++found;
    }
    if (found != 1) die("linux,initrd-end not found exactly once in the device tree");
    if (newEnd > parts[2].dest && parts[1].dest < parts[2].dest) die("the root filesystem would overlap the device tree");
    parts[2].packed = xz(dtb);

    // the ROM again
    rom.resize(base + hdr);
    uint32_t off = static_cast<uint32_t>(hdr);
    for (uint32_t k = 0; k < count; ++k) {
        const size_t e = base + 16 + 16 * k;
        putLe32(rom, e, parts[k].dest);
        putLe32(rom, e + 4, off);
        putLe32(rom, e + 8, static_cast<uint32_t>(parts[k].packed.size()));
        putLe32(rom, e + 12, parts[k].size);
        rom.insert(rom.end(), parts[k].packed.begin(), parts[k].packed.end());
        off += static_cast<uint32_t>(parts[k].packed.size());
    }
    while (rom.size() & 3) rom.push_back(0);
    FILE* f = fopen(argv[2], "w");
    if (!f) die(std::string("cannot write ") + argv[2]);
    for (size_t at = 0; at < rom.size(); at += 4) fprintf(f, "%08x\n", le32(rom, at));
    fclose(f);
    printf("rompack: root filesystem %u bytes (initrd-end 0x%08x), ROM %zu words\n", parts[1].size, newEnd, rom.size() / 4);
    return 0;
}
