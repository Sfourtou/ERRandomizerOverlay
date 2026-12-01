#pragma once

#include <cstdint>
#include <cstddef>
#include <vector>

namespace er::minimap {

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
// on demand. Resolution is build-independent: the vtable anchor is derived
// from the object's own RTTI type name inside the game image, then committed
// private memory is scanned for instances. Every dereference is guarded
// (ReadProcessMemory) and every value sanity-bounded; an invalid read or a
// stale pointer makes readView() return an invalid view for that frame, never
// crash.
class FullscreenMapView {
public:
    // Re-reads the cursor chain and viewport state; resolves lazily when the
    // session chain was never resolved or went stale. Returns a bounded,
    // validated view or an invalid one.
    bool readView(FullscreenView &view);

private:
    struct DiffSnapshot {
        uintptr_t base = 0; // Object address; 0 = slot unused.
        std::vector<uint8_t> data;
    };
    void reset();
    bool resolve();
    bool parseImage();
    // Fast path: the menu-chain cursor's area member, live-validated. On
    // builds where it holds the live dialog area this avoids the scan; the
    // template instance fails selection and the scan takes over.
    bool resolveChains(uintptr_t menu);
    // RTTI-anchored scan: derive the WorldMapArea vtable from the game image's
    // own type info, then scan committed private memory for instances.
    bool resolveScan();
    bool buildVtableAnchor();
    bool validateArea(uintptr_t area) const; // Static canvas-rect fingerprint at +0x350.
    bool readAreaState(uintptr_t area, int32_t &page, float &panX, float &panY, float &zoom, float visible[4]) const;
    void pickCandidate();
    void runDiffProbe(uintptr_t area);

    uintptr_t area_ = 0;
    std::vector<uintptr_t> candidates_;
    uintptr_t rejectedArea_ = 0; // Template-default instance to deprioritize.
    std::vector<uintptr_t> vftables_;
    uintptr_t scanCursor_ = 0;   // Persistent private-memory scan cursor.
    uintptr_t imageBase_ = 0;
    uintptr_t imageSize_ = 0;
    bool anchorFailed_ = false;
    bool loggedChain_ = false;
    bool loggedScan_ = false;
    bool loggedRotation_ = false;
    int defaultReads_ = 0;         // Consecutive template-default viewport reads.
    uint64_t resolveFailures_ = 0; // Diagnostic: bounded-rate failure logging.
    int viewReadFailures_ = 0;     // Diagnostic: log the first rejected area reads.
    DiffSnapshot diffSnapshot_[3];
    uint64_t nextDiffTick_ = 0;
    uint64_t nextResolveAttempt_ = 0;
};

extern FullscreenMapView gFullscreenMap;
} // namespace er::minimap
