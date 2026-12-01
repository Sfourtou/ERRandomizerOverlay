#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "fullmap.hpp"

#include "api.h"
#include "resources.hpp"

extern EROverlayAPI *api;

namespace er::minimap {
FullscreenMapView gFullscreenMap;
namespace {
// Live CS::WorldMapArea layout per ERR-MapForGoblins-DLL (MIT), by VirusAlex
// (live-confirmed on 2.6.2.0): the fullscreen map's viewport state lives on
// the area hanging off the WorldMapDialog at dialog+0x27D8. The dialog (and
// its area) is recreated on every map open; menu-chain instances with the
// same canvas rect are templates whose viewport never moves.
constexpr float MARKER_SPACE = 10496.f; // Static full-map canvas rect at +0x350.
constexpr float RECT_TOLERANCE = 1.f;
constexpr float PAGE_TOLERANCE = 16.f;

bool readBytes(uintptr_t address, void *value, size_t bytes) {
    SIZE_T copied = 0;
    return address && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(address), value, bytes, &copied) && copied == bytes;
}
template<typename T>
bool read(uintptr_t address, T &value) {
    return readBytes(address, &value, sizeof(value));
}
uintptr_t pointer(uintptr_t address) {
    uintptr_t value = 0;
    return read(address, value) ? value : 0;
}
bool finite(float value) { return std::isfinite(value) && std::fabs(value) < 1e7f; }

void log(const char *line) { std::fprintf(stderr, "[Minimap] %s\n", line); }

// MSVC RTTI: read the type name of the object a vtable belongs to. A vtable
// pointer is preceded by its CompleteObjectLocator, whose TypeDescriptor is
// image-relative — so a candidate vtable yields ".?AVWorldMapArea@CS@@"
// without any build-specific address.
template<size_t N>
bool vtableTypeName(uintptr_t vtable, char (&name)[N]) {
    if (vtable < sizeof(uintptr_t))
        return false;
    uintptr_t locator = 0;
    if (!read(vtable - sizeof(uintptr_t), locator))
        return false;
    std::array<uint32_t, 6> col{};
    if (!read(locator, col) || col[0] != 1 || !col[5] || !col[3] || locator < col[5])
        return false;
    // TypeDescriptor name follows its two vftable pointers (+16), matching
    // menuTypeMatches() in the minimap's own RTTI reader.
    return read(locator - col[5] + col[3] + 16, name) && name[0] == '.' && name[1] == '?' && name[2] == 'A' && (name[3] == 'V' || name[3] == 'U');
}
} // namespace

// Build-independent vtable anchor: walk the game image for the WorldMapArea
// vftable whose RTTI type name matches, then record every candidate so the
// scan can recognize instances on this exact build. The image is chunk-read
// once (a per-pointer ReadProcessMemory walk over ~64 MiB would take minutes).
bool FullscreenMapView::buildVtableAnchor() {
    if (vftables_.empty()) {
        if (anchorFailed_)
            return false;
        constexpr size_t CHUNK = 4u << 20;
        constexpr size_t MAX_CANDIDATES = 16;
        std::vector<uint8_t> buffer(CHUNK);
        for (uintptr_t base = imageBase_; base < imageBase_ + imageSize_; base += CHUNK) {
            size_t bytes = static_cast<size_t>(std::min<uint64_t>(CHUNK, imageBase_ + imageSize_ - base));
            if (!readBytes(base, buffer.data(), bytes))
                break;
            for (size_t offset = 0; offset + sizeof(uintptr_t) <= bytes; offset += alignof(uintptr_t)) {
                uintptr_t vtable;
                std::memcpy(&vtable, buffer.data() + offset, sizeof(vtable));
                if (vtable < imageBase_ || vtable >= imageBase_ + imageSize_)
                    continue;
                char name[64]{};
                if (!vtableTypeName(vtable, name))
                    continue;
                if (std::strncmp(name, ".?AVWorldMapArea@CS@@", sizeof(name)) == 0) {
                    vftables_.push_back(vtable);
                    if (vftables_.size() >= MAX_CANDIDATES)
                        break;
                }
            }
            if (vftables_.size() >= MAX_CANDIDATES)
                break;
        }
        if (vftables_.empty()) {
            anchorFailed_ = true;
            log("fullscreen-map RTTI anchor failed: WorldMapArea vtable not found in image");
            return false;
        }
    }
    return !vftables_.empty();
}

// The live area carries the static full-map canvas rect at +0x350 (shared
// with the template instance, so it alone cannot pick the live object).
bool FullscreenMapView::validateArea(uintptr_t area) const {
    if (!area)
        return false;
    float rect[4] = {};
    if (!read(area + 0x350, rect) || std::fabs(rect[0]) > RECT_TOLERANCE || std::fabs(rect[1]) > RECT_TOLERANCE ||
        std::fabs(rect[2] - MARKER_SPACE) > RECT_TOLERANCE || std::fabs(rect[3] - MARKER_SPACE) > RECT_TOLERANCE)
        return false;
    return true;
}

// Per-page viewport: pan/zoom in canvas px and the on-screen visible rect.
// Values outside sane ranges mean the object is not a live viewport (or the
// dialog closed mid-read); callers hide rather than draw garbage.
bool FullscreenMapView::readAreaState(uintptr_t area, int32_t &page, float &panX, float &panY, float &zoom, float visible[4]) const {
    page = -1;
    panX = panY = zoom = 0;
    if (!read(area + 0x904, page) || !read(area + 0x378, panX) || !read(area + 0x37C, panY) || !read(area + 0x380, zoom) || !read(area + 0x340, visible))
        return false;
    // Page is world*10+sublayer (0 overworld, 1 underground, 10/11 DLC); the
    // game writes -1 for other pages. Unknown pages must not reject the
    // object: the cursor can legitimately leave the overworld canvas.
    return page >= -1 && page <= 11 && finite(panX) && finite(panY) && std::isfinite(zoom) && zoom >= 0.001f && zoom <= 100.f;
}

bool FullscreenMapView::resolveChains(uintptr_t menu) {
    if (!menu)
        return false;
    uintptr_t candidates[2] = {pointer(menu + 0x2DB0), 0};
    if (nativeApi && nativeApi->readGameLayout) {
        ERGameLayout layout{};
        if (nativeApi->readGameLayout(&layout) && layout.size >= offsetof(ERGameLayout, menuOwnerOffset) + sizeof(layout.menuOwnerOffset)) {
            uintptr_t owner = pointer(menu + layout.menuOwnerOffset);
            if (owner)
                candidates[1] = pointer(owner + 0x2DB0);
        }
    }
    for (size_t i = 0; i < std::size(candidates); ++i) {
        if (candidates[i] && validateArea(candidates[i]))
            return candidates[i] != 0;
    }
    return false;
}

// RTTI-anchored heap scan for live CS::WorldMapArea instances. Instances may
// be freed and reallocated on every map open; the scan cursor persists across
// calls so resumption does not rescan the same memory.
bool FullscreenMapView::resolveScan() {
    if (!imageBase_ || !imageSize_ || !buildVtableAnchor())
        return false;
    constexpr size_t CHUNK = 1u << 20;
    constexpr size_t BUDGET = 1u << 30; // Bytes scanned per attempt (1 GiB).
    size_t scanned = 0;
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    uintptr_t address = scanCursor_ ? scanCursor_ : reinterpret_cast<uintptr_t>(info.lpMinimumApplicationAddress);
    const uintptr_t end = reinterpret_cast<uintptr_t>(info.lpMaximumApplicationAddress);
    std::vector<uint8_t> buffer(CHUNK);
    while (address < end && scanned < BUDGET) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<const void *>(address), &mbi, sizeof(mbi)))
            break;
        uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        bool writable = (mbi.State & MEM_COMMIT) && mbi.Type == MEM_PRIVATE && !(mbi.Protect & PAGE_GUARD) &&
                        (mbi.Protect == PAGE_READWRITE || mbi.Protect == PAGE_WRITECOPY || mbi.Protect == PAGE_EXECUTE_READWRITE ||
                         mbi.Protect == PAGE_EXECUTE_WRITECOPY);
        if (writable) {
            for (uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress); base < next && scanned < BUDGET; base += CHUNK) {
                size_t bytes = static_cast<size_t>(std::min<uint64_t>(CHUNK, next - base));
                if (!readBytes(base, buffer.data(), bytes))
                    break;
                scanned += bytes;
                for (size_t offset = 0; offset + sizeof(uintptr_t) <= bytes; offset += alignof(uintptr_t)) {
                    uintptr_t candidate;
                    std::memcpy(&candidate, buffer.data() + offset, sizeof(candidate));
                    if (candidate < 0x10000 || candidate & 7)
                        continue;
                    // Cheap pre-filter before the multi-read fingerprint.
                    if (!validateArea(candidate))
                        continue;
                    int32_t page = -1;
                    float panX = 0, panY = 0, zoom = 0, visible[4] = {};
                    if (!readAreaState(candidate, page, panX, panY, zoom, visible))
                        continue;
                    // Live viewport signature: the visible rect must be a
                    // proper sub-rect of the canvas — a template carries the
                    // default full canvas or zeros, never a real window.
                    if (std::fabs(visible[2] - visible[0]) < PAGE_TOLERANCE || std::fabs(visible[3] - visible[1]) < PAGE_TOLERANCE ||
                        visible[0] < -PAGE_TOLERANCE || visible[1] < -PAGE_TOLERANCE || visible[2] > MARKER_SPACE + PAGE_TOLERANCE ||
                        visible[3] > MARKER_SPACE + PAGE_TOLERANCE)
                        continue;
                    if (std::find(candidates_.begin(), candidates_.end(), candidate) == candidates_.end())
                        candidates_.push_back(candidate);
                }
            }
        }
        address = next;
    }
    scanCursor_ = address < end ? address : 0;
    return !candidates_.empty();
}

bool FullscreenMapView::parseImage() {
    if (imageBase_)
        return true;
    if (!api)
        return false;
    auto addresses = api->getGameAddresses();
    if (!addresses.gameBase)
        return false;
    imageBase_ = addresses.gameBase;
    uint16_t dos[2]{};
    if (!read(imageBase_, dos) || dos[0] != 0x5A4D) { // 'MZ'
        imageBase_ = 0;
        return false;
    }
    uint32_t eLfaNew = 0;
    if (!read(imageBase_ + 0x3C, eLfaNew) || !eLfaNew || eLfaNew > 0x10000000) {
        imageBase_ = 0;
        return false;
    }
    uint32_t signature = 0, sizeOfImage = 0;
    if (!read(imageBase_ + eLfaNew, signature) || signature != 0x00004550 || !read(imageBase_ + eLfaNew + 0x50, sizeOfImage) || !sizeOfImage) {
        imageBase_ = 0;
        return false;
    }
    imageSize_ = sizeOfImage;
    return true;
}

void FullscreenMapView::pickCandidate() {
    // Prefer the instance that already reports a live-open page (0/1/10/11);
    // keep the template instance deprioritized so it never wins selection.
    for (uintptr_t candidate : candidates_) {
        int32_t page = -1;
        float panX = 0, panY = 0, zoom = 0, visible[4] = {};
        if (readAreaState(candidate, page, panX, panY, zoom, visible) && (page == 0 || page == 1 || page == 10 || page == 11) && candidate != rejectedArea_) {
            area_ = candidate;
            return;
        }
    }
    for (uintptr_t candidate : candidates_) {
        if (candidate != rejectedArea_) {
            area_ = candidate;
            return;
        }
    }
    area_ = 0;
}

bool FullscreenMapView::resolve() {
    if (!api)
        return false;
    if (GetTickCount64() < nextResolveAttempt_)
        return false;
    nextResolveAttempt_ = GetTickCount64() + 2000;
    if (!parseImage())
        return false;
    // Fast path: menu-chain instances. On builds where the chain holds the
    // live dialog area this resolves without scanning; when the chain serves
    // the template (pan/zoom/visible never move), the viewport-read check
    // rejects it and the RTTI scan takes over.
    bool chained = false;
    if (resolveChains(api->getGameAddresses().csMenuManImp)) {
        candidates_.push_back(pointer(api->getGameAddresses().csMenuManImp + 0x2DB0));
        if (nativeApi && nativeApi->readGameLayout) {
            ERGameLayout layout{};
            if (nativeApi->readGameLayout(&layout) && layout.size >= offsetof(ERGameLayout, menuOwnerOffset) + sizeof(layout.menuOwnerOffset)) {
                uintptr_t owner = pointer(api->getGameAddresses().csMenuManImp + layout.menuOwnerOffset);
                if (owner) {
                    uintptr_t chainedArea = pointer(owner + 0x2DB0);
                    if (chainedArea)
                        candidates_.push_back(chainedArea);
                }
            }
        }
        chained = !candidates_.empty();
    }
    bool ok = (pickCandidate(), area_ != 0);
    if (!ok)
        ok = resolveScan() && (pickCandidate(), area_ != 0);
    if (ok) {
        // Reject the template permanently: an instance whose viewport reads
        // as canvas-wide defaults is not live.
        int32_t page = -1;
        float panX = 0, panY = 0, zoom = 0, visible[4] = {};
        for (uintptr_t candidate : candidates_) {
            if (candidate == area_)
                continue;
            if (readAreaState(candidate, page, panX, panY, zoom, visible) && (std::fabs(visible[2] - visible[0]) < PAGE_TOLERANCE || std::fabs(visible[3] - visible[1]) < PAGE_TOLERANCE))
                rejectedArea_ = candidate;
        }
        if (!loggedChain_ && chained) {
            loggedChain_ = true;
            log("fullscreen-map area resolved (menu chain, live-checked)");
        } else if (!loggedScan_ && !chained) {
            loggedScan_ = true;
            log("fullscreen-map area resolved (RTTI scan)");
        }
    } else {
        ++resolveFailures_;
        if (resolveFailures_ == 1 || resolveFailures_ % 15 == 0) {
            char line[220];
            std::snprintf(line, sizeof(line), "fullscreen-map area NOT resolved (attempt %llu): base=%llx size=%llx %s", static_cast<unsigned long long>(resolveFailures_),
                          static_cast<unsigned long long>(imageBase_), static_cast<unsigned long long>(imageSize_), anchorFailed_ ? "RTTI anchor failed" : "no live instance found");
            log(line);
        }
    }
    return ok;
}

void FullscreenMapView::reset() {
    area_ = 0;
    // Keep candidates_: map-open reallocation usually returns the same
    // addresses; the selection revalidates each candidate every read anyway.
}

bool FullscreenMapView::readView(FullscreenView &view) {
    view = {};
    if (!api)
        return false;
    auto valid = [&]() {
        if (!area_)
            return false;
        int32_t page = -1;
        float panX = 0, panY = 0, zoom = 0, visible[4] = {};
        if (!readAreaState(area_, page, panX, panY, zoom, visible))
            return false;
        view.valid = true;
        view.areaNo = page;
        view.panX = panX;
        view.panY = panY;
        view.zoom = zoom;
        return true;
    };
    if (valid())
        return true;
    if (!resolve())
        return false;
    pickCandidate();
    if (!valid()) {
        if (viewReadFailures_ < 5) {
            ++viewReadFailures_;
            char line[160];
            std::snprintf(line, sizeof(line), "fullscreen-map viewport read rejected: area=%llx", static_cast<unsigned long long>(area_));
            log(line);
        }
        return reset(), false;
    }
    return true;
}

} // namespace er::minimap
