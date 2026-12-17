/* Tomba assets held resident through the framework's resident disc packs
 * (mod_resident.h): read once from the effective (mod-patched) disc, decoded
 * with the original GAM codec, SHA-256 verified and cached per mod plan. No
 * compiler, Python, generated game C, source checkout or external extractor is
 * involved, and the pack never holds initialized game state. */
#include "mod_plugins.h"
#include "mod_resident.h"
#include "psx_sha256.h"
#include "tomba_seamless_assets.h"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <memory>
#include <recomp_compression.h>
#include <string>
#include <vector>

namespace {
struct CatalogEntry {
    const char *path;
    uint32_t lba, size;
    const char *source_sha256;   /* whole sectors */
    uint32_t decoded_size;       /* nonzero: GAM-compressed */
    const char *decoded_sha256;
};
#ifndef TOMBA_SEAMLESS_CATALOG_HEADER
#define TOMBA_SEAMLESS_CATALOG_HEADER "tomba_seamless_catalog.inc"
#endif
#include TOMBA_SEAMLESS_CATALOG_HEADER

constexpr uint32_t kGamTag = 0x444D4147u; /* 'GAMD' */
std::vector<TombaAsset> assets;

std::string digest(const uint8_t *p, size_t n) {
    uint8_t hash[32];
    char hex[65];
    psx_sha256_compute(p, n, hash);
    for (unsigned i = 0; i < 32; i++) std::snprintf(hex + i * 2, 3, "%02x", hash[i]);
    return hex;
}

/* Original GAM files must decode to their catalogued output; a decode
 * mismatch there is a codec defect and fails preparation. A mod-changed GAM
 * file that does not decode keeps the game's own decompressor for it. */
int derive(PSXResidentSink *sink, uint32_t file, const uint8_t *data, uint32_t size, int stock, void *) {
    const auto &item = catalog[file];
    if (!item.decoded_size) return 1;
    // The last token can extend 254 bytes beyond the declared size.
    constexpr uint32_t limit = 2u << 20;
    rcc_buffer out;
    rcc_gam_state state;
    if (rcc_decode_gam_v1(data, size, limit + 254, &out, &state) != RCC_OK)
        return stock ? 0 : 1;
    const auto release = [](rcc_buffer *p) { rcc_release_v1(p); };
    const std::unique_ptr<rcc_buffer, decltype(release)> owner(&out, release);
    if (state.size > limit) return stock ? 0 : 1;
    if (stock && (out.size != item.decoded_size || digest(out.data, out.size) != item.decoded_sha256))
        return 0;
    const uint32_t meta[4] = {state.size, state.flags, uint32_t(out.size), 0};
    return psx_resident_emit(sink, file, kGamTag, meta, out.data, uint32_t(out.size));
}
}  // namespace

extern "C" double tomba_seamless_now_ms(void) {
    return std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

extern "C" const TombaAsset *tomba_seamless_prepare(uint32_t *count) {
    static PSXResidentFile files[std::size(catalog)];
    for (size_t i = 0; i < std::size(catalog); i++)
        files[i] = {catalog[i].path, catalog[i].size, catalog[i].source_sha256};
    PSXResidentSpec spec{};
    spec.struct_size = sizeof spec;
    spec.title = "TombaRecomp";
#ifndef TOMBA_SEAMLESS_PACK_FORMAT
#define TOMBA_SEAMLESS_PACK_FORMAT "scus94236-gam-v2"
#endif
    spec.format = TOMBA_SEAMLESS_PACK_FORMAT;
    spec.files = files;
    spec.file_count = uint32_t(std::size(files));
    spec.policy = PSX_RESIDENT_ALLOW_MODIFIED;
    spec.derive = derive;
    assets.clear();
    *count = 0;
    const PSXResidentPack *pack = psx_resident_prepare(&spec);
    if (!pack) return nullptr;
    assets.resize(std::size(catalog));
    for (uint32_t i = 0; i < assets.size(); i++) {
        auto &a = assets[i];
        a.raw = psx_resident_file(pack, i, &a.size, &a.raw_len);
        a.lba = psx_resident_file_lba(pack, i);
    }
    for (uint32_t d = 0; d < psx_resident_derived_count(pack); d++) {
        uint32_t file = 0, tag = 0, meta[4] = {}, size = 0;
        const uint8_t *p = psx_resident_derived(pack, d, &file, &tag, meta, &size);
        if (!p || tag != kGamTag || file >= assets.size()) continue;
        assets[file].decoded = p;
        assets[file].decoded_len = size;
        assets[file].declared = meta[0];
        assets[file].codec_state = meta[1];
    }
    psx_mod_counter_add("tomba.seamless.modified_files", psx_resident_modified_files(pack));
    *count = uint32_t(assets.size());
    return assets.data();
}
