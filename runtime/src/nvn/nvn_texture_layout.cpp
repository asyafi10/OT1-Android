// Texture storage layout (docs/NVN.md, N4): how many bytes of a memory pool an NVN texture occupies, and how it is
// aligned. The SDK driver computes this through its device's surface-layout object, which only its own
// nvnDeviceInitialize (talking to the GPU kernel driver) sets up, so we compute it here: Maxwell block-linear.
//
// Format facts come from the driver's own format table (sdk+0xd34198 in SDK 16.2, 0x30 bytes per NVNformat):
//   word 2: block width (byte 0), block height (byte 1); word 4: bytes per block (byte 0).
// Block linear: the image is cut into GOBs of 64 bytes x 8 rows; GOBs stack vertically into blocks of
// 1..16 GOBs (the block height, picked per mip level from the level's height); a level's rows of blocks are
// 64-byte aligned in width and block-aligned in height. Pre-tiled data (BNTX) is laid out the same way, so the
// sizes must not come out smaller than the real driver's.
#include <algorithm>

#include "nvn.h"
#include "nvn_tiling.h"

namespace nx::nvn {

namespace {

constexpr uint64_t kFormatTable = 0xd34198;  // in sdk (SDK 16.2: Wonder)
constexpr uint32_t kFormatCount = 0xd0;
constexpr uint32_t kFormatEntry = 0x30;

struct FormatInfo {
    uint32_t block_w = 1, block_h = 1, bytes = 4;
};

// The table moves with the SDK (P5R's 13.3.2 has it at sdk+0xcd0d90; 0xd34198 is past the end of that module, and
// every format came out 1x1, 4 bytes). It is found by its entries: R8 (0x1) 1x1 of 1 byte, BC3 (0x44) 4x4 of 16,
// ASTC 12x12 (0x86) 12x12. Wonder's offset is tried first.
bool format_table_at(const LoadedModule& m, uint64_t off) {
    if (off + uint64_t(kFormatCount) * kFormatEntry > m.size) return false;
    auto word = [&](uint32_t format, int k) {
        return reinterpret_cast<const uint32_t*>(m.base + off + uint64_t(format) * kFormatEntry)[k];
    };
    return (word(0x1, 2) & 0xFFFF) == 0x0101 && (word(0x1, 4) & 0xFF) == 1 && (word(0x44, 2) & 0xFFFF) == 0x0404 &&
           (word(0x44, 4) & 0xFF) == 16 && (word(0x86, 2) & 0xFFFF) == 0x0C0C;
}

// Where the format facts are: the dims pair (block width, block height) of format f is at dims0 + f * stride, and the
// bytes per block is the byte at that address + rel. SDK 12 to 16 (and P5R, Wonder): 0x30-byte entries, dims at +8, bytes
// at +16. Older NVN drivers (OT1's API 53) use another entry size; they are found by the run of ASTC block sizes.
struct FormatTable {
    uint64_t dims0 = 0;
    uint32_t stride = 0x30;
    int32_t rel = 8;
};

// ASTC block sizes in format order (4x4 .. 12x12): 14 entries of 16 bytes.
constexpr uint8_t kAstcDims[14][2] = {{4, 4}, {5, 4}, {5, 5}, {6, 5},  {6, 6},   {8, 5},   {8, 6},
                                      {8, 8}, {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12}};

FormatTable find_generic_table(const LoadedModule& m) {
    const uint8_t* d = reinterpret_cast<const uint8_t*>(m.base);
    const size_t n = m.size;
    size_t best_run = 0, best_p = 0, best_s = 0;
    for (size_t p = 0x100; p + 14 * 0x80 < n; p++) {
        if (d[p] != 4 || d[p + 1] != 4) continue;
        for (uint32_t S = 0x10; S <= 0x80; S += 4) {
            size_t k = 1;
            while (k < 14 && d[p + k * S] == kAstcDims[k][0] && d[p + k * S + 1] == kAstcDims[k][1]) k++;
            if (k > best_run) best_run = k, best_p = p, best_s = S;
            if (k < 14) continue;
            // ASTC 12x12 is format 0x86 (UNORM run: starts at 0x79) or 0x94 (sRGB run: starts at 0x87).
            for (uint32_t first : {0x79u, 0x87u}) {
                if (p < size_t(first) * S) continue;
                const size_t dims0 = p - size_t(first) * S;
                if (dims0 + size_t(0x100) * S > n) continue;
                for (int32_t rel = -int32_t(S) + 2; rel < int32_t(S); rel++) {
                    if (rel == 0 || rel == 1) continue;
                    bool ok = true;
                    for (size_t j = 0; j < 14 && ok; j++) ok = d[p + j * S + rel] == 16;
                    ok = ok && d[dims0 + S] == 1 && d[dims0 + S + 1] == 1 && d[dims0 + S + rel] == 1;           // R8
                    ok = ok && d[dims0 + 0x44 * S] == 4 && d[dims0 + 0x44 * S + 1] == 4 && d[dims0 + 0x44 * S + rel] == 16;  // BC3
                    if (ok) return {m.base + dims0, S, rel};
                }
            }
        }
    }
    // Not found: say how far the closest run got and show the bytes there, to read the layout by hand.
    log("nvn: no ASTC run in the driver; closest: %zu of 14 sizes at stride 0x%zx near %s", best_run, best_s,
        describe(m.base + best_p).c_str());
    if (best_p + 64 < n) {
        char hex[200] = {};
        for (int i = 0; i < 48; i++) std::snprintf(hex + i * 3, 4, "%02x ", d[best_p - 8 + i]);
        log("nvn: bytes from %s - 8: %s", describe(m.base + best_p).c_str(), hex);
    }
    return {};
}

FormatTable format_table() {
    const LoadedModule* m = module_at(find_symbol("nvnBootstrapLoader"));
    if (!m) return {};
    if (format_table_at(*m, kFormatTable)) return {m->base + kFormatTable + 8, kFormatEntry, 8};
    for (uint64_t off = 0; off + uint64_t(kFormatCount) * kFormatEntry <= m->size; off += 4)
        if (format_table_at(*m, off)) {
            log("nvn: format table at %s", describe(m->base + off).c_str());
            return {m->base + off + 8, kFormatEntry, 8};
        }
    FormatTable t = find_generic_table(*m);
    if (t.dims0) {
        log("nvn: format table (found by its ASTC sizes) dims at %s, entry 0x%x bytes, bytes-per-block at %+d",
            describe(t.dims0).c_str(), t.stride, t.rel);
        return t;
    }
    log("nvn: format table not found: every format taken as 1x1, 4 bytes");
    return {};
}

FormatInfo format_info(uint32_t format) {
    static const FormatTable table = format_table();
    FormatInfo f;
    if (!table.dims0 || format >= kFormatCount) return f;
    const uint8_t* e = reinterpret_cast<const uint8_t*>(table.dims0 + uint64_t(format) * table.stride);
    uint32_t bw = e[0], bh = e[1], bytes = e[table.rel];
    if (bw && bh && bytes) f = {bw, bh, bytes};
    return f;
}

uint32_t div_up(uint32_t a, uint32_t b) { return (a + b - 1) / b; }

struct Layout {
    uint64_t size = 0, alignment = 512;
};

Layout compute(CPU& c, uint64_t builder) {
    uint32_t target = uint32_t(driver(c, "nvnTextureBuilderGetTarget", {builder}));
    uint32_t format = uint32_t(driver(c, "nvnTextureBuilderGetFormat", {builder}));
    uint32_t flags = uint32_t(driver(c, "nvnTextureBuilderGetFlags", {builder}));
    uint32_t width = std::max<uint32_t>(1, uint32_t(driver(c, "nvnTextureBuilderGetWidth", {builder})));
    uint32_t height = std::max<uint32_t>(1, uint32_t(driver(c, "nvnTextureBuilderGetHeight", {builder})));
    uint32_t depth = std::max<uint32_t>(1, uint32_t(driver(c, "nvnTextureBuilderGetDepth", {builder})));
    if (target == 8 || target == 9) depth = std::max<uint32_t>(depth, 6u);
    uint32_t levels = std::max<uint32_t>(1, uint32_t(driver(c, "nvnTextureBuilderGetLevels", {builder})));
    uint32_t samples = std::max<uint32_t>(1, uint32_t(driver(c, "nvnTextureBuilderGetSamples", {builder})));
    uint32_t stride = uint32_t(driver(c, "nvnTextureBuilderGetStride", {builder}));
    FormatInfo f = format_info(format);
    Layout l;
    if (target == 10) {  // NVN_TEXTURE_TARGET_BUFFER: linear 1D array of texels
        l.size = uint64_t(width) * f.bytes;
        l.alignment = std::max<uint64_t>(f.bytes, 16);
        return l;
    }
    if (stride) {  // linear (pitch) texture
        l.size = uint64_t(stride) * div_up(height, f.block_h) * depth;
        l.alignment = 0x100;
        return l;
    }
    const bool is3d = (target == 2);
    uint64_t layer = 0;
    uint32_t bh0 = 1, bd0 = 1;
    if (is3d) default_block_dims_3d(div_up(height, f.block_h), depth, bh0, bd0);
    else bh0 = default_block_height_gobs(div_up(height, f.block_h));
    {
        uint64_t tmp = scratch(c, 16);
        st<uint64_t>(tmp, 0);
        if (driver(c, "nvnTextureBuilderGetPackagedTextureLayout", {builder, tmp}) & 0xFF) {
            uint32_t lay0 = ld<uint32_t>(tmp) & 0xFFu;
            uint32_t log_bh = lay0 & 0xFu;
            uint32_t log_bd = (lay0 >> 4) & 0xFu;
            if (log_bh <= 5) bh0 = 1u << log_bh;
            if (is3d && log_bd <= 5) bd0 = 1u << log_bd;
        }
    }
    for (uint32_t level = 0; level < levels; level++) {
        uint32_t w = std::max(1u, width >> level), h = std::max(1u, height >> level);
        uint32_t d = is3d ? std::max(1u, depth >> level) : 1u;
        uint32_t cols = div_up(w, f.block_w), rows = div_up(h, f.block_h);
        uint32_t bh = bh0, bd = bd0;
        if (level > 0) {
            uint32_t gobs = div_up(rows, 8), mh = 1;
            while (mh < gobs && mh < 32) mh <<= 1;
            bh = std::min(bh0, mh);
            if (is3d) {
                uint32_t md = 1;
                while (md < d && md < 32) md <<= 1;
                bd = std::min(bd0, md);
            }
        }
        uint64_t pitch = (uint64_t(cols) * f.bytes + 63) & ~63ull;
        uint64_t tall = (uint64_t(rows) + 8 * bh - 1) / (8 * bh) * (8 * bh);
        uint64_t deep = is3d ? ((uint64_t(d) + bd - 1) / bd * bd) : 1ull;
        layer += pitch * tall * deep;
    }
    uint64_t block = 512ull * bh0 * bd0;  // one block: 64 bytes x 8 rows x block height x block depth
    layer = (layer + block - 1) / block * block;
    l.size = layer * (is3d ? 1ull : depth) * samples;
    // Standard Tegra X1 block-linear textures align to 1 GOB (512 bytes); compressible/display targets align to block.
    // Metroid Dread's XTX (.bctex) loader copies the 0x200-byte header + texels into the pool and advances by
    // GetStorageAlignment() to reach pixel data, so returning block (0x2000) shifted every large texture by +0x1E00.
    l.alignment = (flags & 0x101u) ? block : 512ull;
    return l;
}

void GetStorageSize(CPU& c) { c.x[0] = compute(c, c.x[0]).size; }            // size_t (const NVNtextureBuilder*)
void GetStorageAlignment(CPU& c) { c.x[0] = compute(c, c.x[0]).alignment; }  // size_t (const NVNtextureBuilder*)
void GetStorageClass(CPU& c) { c.x[0] = 0; }  // NVNstorageClass: only matters for compression / sparse tiles

}  // namespace

uint64_t texture_storage_size(CPU& c, uint64_t builder) { return compute(c, builder).size; }

void format_block(uint32_t format, uint32_t& block_w, uint32_t& block_h, uint32_t& bytes) {
    FormatInfo f = format_info(format);
    block_w = f.block_w, block_h = f.block_h, bytes = f.bytes;
}

NX_HLE("nvnTextureBuilderGetStorageSize", GetStorageSize);
NX_HLE("nvnTextureBuilderGetStorageAlignment", GetStorageAlignment);
NX_HLE("nvnTextureBuilderGetStorageClass", GetStorageClass);
NX_HLE("nvnTextureBuilderGetRawStorageClass", GetStorageClass);
NX_HLE("nvnTextureGetStorageClass", GetStorageClass);

}  // namespace nx::nvn
