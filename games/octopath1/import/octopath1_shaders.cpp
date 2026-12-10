// Octopath Traveler 1 on-device Maxwell shader extractor. Derived from the Octopath Traveler 2 extractor (UE4 4.27.2, Pak v11),
// where it was verified against Base 1.0.0. NOT verified for Octopath Traveler 1 (010057D006492000): its pak version and
// layout are still unknown. The OT2 notes below are kept for reference until they are checked against OT1:
// - Engine/GlobalShaderCache-SF_GLSL_SWITCH.bin and material/UI/effect .uexp assets contain
//   LZ4-block-compressed Switch GLSL shader blobs ("LSLG") embedding GLSLC control (0x98761234)
//   and Maxwell code blocks (0x12345678 graphics / 0x12345679 compute).
#include "octopath1_shaders.h"

#include <sys/stat.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "nxgame.h"

#if defined(__ANDROID__)
#include <android/log.h>
#define OLOG(...) __android_log_print(ANDROID_LOG_INFO, "octopath1import", __VA_ARGS__)
#else
#define OLOG(...) ((void)0)
#endif

#if defined(_WIN32)
#include <direct.h>
#endif

namespace octopath1 {

namespace {

struct Fail : std::runtime_error {
    using std::runtime_error::runtime_error;
};

constexpr uint32_t kPakMagic = 0x5A6F12E1u;
constexpr uint32_t kCtrlMagic = 0x98761234u;
constexpr uint32_t kCodeGraphics = 0x12345678u;
constexpr uint32_t kCodeCompute = 0x12345679u;

inline uint16_t le16(const uint8_t* p) {
    return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}
inline uint32_t le32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
inline int32_t sle32(const uint8_t* p) {
    return static_cast<int32_t>(le32(p));
}
inline uint64_t le64(const uint8_t* p) {
    return uint64_t(le32(p)) | (uint64_t(le32(p + 4)) << 32);
}
inline uint32_t be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
inline uint64_t up256(uint64_t x) { return (x + 0xffu) & ~uint64_t(0xffu); }

// First 16 hex chars of SHA-1 (matching nvn_shaders.cpp and libspirvharness.so).
std::string sha1_16(const uint8_t* data, size_t n) {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    auto rol = [](uint32_t x, int s) { return (x << s) | (x >> (32 - s)); };
    auto block = [&](const uint8_t* p) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++) w[i] = be32(p + 4 * i);
        for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) f = (b & c) | (~b & d), k = 0x5A827999u;
            else if (i < 40) f = b ^ c ^ d, k = 0x6ED9EBA1u;
            else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDCu;
            else f = b ^ c ^ d, k = 0xCA62C1D6u;
            uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d, d = c, c = rol(b, 30), b = a, a = t;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    };
    size_t i = 0;
    for (; i + 64 <= n; i += 64) block(data + i);
    uint8_t tail[128] = {};
    size_t rest = n - i;
    std::memcpy(tail, data + i, rest);
    tail[rest] = 0x80;
    size_t len = (rest + 1 + 8 <= 64) ? 64 : 128;
    uint64_t bits = uint64_t(n) * 8;
    for (int j = 0; j < 8; j++) tail[len - 1 - j] = uint8_t(bits >> (8 * j));
    block(tail);
    if (len == 128) block(tail + 64);
    char out[41];
    for (int j = 0; j < 5; j++) std::snprintf(out + 8 * j, 9, "%08x", h[j]);
    return std::string(out, 16);
}

// Self-contained bounds-checked raw LZ4 block decompressor (equivalent to LZ4_decompress_safe).
int lz4_decompress_block(const uint8_t* src, size_t src_sz, uint8_t* dst, size_t dst_cap) {
    size_t ip = 0, op = 0;
    while (ip < src_sz) {
        const uint8_t token = src[ip++];
        size_t lit_len = token >> 4;
        if (lit_len == 15) {
            uint8_t s;
            do {
                if (ip >= src_sz) return -1;
                s = src[ip++];
                lit_len += s;
            } while (s == 255);
        }
        if (ip + lit_len > src_sz || op + lit_len > dst_cap) return -1;
        if (lit_len) {
            std::memcpy(dst + op, src + ip, lit_len);
            ip += lit_len;
            op += lit_len;
        }
        if (ip >= src_sz) break;
        if (ip + 2 > src_sz) return -1;
        const size_t offset = size_t(src[ip]) | (size_t(src[ip + 1]) << 8);
        ip += 2;
        if (offset == 0 || offset > op) return -1;
        size_t match_len = (token & 0x0Fu) + 4;
        if ((token & 0x0Fu) == 15) {
            uint8_t s;
            do {
                if (ip >= src_sz) return -1;
                s = src[ip++];
                match_len += s;
            } while (s == 255);
        }
        if (op + match_len > dst_cap) return -1;
        size_t mp = op - offset;
        for (size_t k = 0; k < match_len; k++) dst[op++] = dst[mp++];
    }
    return static_cast<int>(op);
}

void make_dir(const std::string& p) {
#if defined(_WIN32)
    _mkdir(p.c_str());
#else
    mkdir(p.c_str(), 0755);
#endif
}

void write_file(const std::string& path, const uint8_t* p, size_t n) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f || std::fwrite(p, 1, n, f) != n) {
        if (f) std::fclose(f);
        throw Fail("cannot write " + path + " (" + std::strerror(errno) + ")");
    }
    if (std::fclose(f) != 0) throw Fail("cannot close " + path);
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool contains_icase(const std::string& hay_lower, const char* needle) {
    return hay_lower.find(needle) != std::string::npos;
}

bool starts_with(const std::string& s, const char* pfx) {
    size_t n = std::strlen(pfx);
    return s.size() >= n && std::memcmp(s.data(), pfx, n) == 0;
}

bool ends_with(const std::string& s, const char* sfx) {
    size_t n = std::strlen(sfx);
    return s.size() >= n && std::memcmp(s.data() + s.size() - n, sfx, n) == 0;
}

std::string stage_of(const uint8_t* code, size_t code_size, const uint8_t* ctrl) {
    uint32_t start = le32(ctrl + 0x708);
    if (start == 0 || (code_size >= 4 && le32(code) == kCodeCompute)) return "compute";
    if (code_size < 0x34) return "other";
    uint32_t t = (le32(code + 0x30) >> 10) & 0xFu;
    switch (t) {
    case 1: return "vertex";
    case 2: return "hull";
    case 3: return "domain";
    case 4: return "geometry";
    case 5: return "pixel";
    default: return "other";
    }
}

bool ctrl_fits_code(const uint8_t* d, size_t dsz, size_t p, size_t c) {
    if (c + 0x710 > dsz || p + 0x34 > dsz) return false;
    uint32_t s = le32(d + c + 0x704);
    uint32_t start = le32(d + c + 0x708);
    uint32_t plen = le32(d + c + 0x6f8);
    uint32_t csize = le32(d + c + 0x6fc);
    uint32_t coff = le32(d + c + 0x700);
    bool compute = (le32(d + p) == kCodeCompute) || (start == 0);
    if (s == 0 || p + s > dsz) return false;
    if (compute) {
        if (start != 0 && start != 0x100u && start != 0x30u) return false;
    } else {
        if (le32(d + p) != kCodeGraphics || start != 0x30u) return false;
    }
    if (start + plen > s) return false;
    if (csize) {
        if (coff != up256(start + plen) || s != up256(coff + csize)) return false;
    } else {
        if (s != up256(start + plen)) return false;
    }
    return true;
}

bool read_fstring(const uint8_t* buf, size_t sz, size_t& pos, std::string& out) {
    if (pos + 4 > sz) return false;
    int32_t n = sle32(buf + pos);
    pos += 4;
    if (n == 0) {
        out.clear();
        return true;
    }
    if (n > 0) {
        size_t len = size_t(n);
        if (pos + len > sz) return false;
        out.assign(reinterpret_cast<const char*>(buf + pos), len > 0 ? len - 1 : 0);
        pos += len;
        return true;
    }
    size_t u16_cnt = size_t(-n);
    if (pos + u16_cnt * 2 > sz) return false;
    out.clear();
    out.reserve(u16_cnt);
    for (size_t i = 0; i + 1 < u16_cnt; i++) {
        uint16_t ch = le16(buf + pos + i * 2);
        out.push_back(ch < 128 ? static_cast<char>(ch) : '?');
    }
    pos += u16_cnt * 2;
    return true;
}

struct PakEntryInfo {
    uint64_t offset = 0;
    uint64_t comp_size = 0;
    uint64_t uncomp_size = 0;
    uint32_t comp_method = 0;
    uint32_t block_count = 0;
    bool is_gsc = false;      // Engine/GlobalShaderCache-*.bin
    bool abs_blocks = false;  // UE4 Pak v4: compression block offsets are absolute in the pak (v5+: relative to the entry)
};

bool decode_pak_entry(const uint8_t* enc, size_t enc_sz, int32_t eoff, PakEntryInfo& out) {
    if (eoff < 0 || size_t(eoff) + 4 > enc_sz) return false;
    size_t pos = size_t(eoff);
    uint32_t flags = le32(enc + pos);
    pos += 4;
    const bool is_off32 = ((flags >> 31) & 1u) != 0;
    const bool is_unc32 = ((flags >> 30) & 1u) != 0;
    const bool is_sz32 = ((flags >> 29) & 1u) != 0;
    out.comp_method = (flags >> 23) & 0x3Fu;
    out.block_count = (flags >> 6) & 0xFFFFu;
    const uint32_t bs_field = flags & 0x3Fu;
    // UE4 Pak v11: when compression block size field == 0x3F, an explicit uint32 block size precedes Offset.
    if (bs_field == 0x3Fu) {
        if (pos + 4 > enc_sz) return false;
        pos += 4;
    }
    if (is_off32) {
        if (pos + 4 > enc_sz) return false;
        out.offset = le32(enc + pos);
        pos += 4;
    } else {
        if (pos + 8 > enc_sz) return false;
        out.offset = le64(enc + pos);
        pos += 8;
    }
    if (is_unc32) {
        if (pos + 4 > enc_sz) return false;
        out.uncomp_size = le32(enc + pos);
        pos += 4;
    } else {
        if (pos + 8 > enc_sz) return false;
        out.uncomp_size = le64(enc + pos);
        pos += 8;
    }
    if (out.comp_method != 0) {
        if (is_sz32) {
            if (pos + 4 > enc_sz) return false;
            out.comp_size = le32(enc + pos);
            pos += 4;
        } else {
            if (pos + 8 > enc_sz) return false;
            out.comp_size = le64(enc + pos);
            pos += 8;
        }
    } else {
        out.comp_size = out.uncomp_size;
    }
    return true;
}

bool read_pak_file(const nxi::GameImage& game, const nxi::GameImage::Entry& pak, const PakEntryInfo& e,
                   std::vector<uint8_t>& raw_buf, std::vector<uint8_t>& out_buf) {
    if (e.comp_method == 0) {
        const uint64_t hdr_sz = 53;
        if (e.offset + hdr_sz + e.uncomp_size > pak.size) return false;
        out_buf.resize(size_t(e.uncomp_size));
        return game.read(pak, e.offset + hdr_sz, out_buf.data(), out_buf.size()) == out_buf.size();
    }
    // Compressed entry header: Offset(8) + CompSize(8) + UncompSize(8) + CompMethod(4) + Hash(20) +
    // BlockCount(4) + BlockCount*16 + Flags(1) + CompBlockSize(4)
    const uint64_t hdr_sz = 48ull + 4ull + uint64_t(e.block_count) * 16ull + 5ull;
    const uint64_t total_read = hdr_sz + e.comp_size;
    if (e.offset + total_read > pak.size || total_read > (40u << 20)) return false;
    raw_buf.resize(size_t(total_read));
    if (game.read(pak, e.offset, raw_buf.data(), raw_buf.size()) != raw_buf.size()) return false;
    if (raw_buf.size() < 52) return false;
    const uint32_t bc = le32(raw_buf.data() + 48);
    if (bc == 0 || 52ull + uint64_t(bc) * 16ull > raw_buf.size()) return false;

    out_buf.resize(size_t(e.uncomp_size));
    size_t dst_pos = 0;
    for (uint32_t i = 0; i < bc; i++) {
        uint64_t bs = le64(raw_buf.data() + 52 + size_t(i) * 16);
        uint64_t be = le64(raw_buf.data() + 60 + size_t(i) * 16);
        if (e.abs_blocks) {
            if (bs < e.offset || be < e.offset) return false;
            bs -= e.offset;
            be -= e.offset;
        }
        if (be <= bs || be > raw_buf.size() || dst_pos >= out_buf.size()) return false;
        uLongf dst_len = static_cast<uLongf>(out_buf.size() - dst_pos);
        int zr = uncompress(out_buf.data() + dst_pos, &dst_len, raw_buf.data() + bs, static_cast<uLong>(be - bs));
        if (zr != Z_OK) return false;
        dst_pos += size_t(dst_len);
    }
    out_buf.resize(dst_pos);
    return true;
}

}  // namespace

long extract_shaders(const nxi::GameImage& game, const std::string& out_dir,
                     const std::function<void(int, int)>& progress, std::string& error) {
    try {
        make_dir(out_dir);

        // Octopath Traveler 1: the UE4 project folder and the pak name are not known yet, so look for
        // <Project>/Content/Paks/*.pak in the RomFS (the biggest "Switch" pak first, else the biggest pak).
        std::string pak_path, seen;
        {
            uint64_t best = 0;
            bool best_switch = false;
            for (const auto& top : game.list("")) {
                if (!top.second.dir) continue;
                const std::string dir = top.first + "/Content/Paks";
                for (const auto& f : game.list(dir)) {
                    const std::string& n = f.first;
                    if (f.second.dir || n.size() < 5 || n.compare(n.size() - 4, 4, ".pak") != 0) continue;
                    seen += dir + "/" + n + " ";
                    const bool sw = n.find("Switch") != std::string::npos;
                    if (pak_path.empty() || (sw && !best_switch) || (sw == best_switch && f.second.size > best)) {
                        pak_path = dir + "/" + n;
                        best = f.second.size;
                        best_switch = sw;
                    }
                }
            }
        }
        const nxi::GameImage::Entry* pak = pak_path.empty() ? nullptr : game.find(pak_path);
        if (!pak || pak->dir || pak->size < 256) {
            throw Fail("no <Project>/Content/Paks/*.pak found in the RomFS; top-level RomFS folders: " + [&] {
                std::string t;
                for (const auto& e : game.list("")) t += e.first + (e.second.dir ? "/ " : " ");
                return t;
            }());
        }

        if (progress) progress(0, 100);

        // 1. Parse UE4 Pak v11 footer.
        uint8_t tail[256];
        if (game.read(*pak, pak->size - sizeof(tail), tail, sizeof(tail)) != sizeof(tail)) {
            throw Fail("failed reading the pak footer");
        }
        int magic_pos = -1;
        for (int i = int(sizeof(tail)) - 4; i >= 17; i--) {
            if (le32(tail + i) == kPakMagic) {
                magic_pos = i;
                break;
            }
        }
        if (magic_pos < 17) throw Fail("invalid UE4 Pak footer magic");
        const uint32_t pak_ver = le32(tail + magic_pos + 4);
        if (pak_ver != 11 && pak_ver != 4) {
            throw Fail("UE4 Pak version " + std::to_string(pak_ver) + " in " + pak_path +
                       " (this importer reads v4 and v11). Paks seen: " + seen);
        }
        const bool is_v4 = pak_ver == 4;
        std::vector<PakEntryInfo> candidates;
        if (!is_v4) {
        const uint8_t* footer = tail + (magic_pos - 17);
        if (footer[16] != 0) throw Fail("encrypted UE4 Pak index is not supported");
        const uint64_t index_off = le64(footer + 25);
        const uint64_t index_sz = le64(footer + 33);
        if (index_off + index_sz > pak->size || index_sz > (64u << 20)) {
            throw Fail("invalid UE4 Pak index bounds");
        }

        // 2. Read Primary Index (holds EncodedPakEntries + FullDirectoryIndex offset).
        std::vector<uint8_t> pidx(static_cast<size_t>(index_sz));
        if (game.read(*pak, index_off, pidx.data(), pidx.size()) != pidx.size()) {
            throw Fail("failed reading the pak primary index");
        }
        size_t p = 0;
        std::string mount;
        if (!read_fstring(pidx.data(), pidx.size(), p, mount) || p + 16 > pidx.size()) {
            throw Fail("truncated UE4 Pak primary index");
        }
        p += 12;  // NumEntries (4) + PathHashSeed (8)
        uint32_t has_path_hash = le32(pidx.data() + p);
        p += 4;
        if (has_path_hash) p += 36;  // off(8) + sz(8) + sha1(20)
        if (p + 4 > pidx.size()) throw Fail("truncated UE4 Pak directory index header");
        uint32_t has_full_dir = le32(pidx.data() + p);
        p += 4;
        if (!has_full_dir || p + 40 > pidx.size()) throw Fail("UE4 Pak missing FullDirectoryIndex");
        const uint64_t fd_off = le64(pidx.data() + p);
        const uint64_t fd_sz = le64(pidx.data() + p + 8);
        p += 36;  // off(8) + sz(8) + sha1(20)
        const uint32_t enc_sz = le32(pidx.data() + p);
        p += 4;
        if (p + enc_sz > pidx.size() || fd_off + fd_sz > pak->size || fd_sz > (64u << 20)) {
            throw Fail("invalid UE4 Pak encoded entry / directory bounds");
        }
        const uint8_t* enc_data = pidx.data() + p;

        // 3. Parse FullDirectoryIndex and collect candidate shader containers.
        {
            std::vector<uint8_t> fdir(static_cast<size_t>(fd_sz));
            if (game.read(*pak, fd_off, fdir.data(), fdir.size()) != fdir.size()) {
                throw Fail("failed reading the pak directory index");
            }
            size_t q = 0;
            if (q + 4 > fdir.size()) throw Fail("truncated FullDirectoryIndex");
            const int32_t ndirs = sle32(fdir.data() + q);
            q += 4;
            std::string dname, fname;
            for (int32_t d = 0; d < ndirs; d++) {
                if (!read_fstring(fdir.data(), fdir.size(), q, dname) || q + 4 > fdir.size()) break;
                const int32_t nfiles = sle32(fdir.data() + q);
                q += 4;
                const std::string dl = to_lower_ascii(dname);
                const bool skip_dir =
                    contains_icase(dl, "/sound/") || contains_icase(dl, "/movie/") || contains_icase(dl, "/story/");
                for (int32_t f = 0; f < nfiles; f++) {
                    if (!read_fstring(fdir.data(), fdir.size(), q, fname) || q + 4 > fdir.size()) break;
                    const int32_t eoff = sle32(fdir.data() + q);
                    q += 4;
                    if (skip_dir) continue;
                    const bool is_gsc = fname.find("GlobalShaderCache") != std::string::npos;
                    if (!is_gsc) {
                        if (!ends_with(fname, ".uexp")) continue;
                        const std::string fl = to_lower_ascii(fname);
                        if (contains_icase(fl, "tx_") || contains_icase(fl, "md_") || contains_icase(fl, "anim") ||
                            contains_icase(fl, "vo_") || contains_icase(fl, "se_") || contains_icase(fl, "bgm_") ||
                            contains_icase(fl, "tutorial_") || contains_icase(fl, "seq_")) {
                            continue;
                        }
                        if (starts_with(fl, "tx") || starts_with(fl, "ri_") || starts_with(fl, "dt_") ||
                            starts_with(fl, "t_")) {
                            continue;
                        }
                    }
                    PakEntryInfo info;
                    if (!decode_pak_entry(enc_data, enc_sz, eoff, info)) continue;
                    if (is_gsc || (info.uncomp_size >= 1024 && info.uncomp_size <= (32u << 20))) {
                        candidates.push_back(info);
                    }
                }
            }
        }
        // Release primary index now that all candidate PakEntryInfo structs are decoded.
        std::vector<uint8_t>().swap(pidx);
        } else {
            // UE4 Pak v4 (UE4.18, Octopath Traveler 1): a flat index. Footer: [IndexEncrypted(1)] Magic(4) Version(4)
            // IndexOffset(8) IndexSize(8) IndexHash(20). Index: MountPoint FString, NumEntries(4), then per entry
            // Filename FString + FPakEntry (Offset, Size, UncompressedSize, CompressionMethod(4), Hash(20),
            // [BlockCount + 16-byte blocks when compressed], Flags(1), CompressionBlockSize(4)).
            if (tail[magic_pos - 1] != 0) throw Fail("encrypted UE4 Pak index is not supported");
            const uint64_t index_off = le64(tail + magic_pos + 8);
            const uint64_t index_sz = le64(tail + magic_pos + 16);
            if (index_sz == 0 || index_off + index_sz > pak->size || index_sz > (256u << 20)) {
                throw Fail("invalid UE4 Pak v4 index bounds (offset " + std::to_string(index_off) + ", size " +
                           std::to_string(index_sz) + ")");
            }
            std::vector<uint8_t> idx(static_cast<size_t>(index_sz));
            if (game.read(*pak, index_off, idx.data(), idx.size()) != idx.size()) {
                throw Fail("failed reading the pak v4 index");
            }
            size_t q = 0;
            std::string mount, name;
            if (!read_fstring(idx.data(), idx.size(), q, mount) || q + 4 > idx.size()) {
                throw Fail("truncated UE4 Pak v4 index");
            }
            const int32_t nent = sle32(idx.data() + q);
            q += 4;
            if (nent < 0 || nent > 4000000) throw Fail("implausible UE4 Pak v4 entry count " + std::to_string(nent));
            std::string listing = "# pak: " + pak_path + "  version 4  mount: " + mount + "  entries: " +
                                  std::to_string(nent) + "\n# name\toffset\tcomp_size\tuncomp_size\tmethod\tblocks\n";
            std::map<std::string, int> by_ext, by_group, by_method;
            for (int32_t i = 0; i < nent; i++) {
                if (!read_fstring(idx.data(), idx.size(), q, name)) throw Fail("truncated UE4 Pak v4 entry name");
                if (q + 48 > idx.size()) throw Fail("truncated UE4 Pak v4 entry");
                PakEntryInfo e;
                e.offset = le64(idx.data() + q);
                e.comp_size = le64(idx.data() + q + 8);
                e.uncomp_size = le64(idx.data() + q + 16);
                e.comp_method = le32(idx.data() + q + 24);
                e.abs_blocks = true;
                e.is_gsc = name.find("GlobalShaderCache") != std::string::npos;
                q += 48;  // 8+8+8+4 + Hash(20)
                if (e.comp_method != 0) {
                    if (q + 4 > idx.size()) throw Fail("truncated UE4 Pak v4 entry blocks");
                    e.block_count = le32(idx.data() + q);
                    q += 4;
                    if (e.block_count > 100000 || q + uint64_t(e.block_count) * 16 > idx.size()) {
                        throw Fail("invalid UE4 Pak v4 block table");
                    }
                    q += size_t(e.block_count) * 16;
                }
                if (q + 5 > idx.size()) throw Fail("truncated UE4 Pak v4 entry flags");
                q += 5;  // Flags(1) + CompressionBlockSize(4)

                const std::string nl = to_lower_ascii(name);
                const size_t dot = nl.find_last_of('.');
                const std::string ext = dot == std::string::npos ? "(none)" : nl.substr(dot);
                const bool is_gsc = name.find("GlobalShaderCache") != std::string::npos;
                const char* grp = is_gsc                       ? "global"
                                  : starts_with(name, "Engine/") ? "engine"
                                  : name.find("/Content/") != std::string::npos || starts_with(name, "Kingship/") ? "game"
                                                                 : "other";
                by_ext[ext]++;
                by_group[grp]++;
                by_method[std::to_string(e.comp_method)]++;
                char row[64 + 4 * 24];
                std::snprintf(row, sizeof row, "\t%llu\t%llu\t%llu\t%u\t%u\n", (unsigned long long)e.offset,
                              (unsigned long long)e.comp_size, (unsigned long long)e.uncomp_size, e.comp_method,
                              e.block_count);
                listing += name + row;

                const bool sound_or_movie = contains_icase(nl, "/sound/") || contains_icase(nl, "/movie/");
                if (is_gsc || (!sound_or_movie && ends_with(name, ".uexp") && e.uncomp_size >= 1024 &&
                               e.uncomp_size <= (32u << 20))) {
                    candidates.push_back(e);
                }
            }
            write_file(out_dir + "/pak_index.txt", reinterpret_cast<const uint8_t*>(listing.data()), listing.size());
            std::string sum = "pak v4: " + std::to_string(nent) + " entries, " + std::to_string(candidates.size()) +
                              " shader candidates. groups:";
            for (const auto& kv : by_group) sum += " " + kv.first + "=" + std::to_string(kv.second);
            sum += ". methods:";
            for (const auto& kv : by_method) sum += " " + kv.first + "=" + std::to_string(kv.second);
            sum += ". extensions:";
            for (const auto& kv : by_ext) sum += " " + kv.first + "=" + std::to_string(kv.second);
            OLOG("%s", sum.c_str());
            OLOG("pak v4 mount point '%s'; full listing in pak_index.txt", mount.c_str());
        }

        // Sort by Pak file offset for sequential AES-CTR I/O throughput.
        std::sort(candidates.begin(), candidates.end(),
                  [](const PakEntryInfo& a, const PakEntryInfo& b) { return a.offset < b.offset; });

        const std::string group = "octopath1_shd";
        const std::string gdir = out_dir + "/" + group;
        make_dir(gdir);

        std::string manifest =
            "id\tstage\tcode_off\tcode_size\tctrl_off\tctrl_size\tprogram_start\tprogram_bytes\tconst_off\tconst_size\t"
            "code_sha1_16\tcode_file\tctrl_file\n";

        std::set<std::string> seen_code;
        std::set<std::string> seen_ctrl;
        long written = 0;
        char line[512];
        size_t n_read = 0, n_fail = 0, n_lslg = 0, n_ctrl = 0, n_raw_glslc = 0, n_raw_code = 0;
        size_t n_ztry = 0, n_zok = 0, n_zglslc = 0;
        uint64_t n_bytes = 0;
        auto count4 = [](const uint8_t* d, size_t n, uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3) {
            size_t c = 0, pos = 0;
            while (pos + 4 <= n) {
                const uint8_t* h = static_cast<const uint8_t*>(std::memchr(d + pos, b0, n - pos - 3));
                if (!h) break;
                const size_t i = size_t(h - d);
                if (d[i + 1] == b1 && d[i + 2] == b2 && d[i + 3] == b3) c++;
                pos = i + 1;
            }
            return c;
        };

        auto emit_stage = [&](const uint8_t* base, size_t base_sz, size_t code_off, size_t ctrl_off, size_t ctrl_sz) {
            if (ctrl_off + 0x710 > base_sz) return;
            const uint32_t s = le32(base + ctrl_off + 0x704);
            if (s == 0 || code_off + s > base_sz) return;
            const std::string stage = stage_of(base + code_off, s, base + ctrl_off);
            if (stage == "other") return;

            const std::string h = sha1_16(base + code_off, size_t(s));
            if (!seen_code.insert(h).second) return;

            std::array<uint8_t, 0x880> ctrl_buf{};
            const size_t copy_len = std::min<size_t>(0x880, std::min(ctrl_sz, base_sz - ctrl_off));
            std::memcpy(ctrl_buf.data(), base + ctrl_off, copy_len);

            const std::string cf = "ctrl_" + sha1_16(ctrl_buf.data(), ctrl_buf.size()) + ".bin";
            write_file(gdir + "/code_" + h + ".bin", base + code_off, size_t(s));
            if (seen_ctrl.insert(cf).second) {
                write_file(gdir + "/" + cf, ctrl_buf.data(), ctrl_buf.size());
            }

            std::snprintf(
                line, sizeof line,
                "%s/0x%llx_%ld/%s\t%s\t0x%llx\t0x%x\t0x%llx\t0x%x\t0x%x\t0x%x\t0x%x\t0x%x\t%s\tcode_%s.bin\t%s\n",
                group.c_str(), (unsigned long long)code_off, written, stage.c_str(), stage.c_str(),
                (unsigned long long)code_off, s, (unsigned long long)ctrl_off, 0x880u,
                le32(base + ctrl_off + 0x708), le32(base + ctrl_off + 0x6f8),
                le32(base + ctrl_off + 0x700), le32(base + ctrl_off + 0x6fc),
                h.c_str(), h.c_str(), cf.c_str());
            manifest += line;
            written++;
        };

        // Looks for a GLSLC control block (0x98761234) and its Maxwell code (0x12345678) inside one uncompressed blob.
        auto try_blob = [&](const uint8_t* blob, size_t bsz) {
            for (size_t c = 0; c + 0x710 <= bsz; c++) {
                if (blob[c] != 0x34 || blob[c + 1] != 0x12 || blob[c + 2] != 0x76 || blob[c + 3] != 0x98) continue;
                n_ctrl++;
                const uint32_t s2 = le32(blob + c + 0x704);
                if (s2 == 0 || s2 > bsz) continue;
                bool matched = false;
                for (size_t p0 = 0; p0 + s2 <= bsz; p0++) {
                    if ((blob[p0] == 0x78 || blob[p0] == 0x79) && blob[p0 + 1] == 0x56 && blob[p0 + 2] == 0x34 &&
                        blob[p0 + 3] == 0x12 && ctrl_fits_code(blob, bsz, p0, c)) {
                        emit_stage(blob, bsz, p0, c, bsz - c);
                        matched = true;
                        break;
                    }
                }
                if (matched) break;
            }
        };
        // Inflates one zlib stream starting at src; returns the bytes consumed (0 when it is not a complete stream).
        std::vector<uint8_t> zbuf(8u << 20);
        size_t zlen = 0;
        auto inflate_at = [&](const uint8_t* src, size_t avail) -> size_t {
            z_stream zs{};
            if (inflateInit(&zs) != Z_OK) return 0;
            zs.next_in = const_cast<Bytef*>(src);
            zs.avail_in = static_cast<uInt>(std::min<size_t>(avail, 16u << 20));
            zs.next_out = zbuf.data();
            zs.avail_out = static_cast<uInt>(zbuf.size());
            const int r = inflate(&zs, Z_FINISH);
            size_t used = 0;
            if (r == Z_STREAM_END && zs.total_out >= 64) {
                zlen = zs.total_out;
                used = zs.total_in;
            }
            inflateEnd(&zs);
            return used;
        };
        std::vector<uint8_t> raw_buf, file_buf, dec_buf;
        const int total = std::max(1, int(candidates.size()));

        // 4. Scan candidate files for LZ4-compressed "LSLG" UE4 Switch shader blobs.
        for (size_t ci = 0; ci < candidates.size(); ci++) {
            if (progress && (ci % 16 == 0)) progress(int(ci), total);
            if (!read_pak_file(game, *pak, candidates[ci], raw_buf, file_buf)) {
                n_fail++;
                continue;
            }
            const uint8_t* data = file_buf.data();
            const size_t n = file_buf.size();
            n_read++;
            n_bytes += n;
            if (candidates[ci].is_gsc) {  // a small report on the global shader cache, to learn how shaders are stored
                std::string rep_txt = "GlobalShaderCache: " + std::to_string(n) + " bytes\nfirst 192 bytes:\n";
                char hx[16];
                for (size_t i = 0; i < std::min<size_t>(192, n); i++) {
                    std::snprintf(hx, sizeof hx, "%02x%s", data[i], (i % 16 == 15) ? "\n" : " ");
                    rep_txt += hx;
                }
                rep_txt += "\nascii strings (8+ chars, first 60):\n";
                int shown = 0;
                for (size_t i = 0; i < n && shown < 60;) {
                    size_t j = i;
                    while (j < n && data[j] >= 32 && data[j] < 127) j++;
                    if (j - i >= 8) {
                        rep_txt += std::to_string(i) + ": " + std::string(reinterpret_cast<const char*>(data + i), std::min<size_t>(j - i, 100)) + "\n";
                        shown++;
                    }
                    i = j + 1;
                }
                write_file(out_dir + "/pak_probe.txt", reinterpret_cast<const uint8_t*>(rep_txt.data()), rep_txt.size());
            }
            if (ci < 400 && n >= 8) {  // raw scan of the first files: shaders stored without the LSLG wrapper?
                n_raw_glslc += count4(data, n, 0x34, 0x12, 0x76, 0x98);
                n_raw_code += count4(data, n, 0x78, 0x56, 0x34, 0x12);
            }
            size_t pos = 0;
            while (pos + 4 <= n) {
                const uint8_t* hit = static_cast<const uint8_t*>(std::memchr(data + pos, 'L', n - pos - 3));
                if (!hit) break;
                const size_t idx = size_t(hit - data);
                if (data[idx + 1] != 'S' || data[idx + 2] != 'L' || data[idx + 3] != 'G') {
                    pos = idx + 1;
                    continue;
                }
                pos = idx + 4;
                n_lslg++;
                const size_t backs[4] = {1, 2, 3, 0};
                for (size_t back : backs) {
                    if (idx < back + 4) continue;
                    const size_t s_off = idx - back;
                    const uint32_t csz = le32(data + s_off - 4);
                    if (csz < 32 || s_off + csz + 5 > n) continue;
                    const uint32_t usz = le32(data + s_off + csz);
                    const uint8_t freq = data[s_off + csz + 4];
                    if (freq > 5 || usz < csz || usz > (4u << 20)) continue;

                    const uint8_t* blob = nullptr;
                    size_t bsz = usz;
                    if (back == 0 && csz == usz) {
                        blob = data + s_off;
                    } else {
                        dec_buf.resize(usz);
                        if (lz4_decompress_block(data + s_off, csz, dec_buf.data(), usz) != int(usz)) continue;
                        if (std::memcmp(dec_buf.data(), "LSLG", 4) != 0) continue;
                        blob = dec_buf.data();
                    }

                    // Locate GLSLC control (0x98761234) and matching Maxwell code (0x12345678 / 0x12345679).
                    for (size_t c = 0; c + 0x710 <= bsz; c++) {
                        if (blob[c] != 0x34 || blob[c + 1] != 0x12 || blob[c + 2] != 0x76 || blob[c + 3] != 0x98)
                            continue;
                        n_ctrl++;
                        const uint32_t s = le32(blob + c + 0x704);
                        if (s == 0 || s > bsz) continue;
                        bool matched = false;
                        for (size_t p0 = 0; p0 + s <= bsz; p0++) {
                            if ((blob[p0] == 0x78 || blob[p0] == 0x79) && blob[p0 + 1] == 0x56 &&
                                blob[p0 + 2] == 0x34 && blob[p0 + 3] == 0x12 &&
                                ctrl_fits_code(blob, bsz, p0, c)) {
                                emit_stage(blob, bsz, p0, c, bsz - c);
                                matched = true;
                                break;
                            }
                        }
                        if (matched) break;
                    }

                    pos = s_off + csz + 5;
                    break;
                }
            }

            // Shaders kept as plain zlib streams (UE4.18): try to inflate every possible stream start.
            for (size_t zp = 0; zp + 8 < n;) {
                const uint8_t* h = static_cast<const uint8_t*>(std::memchr(data + zp, 0x78, n - zp - 8));
                if (!h) break;
                const size_t zi = size_t(h - data);
                const uint8_t b1 = data[zi + 1];
                if (b1 != 0x9c && b1 != 0xda && b1 != 0x5e && b1 != 0x01) {
                    zp = zi + 1;
                    continue;
                }
                n_ztry++;
                const size_t used = inflate_at(data + zi, n - zi);
                if (used == 0) {
                    zp = zi + 1;
                    continue;
                }
                n_zok++;
                const size_t before = n_ctrl;
                try_blob(zbuf.data(), zlen);
                if (n_ctrl != before) n_zglslc++;
                zp = zi + used;
            }
        }

        {
            char st[560];
            std::snprintf(st, sizeof st,
                          "shader scan: %zu candidate files, %zu read (%llu MB), %zu failed to read, 'LSLG' hits %zu, "
                          "GLSLC controls %zu, shader blocks written %ld; raw scan of the first 400 files: GLSLC magic %zu, "
                          "Maxwell code magic %zu; zlib streams tried %zu, inflated %zu, with GLSLC %zu",
                          candidates.size(), n_read, (unsigned long long)(n_bytes >> 20), n_fail, n_lslg, n_ctrl, written,
                          n_raw_glslc, n_raw_code, n_ztry, n_zok, n_zglslc);
            OLOG("%s", st);
            if (written == 0) throw Fail(std::string("0 valid Maxwell shader blocks extracted from the pak (pak v") +
                                         std::to_string(pak_ver) + "). " + st + ". Full file list: pak_index.txt");
        }
        write_file(gdir + "/manifest.tsv", reinterpret_cast<const uint8_t*>(manifest.data()), manifest.size());
        if (progress) progress(total, total);
        return written;
    } catch (const Fail& e) {
        error = e.what();
    } catch (const std::bad_alloc&) {
        error = "out of memory while extracting shaders";
    }
    return -1;
}

}  // namespace octopath1
