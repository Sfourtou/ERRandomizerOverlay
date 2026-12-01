#pragma once

#include <cstdint>
#include <cstddef>
#include <vector>

namespace er::minimap {

// Fullscreen world-map viewport state, resolved from the game's
// WorldMapCursorControl / WorldMapArea objects. Projection and object layout
// adapted from ERR-MapForGoblins-DLL (MIT), by VirusAlex.
struct FullscreenView {
    bool valid = false;
    int32_t areaNo = -1; // Open map page: 0 overworld, 1 base underground, 10 DLC.
    float panX = 0;      // View offset, 1920x1080 Scaleform canvas px.
    float panY = 0;
    float zoom = 0;      // Canvas px per marker-space unit (marker space is 0..10496).
    float realWidth = 0; // Actual backbuffer size, set by the renderer.
    float realHeight = 0;
};

// Resolves the fullscreen map cursor once per game session and re-reads the
// live viewport values on demand. Every dereference is guarded
// (ReadProcessMemory) and every value sanity-bounded; an invalid read or a
// stale pointer makes readView() return false for that frame, never crash.
class FullscreenMapView {
public:
    // Re-reads the cursor chain and viewport state; resolves lazily when the
    // session chain was never resolved or went stale. Returns a bounded,
    // validated view or an invalid one.
    bool readView(FullscreenView &view);

private:
    void reset();
    bool resolve();
    // Validates that an object is a WorldMapCursorControl: its WorldMapArea
    // carries the static full-map rect [0, 0, 10496, 10496] at +0x350.
    bool validateCursor(uintptr_t cursor);
    // Full fingerprint for scan hits: rect plus live-open checks (page areaNo
    // in {0, 1, 10}, bounded pan/zoom). A bare rect match accepted an unrelated
    // self-referential object and broke every later read.
    bool validateCursorLive(uintptr_t cursor);
    bool resolvePrimary(uintptr_t menu);
    bool resolveByDialogScan(uintptr_t menu);
    bool resolveByScan();

    uintptr_t cursor_ = 0;
    uintptr_t area_ = 0;
    uintptr_t vtable_ = 0;      // Absolute cursor vtable address (image base + RVA).
    uintptr_t imageBase_ = 0;
    uintptr_t imageSize_ = 0;
    int resolvedPath_ = 0;      // 1 menu+0x2DB0, 2 dialog+0x2DB0, 3 vtable scan; 0 = none.
    bool loggedResolution_ = false;
    bool loggedFailure_ = false;
    bool resolvePrimaryFailed_ = false; // Diagnostic: primary chain had no valid candidate.
    uint64_t resolveFailures_ = 0;      // Diagnostic: bounded-rate failure logging.
    int viewReadFailures_ = 0;          // Diagnostic: log the first out-of-bounds area reads.
    // Diagnostic: diff probe — two snapshots of the cursor/area/owner objects;
    // periodic dumps log only the dwords that changed between snapshots, which
    // reveals the live pan/zoom offsets regardless of build-specific layout.
    struct DiffSnapshot {
        uintptr_t base = 0; // Object address; 0 = slot unused.
        size_t bytes = 0;
        std::vector<uint8_t> data;
    };
    DiffSnapshot diffSnapshot_[4];
    uint64_t nextDiffTick_ = 0;
    void runDiffProbe(uintptr_t area);
    uint64_t nextResolveAttempt_ = 0;
};

extern FullscreenMapView gFullscreenMap;
} // namespace er::minimap
