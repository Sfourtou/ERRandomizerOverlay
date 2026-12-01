#pragma once

#include <atomic>
#include <cstdint>
#include <cstddef>
#include <mutex>
#include <string>
#include <vector>

namespace er::minimap {

// Forward-declared in this header's namespace; the AOB-hook primary path
// publishes the live CS::WorldMapArea pointer per frame from the game's own
// hover/update call (r8 = dialogBase + 0x27D8, per ERR-MapForGoblins-DLL).
struct FullscreenHookState {
    std::atomic<uintptr_t> liveArea{0};      // Area pointer published by the detour.
    std::atomic<uint64_t> lastHookMs{0};     // Detour heartbeat (map-open gate).
    std::atomic<bool> installed{false};      // Hook create/enable succeeded.
    std::atomic<bool> patternFailed{false};  // AOB not found in this build.
};
FullscreenHookState *fullscreenHook();

// Fullscreen world-map viewport state, resolved from the game's live
// CS::WorldMapArea. Object layout per ERR-MapForGoblins-DLL (MIT), by
// VirusAlex (live-confirmed): pan/zoom/visible-rect live on the area hanging
// off the WorldMapDialog at dialog+0x27D8; the dialog (and its area) is
// recreated on every map open. The menu-chain instance with the same canvas
// rect is a template whose viewport never moves.
struct FullscreenView {
    bool valid = false;
    int32_t areaNo = -1; // Open map page: world*10+sublayer — 0 overworld, 1 underground, 10 DLC, 11 DLC underground.
    float panX = 0;      // Screen-local pan, 1920x1080 Scaleform canvas px.
    float panY = 0;
    float zoom = 0;      // Canvas px per marker-space unit (marker space is 0..10496).
    float realWidth = 0; // Actual backbuffer size, set by the renderer.
    float realHeight = 0;
};

// Resolves the live WorldMapArea per session and re-reads the viewport values
// on demand. Resolution is build-independent: TypeDescriptors are located by
// their RTTI type names inside the game image, live instances are found via
// the menu root stack (WorldMapDialog) or a bounded heap scan, and every
// candidate is live-validated (real visible sub-rect, open page). Every
// dereference is guarded (ReadProcessMemory) and every value sanity-bounded;
// an invalid read or a stale pointer makes readView() return an invalid view
// for that frame, never crash.
class FullscreenMapView {
public:
    // Re-reads the viewport state; resolves lazily when the session chain was
    // never resolved or went stale. Returns a bounded, validated view or an
    // invalid one.
    bool readView(FullscreenView &view);
    // Resolve/scan/hook-install work runs here — the plugin update thread
    // (~60 Hz) — never on the render thread: a multi-second memory scan must
    // not freeze the game's frame. readView() on the render thread only
    // consumes the result.
    void update();

private:
    // Primary resolution: hook the game's per-frame map hover call (unique
    // 57-byte prologue AOB, MapForGoblins' anchor); its r8 is the live
    // WorldMapArea (dialogBase+0x27D8) every frame while the map is open.
    bool installHook();
    struct DiffSnapshot {
        uintptr_t base = 0; // Object address; 0 = slot unused.
        std::vector<uint8_t> data;
    };
    void reset();
    bool parseImage();
    // Locates the WorldMapArea/WorldMapDialog TypeDescriptors by their RTTI
    // names in the game image; records their RVAs for instance validation.
    bool buildVtableAnchor();
    bool resolve();
    // Primary: CSMenuMan's root dialog stack, matching the display-state
    // reader; a root whose RTTI is WorldMapDialog yields its live area.
    bool resolveRoots(uintptr_t menu);
    // Fallback: bounded private-memory heap scan for live instances.
    bool resolveScan();
    // True when the object's primary vtable names one of the given types
    // (vtable -> CompleteObjectLocator -> TypeDescriptor RVA).
    bool isA(uintptr_t object, const std::vector<uint32_t> &tdRvas) const;
    // Static canvas-rect fingerprint at +0x350 (shared with the template).
    bool validateArea(uintptr_t area) const;
    bool readAreaState(uintptr_t area, int32_t &page, float &panX, float &panY, float &zoom, float visible[4]) const;
    // Live viewport signature: real visible sub-rect of the canvas, sane
    // pan/zoom, optionally an open page. The template never passes this.
    bool looksLive(uintptr_t area, bool requireOpenPage) const;
    bool select();
    // Diagnostic: bounded diff dump of the live area and dialog root right
    // after resolution, to catch per-build layout drift early.
    void runDiffProbe(uintptr_t area, uintptr_t dialog);

    // Result published to the render thread by update(); guarded read.
    std::mutex publishMutex_;
    int32_t publishedPage_ = -1;
    float publishedPan_[2] = {};
    float publishedZoom_ = 0;
    bool publishedValid_ = false;

    uintptr_t area_ = 0;
    uintptr_t dialog_ = 0;
    std::vector<uintptr_t> candidates_;
    uintptr_t rejectedArea_ = 0;   // Template-default instance to deprioritize.
    std::vector<uint32_t> areaTdRvas_, dialogTdRvas_;
    std::vector<std::string> anchorNames_; // Diagnostics: matched RTTI names.
    bool anchorFailed_ = false;
    bool resolvedByRoots_ = false;
    bool loggedResolution_ = false;
    uintptr_t scanCursor_ = 0;     // Persistent private-memory scan cursor.
    uintptr_t imageBase_ = 0;
    uintptr_t imageSize_ = 0;
    uint64_t resolutionTick_ = 0;  // Probe window start (first success).
    int viewReadFailures_ = 0;     // Diagnostic: log the first rejected reads.
    uint64_t resolveFailures_ = 0; // Diagnostic: bounded-rate failure logging.
    DiffSnapshot diffSnapshot_[2];
    uint64_t nextDiffTick_ = 0;
    uint64_t nextResolveAttempt_ = 0;
};

extern FullscreenMapView gFullscreenMap;
} // namespace er::minimap
