#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <MinHook.h>

#include <algorithm>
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
#include "../util/signature.hpp"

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
constexpr size_t DIALOG_BYTES = 0x4000; // Dialog object extents (area at +0x27D8).
constexpr uint64_t HOOK_FRESH_MS = 300; // Detour heartbeat: map open window.

// Per-frame map hover/update call (MapForGoblins' unique 57-byte prologue
// AOB, used verbatim with permission under MIT). __fastcall: rcx = PlaceName
// panel, rdx = focused pin (may be null), r8 = live WorldMapArea =
// dialogBase + 0x27D8. Fires only while the map is open — the heartbeat
// gates map-open state without any state byte.
using MapHoverFn = void *(*)(void *, void *, void *);
MapHoverFn gOriginalHover = nullptr;
std::atomic<uintptr_t> gLiveArea{0};
std::atomic<uint64_t> gLastHookMs{0};

void *mapHoverDetour(void *panel, void *item, void *mapArea) {
    gLastHookMs.store(GetTickCount64(), std::memory_order_relaxed);
    gLiveArea.store(reinterpret_cast<uintptr_t>(mapArea), std::memory_order_relaxed);
    return gOriginalHover(panel, item, mapArea);
}

FullscreenHookState gHookState;
FullscreenHookState *fullscreenHook() { return &gHookState; }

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

// MSVC RTTI (64-bit): a vtable pointer is preceded by its
// CompleteObjectLocator; the COL's TypeDescriptor is image-relative (RVA).
// Reading the type name through the game's own PE relocation data is
// build-independent — no version-specific vtable addresses involved.
bool typeName(uintptr_t vtable, uintptr_t imageBase, char (&name)[96]) {
    if (vtable < sizeof(uintptr_t))
        return false;
    uintptr_t locator = 0;
    if (!read(vtable - sizeof(uintptr_t), locator))
        return false;
    // 64-bit COL: signature(4) offset(4) cdOffset(4) tdRva(4) classDescriptorRva(4) selfRva(4).
    uint32_t col[6] = {};
    if (!read(locator, col) || col[0] != 1 || !col[3])
        return false;
    // TypeDescriptor name follows its two image-relative vftable pointers.
    if (!read(imageBase + col[3] + 16, name))
        return false;
    return name[0] == '.' && name[1] == '?' && name[2] == 'A' && (name[3] == 'V' || name[3] == 'U');
}

bool matches(const char (&name)[96], const char *literal) {
    return std::strncmp(name, literal, sizeof(name)) == 0;
}
} // namespace

// Locates the WorldMapArea / WorldMapDialog TypeDescriptors by scanning the
// game image for their RTTI names; stores the descriptor RVAs (used later to
// validate instances) and the vtables that reference them.
bool FullscreenMapView::buildVtableAnchor() {
    if (areaTdRvas_.empty()) {
        if (anchorFailed_)
            return false;
        constexpr size_t CHUNK = 4u << 20;
        std::vector<uint8_t> buffer(CHUNK);
        // Pass 1: TypeDescriptors — their name literal sits at td+16, and a
        // descriptor is a {vftable ptr, spare ptr, name} structure. Any
        // pointer pair followed by the name works as a finder.
        std::vector<uint32_t> areaTd, dialogTd;
        for (uintptr_t base = imageBase_; base < imageBase_ + imageSize_; base += CHUNK) {
            size_t bytes = static_cast<size_t>(std::min<uint64_t>(CHUNK, imageBase_ + imageSize_ - base));
            if (!readBytes(base, buffer.data(), bytes))
                break;
            for (size_t offset = 0; offset + 96 <= bytes; offset += alignof(uintptr_t)) {
                if (std::memcmp(buffer.data() + offset, ".?AV", 4) != 0)
                    continue;
                char name[96]{};
                std::memcpy(name, buffer.data() + offset, 95);
                name[95] = 0;
                if (matches(name, ".?AVWorldMapArea@CS@@") || matches(name, ".?AVWorldMapDialog@@"))
                    // The descriptor starts 16 bytes before its name.
                    (matches(name, ".?AVWorldMapArea@CS@@") ? areaTd : dialogTd).push_back(static_cast<uint32_t>(base + offset - 16 - imageBase_));
            }
        }
        if (areaTd.empty()) {
            anchorFailed_ = true;
            log("fullscreen-map RTTI anchor failed: WorldMapArea type descriptor not found in image");
            return false;
        }
        areaTdRvas_ = areaTd;
        dialogTdRvas_ = dialogTd;
        // Diagnostics: report what was found, once per session.
        char line[128];
        std::snprintf(line, sizeof(line), "fullscreen-map RTTI anchor: area-td=%zu dialog-td=%zu", areaTd.size(), dialogTd.size());
        log(line);
    }
    return !areaTdRvas_.empty();
}

// Static full-map canvas rect at +0x350 (shared by template and live area).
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

// Live viewport signature: the visible rect must be a real sub-rect of the
// canvas (the template carries the full canvas or zeros, never a window).
bool FullscreenMapView::looksLive(uintptr_t area, bool requireOpenPage) const {
    int32_t page = -1;
    float panX = 0, panY = 0, zoom = 0, visible[4] = {};
    if (!readAreaState(area, page, panX, panY, zoom, visible))
        return false;
    if (std::fabs(visible[2] - visible[0]) < PAGE_TOLERANCE || std::fabs(visible[3] - visible[1]) < PAGE_TOLERANCE || visible[0] < -PAGE_TOLERANCE ||
        visible[1] < -PAGE_TOLERANCE || visible[2] > MARKER_SPACE + PAGE_TOLERANCE || visible[3] > MARKER_SPACE + PAGE_TOLERANCE)
        return false;
    if (requireOpenPage && page < 0)
        return false;
    return true;
}

// True when the object's primary vtable names one of the given TypeDescriptor
// RVAs (vtable -> CompleteObjectLocator -> tdRva).
bool FullscreenMapView::isA(uintptr_t object, const std::vector<uint32_t> &tdRvas) const {
    if (!object)
        return false;
    uintptr_t vtable = 0;
    if (!read(object, vtable) || vtable < sizeof(uintptr_t))
        return false;
    uintptr_t locator = 0;
    if (!read(vtable - sizeof(uintptr_t), locator))
        return false;
    uint32_t col[6] = {};
    if (!read(locator, col) || col[0] != 1)
        return false;
    return std::find(tdRvas.begin(), tdRvas.end(), col[3]) != tdRvas.end();
}

// Primary: CSMenuMan's inline root dialog stack — the same structure the
// display-state reader walks for LogoMenu roots. WorldMapDialog roots are
// pushed while the map is open and give the live area at +0x27D8.
bool FullscreenMapView::resolveRoots(uintptr_t menu) {
    if (!menu)
        return false;
    constexpr uint32_t ROOTS = 0x30;
    auto end = DIALOG_BYTES - sizeof(uintptr_t); // Bounded scan of the menu object.
    for (uintptr_t slot = ROOTS; slot <= end; slot += sizeof(uintptr_t)) {
        uintptr_t root = 0;
        if (!read(menu + slot, root))
            return false;
        if (!root || root < 0x10000 || (root & 7))
            continue;
        if (isA(root, dialogTdRvas_)) {
            uintptr_t area = pointer(root + 0x27D8);
            if (area && validateArea(area) && looksLive(area, false)) {
                dialog_ = root;
                area_ = area;
                resolvedByRoots_ = true;
                return true;
            }
        }
    }
    return false;
}

// Fallback: bounded private-memory heap scan for live CS::WorldMapArea
// instances. The scan cursor persists across calls so resumed attempts do not
// rescan the same memory.
bool FullscreenMapView::resolveScan() {
    if (!imageBase_ || !imageSize_ || !buildVtableAnchor())
        return false;
    constexpr size_t CHUNK = 1u << 20;
    constexpr size_t BUDGET = 256u << 20; // Bytes scanned per attempt (256 MiB, resumable).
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
                    if (looksLive(candidate, false) && std::find(candidates_.begin(), candidates_.end(), candidate) == candidates_.end())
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

// Prefer an open-page instance; fall back to any live candidate. The template
// is deprioritized permanently after first rejection.
bool FullscreenMapView::select() {
    candidates_.erase(std::remove_if(candidates_.begin(), candidates_.end(),
                                     [&](uintptr_t candidate) {
                                         return candidate == rejectedArea_ || !validateArea(candidate) || !looksLive(candidate, false);
                                     }),
                      candidates_.end());
    for (uintptr_t candidate : candidates_) {
        int32_t page = -1;
        float panX = 0, panY = 0, zoom = 0, visible[4] = {};
        if (readAreaState(candidate, page, panX, panY, zoom, visible) && page >= 0) {
            area_ = candidate;
            return true;
        }
    }
    area_ = candidates_.empty() ? 0 : candidates_.front();
    return area_ != 0;
}

// Primary resolution: locate the per-frame map hover call by its unique
// 57-byte prologue and hook it with MinHook. Its r8 hands us the live
// WorldMapArea every frame the map is open — no memory scan, no template
// ambiguity, build-independent as long as the prologue survives.
bool FullscreenMapView::installHook() {
    if (gHookState.installed.load(std::memory_order_acquire))
        return true;
    if (gHookState.patternFailed.load(std::memory_order_acquire))
        return false;
    static const util::Signature hoverPattern("40 55 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 D9 48 81 EC B0 00 00 00 48 C7 45 B7 FE FF FF FF 48 89 9C 24 08 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 45 1F 49 8B F8");
    auto target = hoverPattern.scan();
    if (!target) {
        gHookState.patternFailed.store(true, std::memory_order_release);
        log("fullscreen-map hover AOB not found in this build");
        return false;
    }
    if (MH_Initialize() != MH_OK && MH_Initialize() != MH_ERROR_ALREADY_INITIALIZED) {
        gHookState.patternFailed.store(true, std::memory_order_release);
        return false;
    }
    if (MH_CreateHook(target.as<void *>(), reinterpret_cast<void *>(&mapHoverDetour), reinterpret_cast<void **>(&gOriginalHover)) != MH_OK ||
        MH_EnableHook(target.as<void *>()) != MH_OK) {
        gHookState.patternFailed.store(true, std::memory_order_release);
        log("fullscreen-map hover hook install failed");
        return false;
    }
    gHookState.installed.store(true, std::memory_order_release);
    char line[128];
    std::snprintf(line, sizeof(line), "fullscreen-map hover hook installed at +%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(target.as<void *>()) - imageBase_));
    log(line);
    return true;
}

bool FullscreenMapView::resolve() {
    if (!api)
        return false;
    if (GetTickCount64() < nextResolveAttempt_)
        return false;
    nextResolveAttempt_ = GetTickCount64() + 2000;
    if (!parseImage())
        return false;
    // Primary: the per-frame hover hook publishes the live area directly.
    if (installHook()) {
        auto hookFresh = GetTickCount64() - gLastHookMs.load(std::memory_order_relaxed) <= HOOK_FRESH_MS;
        auto hooked = gLiveArea.load(std::memory_order_relaxed);
        if (hooked && hookFresh && validateArea(hooked) && looksLive(hooked, false)) {
            dialog_ = hooked - 0x27D8;
            area_ = hooked;
            candidates_.clear();
            resolvedByRoots_ = true;
            resolutionTick_ = GetTickCount64();
            if (!loggedResolution_) {
                loggedResolution_ = true;
                log("fullscreen-map area resolved (per-frame hover hook)");
            }
            return true;
        }
        // Hook installed but not firing (map closed): nothing to do until it
        // opens — do not burn the scan budget while the map is closed.
        if (gHookState.installed.load(std::memory_order_acquire))
            return false;
    }
    if (!buildVtableAnchor())
        return false;
    bool ok = resolveRoots(api->getGameAddresses().csMenuManImp);
    if (!ok)
        ok = resolveScan() && select();
    else
        select();
    if (ok) {
        resolutionTick_ = GetTickCount64();
        if (!loggedResolution_) {
            loggedResolution_ = true;
            log(resolvedByRoots_ ? "fullscreen-map area resolved (menu root stack)" : "fullscreen-map area resolved (RTTI heap scan)");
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
    dialog_ = 0;
    // Keep candidates_: map-open reallocation usually returns the same
    // addresses; select() revalidates each candidate every read anyway.
}

bool FullscreenMapView::readView(FullscreenView &view) {
    view = {};
    std::lock_guard lock(publishMutex_);
    if (!publishedValid_)
        return false;
    view.valid = true;
    view.areaNo = publishedPage_;
    view.panX = publishedPan_[0];
    view.panY = publishedPan_[1];
    view.zoom = publishedZoom_;
    return true;
}

// Update-thread entry: all resolve/scan work happens here (~60 Hz), never on
// the render thread — a multi-second memory scan must not freeze the frame.
// The render thread only consumes the published snapshot.
void FullscreenMapView::update() {
    if (!api)
        return;
    // State heartbeat: every 10 s while nothing is resolved, one line that
    // names the current blocker. A silent feature is undiagnosable.
    auto now = GetTickCount64();
    if (!area_ && now >= nextResolveAttempt_) {
        static const char *lastReason = nullptr;
        const char *reason = gHookState.installed.load(std::memory_order_acquire) ? "hover hook installed, waiting for map open"
                             : gHookState.patternFailed.load(std::memory_order_acquire)      ? "hover AOB not found in this build"
                                                                                             : "resolving";
        if (reason != lastReason) {
            lastReason = reason;
            char line[160];
            std::snprintf(line, sizeof(line), "fullscreen-map state: %s", reason);
            log(line);
        }
    }
    FullscreenView view;
    view.areaNo = -1;
    auto refresh = [&]() {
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
    if (!refresh()) {
        // Re-resolve when the dialog was replaced (every map open) or the
        // area read went stale. Roots are tried first, then the scan.
        if (!resolve())
            view.valid = false;
        else if (!refresh()) {
            if (viewReadFailures_ < 5) {
                ++viewReadFailures_;
                char line[160];
                std::snprintf(line, sizeof(line), "fullscreen-map viewport read rejected: area=%llx dialog=%llx", static_cast<unsigned long long>(area_),
                              static_cast<unsigned long long>(dialog_));
                log(line);
            }
            reset();
        }
    }
    // Bounded post-resolution diagnostics: diff the live area and its dialog
    // root for ~14 s (7 probes) so layout drift on this build shows up early.
    if (view.valid && resolutionTick_ && GetTickCount64() - resolutionTick_ <= 14000 && GetTickCount64() >= nextDiffTick_) {
        nextDiffTick_ = GetTickCount64() + 2000;
        runDiffProbe(area_, dialog_);
    }
    std::lock_guard lock(publishMutex_);
    publishedValid_ = view.valid;
    if (view.valid) {
        publishedPage_ = view.areaNo;
        publishedPan_[0] = view.panX;
        publishedPan_[1] = view.panY;
        publishedZoom_ = view.zoom;
    }
}

// Diagnostic: snapshot the area and dialog objects; log only the dwords that
// changed between consecutive snapshots (offset + hex + float view).
void FullscreenMapView::runDiffProbe(uintptr_t area, uintptr_t dialog) {
    const uintptr_t targets[2] = {area, dialog};
    constexpr size_t bytesFor[2] = {0x1000, 0x400};
    for (size_t slot = 0; slot < 2; ++slot) {
        DiffSnapshot &snap = diffSnapshot_[slot];
        uintptr_t target = targets[slot];
        if (!target || target < 0x10000) {
            snap.base = 0;
            continue;
        }
        std::vector<uint8_t> next(bytesFor[slot]);
        if (!readBytes(target, next.data(), next.size())) {
            snap.base = 0;
            continue;
        }
        if (snap.base == target && snap.data.size() == next.size()) {
            char line[1024];
            int written = 0, changes = 0;
            for (size_t offset = 0; offset + 4 <= next.size(); offset += 4) {
                uint32_t prev, cur;
                std::memcpy(&prev, snap.data.data() + offset, 4);
                std::memcpy(&cur, next.data() + offset, 4);
                if (prev == cur)
                    continue;
                ++changes;
                float prevF, curF;
                std::memcpy(&prevF, &prev, 4);
                std::memcpy(&curF, &cur, 4);
                int n = std::snprintf(line + written, sizeof(line) - static_cast<size_t>(written), "%s+0x%zx:%08x(%g>%g)", changes > 1 ? " " : "", offset, cur, prevF, curF);
                if (n < 0 || static_cast<size_t>(n) >= sizeof(line) - static_cast<size_t>(written))
                    break;
                written += n;
            }
            if (changes) {
                char header[96];
                std::snprintf(header, sizeof(header), "fullscreen-map diff slot=%zu(%s) base=%llx changed=%d: %s", slot, slot == 0 ? "area" : "dialog",
                              static_cast<unsigned long long>(target), changes, line);
                log(header);
            }
        }
        snap.base = target;
        snap.data = std::move(next);
    }
}

} // namespace er::minimap
