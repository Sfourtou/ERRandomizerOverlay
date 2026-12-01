#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "fullmap.hpp"

#include "api.h"
#include "resources.hpp"

extern EROverlayAPI *api;

namespace er::minimap {
FullscreenMapView gFullscreenMap;
namespace {
// Cursor vtable RVA on ref build 2.2.9.6/2.6.2.0 (imagebase 0x140000000).
// Fullscreen map viewport layout from ERR-MapForGoblins-DLL (MIT), by VirusAlex.
constexpr uintptr_t CURSOR_VTABLE_RVA = 0x2b29a90;
constexpr float MARKER_SPACE = 10496.f; // Static full-map rect at WorldMapArea+0x350.
constexpr float RECT_TOLERANCE = 1.f;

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
} // namespace

// The cursor is valid only when its WorldMapArea reports the static full-map
// rect in marker space. This also rejects pointers that merely look like
// cursor objects after a stale resolve.
bool FullscreenMapView::validateCursor(uintptr_t cursor) {
    if (!cursor)
        return false;
    uintptr_t area = pointer(cursor + 0xF0);
    if (!area)
        return false;
    // The static full-map rect is the build-independent fingerprint. The vtable
    // match is an additional signal only (it is version-specific); accept the
    // object when the rect matches even if the vtable differs from the ref build.
    float rect[4] = {};
    if (!read(area + 0x350, rect) || std::fabs(rect[0]) > RECT_TOLERANCE || std::fabs(rect[1]) > RECT_TOLERANCE ||
        std::fabs(rect[2] - MARKER_SPACE) > RECT_TOLERANCE || std::fabs(rect[3] - MARKER_SPACE) > RECT_TOLERANCE)
        return false;
    return true;
}

// Full fingerprint for scan hits: rect fingerprint plus the live-open checks the
// read path itself uses (open page areaNo and a bounded zoom). A bare rect match
// proved insufficient: an unrelated self-referential object embedding
// [0, 0, 10496, 10496] passed the rect alone and broke every later read.
bool FullscreenMapView::validateCursorLive(uintptr_t cursor) {
    if (!validateCursor(cursor))
        return false;
    uintptr_t area = pointer(cursor + 0xF0);
    if (!area)
        return false;
    int32_t areaNo = -1;
    float panX = 0, panY = 0, zoom = 0;
    if (!read(area + 0x6E, areaNo) || !read(area + 0x378, panX) || !read(area + 0x37C, panY) || !read(area + 0x380, zoom))
        return false;
    if (areaNo != 0 && areaNo != 1 && areaNo != 10)
        return false;
    if (!finite(panX) || !finite(panY) || !std::isfinite(zoom) || zoom < 0.001f || zoom > 100.f)
        return false;
    return true;
}

bool FullscreenMapView::resolvePrimary(uintptr_t menu) {
    resolvePrimaryFailed_ = false;
    if (!menu) {
        resolvePrimaryFailed_ = true;
        return false;
    }
    // Preferred chain: CSMenuManImp +0x2DB0 -> WorldMapCursorControl. Also try
    // the menu owner (the dialog host) at the same offset, matching how the
    // minimap reaches its view through menu + menuOwnerOffset.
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
        if (candidates[i] && validateCursor(candidates[i])) {
            cursor_ = candidates[i];
            area_ = pointer(cursor_ + 0xF0);
            resolvedPath_ = i == 0 ? 1 : 2;
            return area_ != 0;
        }
    }
    resolvePrimaryFailed_ = true;
    return false;
}

// Fallback A: the dialog owns the cursor — scan the dialog object itself (a few
// KiB) for member pointers whose target passes the FULL live fingerprint. Small
// search space, near-zero false positives. Preferred over the wide heap scan.
bool FullscreenMapView::resolveByDialogScan(uintptr_t menu) {
    if (!menu)
        return false;
    uintptr_t owner = menu;
    if (nativeApi && nativeApi->readGameLayout) {
        ERGameLayout layout{};
        if (nativeApi->readGameLayout(&layout) && layout.size >= offsetof(ERGameLayout, menuOwnerOffset) + sizeof(layout.menuOwnerOffset)) {
            uintptr_t ownerCandidate = pointer(menu + layout.menuOwnerOffset);
            if (ownerCandidate)
                owner = ownerCandidate;
        }
    }
    if (!owner)
        return false;
    // The dialog embeds its children/controls; 0x8000 covers the goblins docs'
    // dialog extents with margin. Only candidates inside the dialog's own
    // allocation are checked (bounds are unknown, so cap the window).
    for (uintptr_t offset = 0; offset < 0x8000; offset += 8) {
        uintptr_t candidate = pointer(owner + offset);
        if (!candidate || candidate < 0x10000 || candidate & 7)
            continue;
        if (validateCursorLive(candidate)) {
            cursor_ = candidate;
            area_ = pointer(cursor_ + 0xF0);
            resolvedPath_ = 3;
            return true;
        }
    }
    return false;
}

// Fallback B: scan committed PRIVATE writable memory for the cursor by its
// build-independent fingerprint (rect + live-open checks). Bounded per attempt.
bool FullscreenMapView::resolveByScan() {
    if (!imageBase_ || !imageSize_)
        return false;
    constexpr size_t CHUNK = 1u << 20;
    constexpr size_t BUDGET = 1u << 30; // Bytes scanned per attempt (1 GiB).
    size_t scanned = 0;
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    uintptr_t address = reinterpret_cast<uintptr_t>(info.lpMinimumApplicationAddress);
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
                    uintptr_t area = pointer(candidate + 0xF0);
                    if (!area || area < 0x10000)
                        continue;
                    if (validateCursorLive(candidate)) {
                        cursor_ = candidate;
                        area_ = area;
                        resolvedPath_ = 3;
                        return true;
                    }
                }
            }
        }
        address = next;
    }
    return false;
}

bool FullscreenMapView::resolve() {
    if (!api)
        return false;
    if (!imageBase_) {
        auto addresses = api->getGameAddresses();
        if (!addresses.gameBase)
            return false;
        imageBase_ = addresses.gameBase;
        uint16_t dos[2]{};
        if (!read(imageBase_, dos) || dos[0] != 0x5A4D) { // 'MZ'
            reset();
            return false;
        }
        uint32_t eLfaNew = 0;
        if (!read(imageBase_ + 0x3C, eLfaNew) || !eLfaNew || eLfaNew > 0x10000000)
            return reset(), false;
        uint32_t signature = 0, sizeOfImage = 0;
        if (!read(imageBase_ + eLfaNew, signature) || signature != 0x00004550 || !read(imageBase_ + eLfaNew + 0x50, sizeOfImage) || !sizeOfImage) {
            reset();
            return false;
        }
        imageSize_ = sizeOfImage;
        vtable_ = imageBase_ + CURSOR_VTABLE_RVA;
    }
    if (GetTickCount64() < nextResolveAttempt_)
        return false;
    nextResolveAttempt_ = GetTickCount64() + 2000;
    auto addresses = api->getGameAddresses();
    bool ok = resolvePrimary(addresses.csMenuManImp) || resolveByDialogScan(addresses.csMenuManImp) || resolveByScan();
    if (ok && !loggedResolution_) {
        loggedResolution_ = true;
        // Log which path resolved, once per session.
        log(resolvedPath_ == 1 ? "fullscreen-map cursor resolved (menu+0x2DB0)"
            : resolvedPath_ == 2 ? "fullscreen-map cursor resolved (dialog-owner+0x2DB0)"
                                 : "fullscreen-map cursor resolved (vtable-scan)");
    }
    // One-shot failure diagnostics: a silent resolver is undiagnosable from a
    // user console. Report the first failure reason per session, plus every
    // ~30s while the map stays open unresolved (build offsets may differ).
    if (!ok) {
        ++resolveFailures_;
        if (resolveFailures_ == 1 || resolveFailures_ % 15 == 0) {
            char line[220];
            std::snprintf(line, sizeof(line), "fullscreen-map cursor NOT resolved (attempt %llu): menu=%p vtable@%llx gameVersion=%llx %s",
                          static_cast<unsigned long long>(resolveFailures_), reinterpret_cast<void *>(addresses.csMenuManImp),
                          static_cast<unsigned long long>(vtable_), static_cast<unsigned long long>(api->getGameVersion()),
                          resolvePrimaryFailed_ ? "chain+scan failed" : "chain failed, scan not run");
            log(line);
        }
    }
    return ok;
}

void FullscreenMapView::reset() {
    cursor_ = 0;
    area_ = 0;
    resolvedPath_ = 0;
}

bool FullscreenMapView::readView(FullscreenView &view) {
    view = {};
    // Revalidate the cached chain each read: a closed dialog frees the cursor
    // and a stale pointer must never be dereferenced deeper.
    if (cursor_ && validateCursorLive(cursor_))
        area_ = pointer(cursor_ + 0xF0);
    if (!area_ && !resolve())
        return false;
    int32_t areaNo = -1;
    float panX = 0, panY = 0, zoom = 0;
    bool readOk = read(area_ + 0x6E, areaNo) && read(area_ + 0x378, panX) && read(area_ + 0x37C, panY) && read(area_ + 0x380, zoom);
    // Sanity-bound everything; anything out of range means the layout guess is
    // wrong for this build (or the dialog closed mid-read): hide this frame.
    if (!readOk || areaNo < 0 || areaNo > 255 || !finite(panX) || !finite(panY) || !std::isfinite(zoom) || zoom < 0.001f || zoom > 100.f) {
        // Bounded diagnostics: show what the area actually holds so layout
        // drift is visible from the user console (first 5 failures only).
        if (viewReadFailures_ < 5) {
            ++viewReadFailures_;
            float extra[4] = {};
            uintptr_t probe[4] = {area_ + 0x340, area_ + 0x344, area_ + 0x384, area_ + 0x388};
            bool probeOk = read(probe[0], extra[0]) && read(probe[1], extra[1]) && read(probe[2], extra[2]) && read(probe[3], extra[3]);
            char line[220];
            std::snprintf(line, sizeof(line), "fullscreen-map area read %s: cursor=%llx area=%llx areaNo=%d pan=%.3f,%.3f zoom=%.6f snap=%.1f,%.1f,%.1f,%.1f %s",
                          readOk ? "OUT OF BOUNDS" : "FAILED", static_cast<unsigned long long>(cursor_), static_cast<unsigned long long>(area_),
                          areaNo, panX, panY, zoom, extra[0], extra[1], extra[2], extra[3], probeOk ? "" : "(probe read failed)");
            log(line);
        }
        return reset(), false;
    }
    view.valid = true;
    view.areaNo = areaNo;
    view.panX = panX;
    view.panY = panY;
    view.zoom = zoom;
    // Calibration probe: the +0x378/+0x37C/+0x380 layout may drift between game
    // builds (a build showed constant defaults pan=1,-1 zoom=1, and the whole
    // +0x360 block was a constant identity-like matrix). Diff probe instead:
    // snapshot the area/cursor/owner objects, then every ~2 s log only the
    // dwords that changed between consecutive snapshots. While the user pans
    // and zooms, the live viewport fields reveal themselves wherever they live
    // (fields that tick during idle are noise; pan/zoom are stable when idle).
    uint64_t now = GetTickCount64();
    if (now < nextDiffTick_)
        return true;
    nextDiffTick_ = now + 2000;
    runDiffProbe(area_);
    return true;
}

// Alternates per-slot snapshots; whenever consecutive snapshots of the same
// object differ, logs the changed dword offsets (hex dword + float view).
void FullscreenMapView::runDiffProbe(uintptr_t area) {
    if (!api)
        return;
    // Snapshot targets: the area object (viewport holder), the cursor, the
    // dialog owner, and the minimap's own WorldMapViewModel (owner+ownerView,
    // resolved by signature on this build and known live for player position).
    // Pan/zoom may live in any of them on this build.
    uintptr_t targets[4] = {area, cursor_, 0, 0};
    if (nativeApi && nativeApi->readGameLayout) {
        ERGameLayout layout{};
        if (nativeApi->readGameLayout(&layout) && layout.size >= offsetof(ERGameLayout, menuOwnerOffset) + sizeof(layout.menuOwnerOffset)) {
            uintptr_t menu = api->getGameAddresses().csMenuManImp;
            if (menu) {
                uintptr_t owner = pointer(menu + layout.menuOwnerOffset);
                if (owner) {
                    targets[2] = owner;
                    if (layout.size >= offsetof(ERGameLayout, ownerViewOffset) + sizeof(layout.ownerViewOffset) && layout.ownerViewOffset)
                        targets[3] = pointer(owner + layout.ownerViewOffset);
                }
            }
        }
    }
    constexpr size_t AREA_BYTES = 0x1000, SMALL_BYTES = 0x400;
    const size_t slotBytes[4] = {AREA_BYTES, SMALL_BYTES, SMALL_BYTES, 0x800};
    for (size_t slot = 0; slot < 4; ++slot) {
        DiffSnapshot &snap = diffSnapshot_[slot];
        uintptr_t target = targets[slot];
        if (!target || target < 0x10000) {
            snap.base = 0;
            continue;
        }
        std::vector<uint8_t> next(slotBytes[slot]);
        if (!readBytes(target, next.data(), next.size())) {
            snap.base = 0;
            continue;
        }
        if (snap.base == target && snap.data.size() == next.size()) {
            // Log only the changed dwords, batched into one bounded line.
            char line[1024];
            int written = 0, changes = 0;
            for (size_t off = 0; off + 4 <= next.size(); off += 4) {
                uint32_t prev, cur;
                std::memcpy(&prev, snap.data.data() + off, 4);
                std::memcpy(&cur, next.data() + off, 4);
                if (prev == cur)
                    continue;
                ++changes;
                float prevF, curF;
                std::memcpy(&prevF, &prev, 4);
                std::memcpy(&curF, &cur, 4);
                int n = std::snprintf(line + written, sizeof(line) - static_cast<size_t>(written), "%s+0x%zx:%08x(%g>%g)",
                                      changes > 1 ? " " : "", off, cur, prevF, curF);
                if (n < 0 || static_cast<size_t>(n) >= sizeof(line) - static_cast<size_t>(written))
                    break;
                written += n;
            }
            if (changes) {
                char header[80];
                std::snprintf(header, sizeof(header), "fullscreen-map diff slot=%zu(%s) base=%llx changed=%d: %s", slot,
                              slot == 0 ? "area" : slot == 1 ? "cursor" : slot == 2 ? "owner" : "view", static_cast<unsigned long long>(target),
                              changes, line);
                log(header);
            }
        }
        snap.base = target;
        snap.data = std::move(next);
    }
}

} // namespace er::minimap
