#pragma once

#include <cstdint>
#include <cstddef>
#include <vector>

namespace er::minimap {

// Injects chest markers into the game's loaded WorldMapPointParam table so
// the engine itself renders them on the native fullscreen map (pan/zoom,
// page filtering and zoom-gating are the engine's own work — no viewport
// memory reads). Mechanism proven by ERR-MapForGoblins-DLL (MIT, by
// VirusAlex): expand the param file (vanilla rows + injected rows, sorted,
// both locator arrays rebuilt), then atomically repoint the param rescap at
// the expanded blob. The engine rebuilds its map pins on every map open, so
// no engine call is required; one swap per session, never rebuilt.
//
// Opened chests hide through the row's live event flag (the engine evaluates
// textDisableFlagId1 per frame); nothing is rewritten after the swap.
class ChestInjector {
public:
    // Builds and validates the expanded blob, then swaps it in. One-shot:
    // returns true once injected, false while the regulation is not ready,
    // and sets failed_ permanently on any validation mismatch (never
    // guesses into a neighboring rescap field on an unknown build).
    bool update();
    [[nodiscard]] bool injected() const { return injected_; }
    [[nodiscard]] bool failed() const { return failed_; }

private:
    bool buildBlob(uintptr_t paramFile, size_t paramFileBytes);
    void swapIn(uintptr_t rescap, size_t totalRows);

    bool injected_ = false;
    bool failed_ = false;
    uint8_t *blob_ = nullptr;      // _aligned_malloc'd wrapper base (freed with _aligned_free).
    size_t blobBytes_ = 0;
    size_t totalRows_ = 0;         // Vanilla + injected rows in the blob.
    std::vector<uint8_t> chestRows_; // 256-byte rows, dataset order.
};

extern ChestInjector gChestInjector;
} // namespace er::minimap
