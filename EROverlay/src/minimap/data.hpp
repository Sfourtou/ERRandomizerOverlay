#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "nativeapi.h"

namespace er::minimap {
enum class DecorationSource : uint8_t { Grace, Landmark, Other, Chest };
// Runtime icon ids for the embedded chest markers. Chosen clear of the game's
// 1..~348 icon frames and Map for Goblins' imported ids.
constexpr uint32_t CHEST_ICON_CLOSED = 910001;
constexpr uint32_t CHEST_ICON_OPENED = 910002;
struct Camera {
    float yawCos = 1;
    int32_t dummy0 = 0;
    float yawSin = 0;
    int32_t dummy1 = 0;
};
struct DecorationInfo {
    uint64_t id = 0;
    uint32_t iconId = 0;
    uint32_t maps = 0;
    float x = 0, y = 0;
    float rotationRad = 0;
    DecorationSource source = DecorationSource::Landmark;
    bool areaIcon = false;
    bool cleared = false;
    bool runtimeIcon = false;
};
struct PlayerMarkerInfo {
    int32_t id = -1;
    float x = 0, y = 0;
    uint8_t number = 0;
    uint8_t map = 0;
};
struct MemoMarkerInfo {
    int32_t id = -1;
    float x = 0, y = 0;
    uint8_t icon = 0;
    uint8_t map = 0;
};
template<typename T, size_t Capacity>
class MapMarkers {
public:
    [[nodiscard]] size_t size() const { return count_; }
    [[nodiscard]] bool empty() const { return !count_; }
    [[nodiscard]] const T *begin() const { return values_.data(); }
    [[nodiscard]] const T *end() const { return values_.data() + count_; }
    [[nodiscard]] const T &operator[](size_t index) const { return values_[index]; }
    void clear() { count_ = 0; }
    void push_back(const T &marker) {
        if (count_ < values_.size())
            values_[count_++] = marker;
    }

private:
    static_assert(Capacity <= UINT8_MAX);
    std::array<T, Capacity> values_{};
    uint8_t count_ = 0;
};
using PlayerMarkers = MapMarkers<PlayerMarkerInfo, 5>;
using MemoMarkers = MapMarkers<MemoMarkerInfo, 100>;
struct MapSnapshot {
    ERMapState state{};
    Camera camera;
    bool valid = false;
    bool roundtable = false;
    uint32_t homeIcon = 48;
    std::span<const DecorationInfo> decorations;
    PlayerMarkers playerMarkers;
    MemoMarkers memoMarkers;

private:
    friend class Data;
    // Snapshot copies share immutable decoration storage; no per-frame vector
    // allocation/copy is needed on either the update or render thread.
    std::shared_ptr<const std::vector<DecorationInfo>> decorationStorage_;
};

// A legacy-map conversion found in a native tree, keyed by tree head and raw map.
struct MapConversion {
    bool found = false;
    uint32_t target = 0;
    float offset[3]{};
};
using MapConversionCache = std::map<std::pair<uintptr_t, uint32_t>, MapConversion>;

class Data {
public:
    struct ChestEntry {
        uint32_t lotId = 0;
        uint32_t flagId = 0;
        uint32_t rawMapId = 0;
        float x = 0, z = 0;
    };
    void setShowOthers(bool show) { showOthers_.store(show, std::memory_order_relaxed); }
    void setShowChests(bool show) { showChests_.store(show, std::memory_order_relaxed); }
    void update();
    [[nodiscard]] MapSnapshot snapshot() const;
    // Update-thread accessors for the chest injector (one-time consumer).
    [[nodiscard]] const std::vector<ChestEntry> &chests() const { return chests_; }
    [[nodiscard]] uint32_t lotFlag(uint32_t lotId) const {
        auto it = lotFlags_.find(lotId);
        return it == lotFlags_.end() ? 0 : it->second;
    }
    // Test-only seam: seed the dataset directly (offline verify harness).
    void testSetChests(std::vector<ChestEntry> chests, std::unordered_map<uint32_t, uint32_t> lotFlags) {
        chests_ = std::move(chests);
        lotFlags_ = std::move(lotFlags);
    }

private:
    mutable std::mutex mutex_;
    MapSnapshot snapshot_;
    uint64_t markerRefresh_ = 0;
    std::atomic_bool showOthers_{false};
    bool collectedOthers_ = false;
    std::atomic_bool showChests_{false};
    // Update-thread only: chest dataset loading and lot-flag table resolution
    // are one-time work guarded by these.
    bool collectedChests_ = false;
    bool chestsFailed_ = false;
    int chestIconRetries_ = 0;
    std::vector<ChestEntry> chests_;
    std::unordered_map<uint32_t, uint32_t> lotFlags_; // Resolved lot id -> live grant flag.
    const void *lotTables_[2] = {nullptr, nullptr}; // ItemLotParam_map/_enemy, resolved lazily.
    // Cheap fold of per-chest open bits; changing it invalidates the cached
    // marker snapshot even though generation/rawMapId/viewModel are unchanged.
    uint64_t chestStateHash_ = 0;
    [[nodiscard]] bool loadChests();
    void refreshChestLotFlags();
    [[nodiscard]] uint64_t chestStateHash() const;
    // Update-thread only: conversion trees are static within a game context.
    MapConversionCache conversions_;
    uint64_t conversionGeneration_ = 0;
    std::array<uint64_t, 9> diagnosticCounts_{}; // Update-thread only; log changed marker/resource counts.
};
extern Data gData;
[[nodiscard]] bool hiddenByGame();
[[nodiscard]] bool loadingHidden();
} // namespace er::minimap
