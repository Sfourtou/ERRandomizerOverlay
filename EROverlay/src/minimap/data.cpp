#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <numbers>
#include <unordered_map>
#include <unordered_set>

#include <nlohmann/json.hpp>

#include "data.hpp"
#include "defs/BonfireWarpParam.h"
#include "defs/WorldMapPointParam.h"
#include "goblins.hpp"
#include "layout.hpp"
#include "params/param.hpp"
#include "resources.hpp"
#include "util/paramreader.hpp"

extern EROverlayAPI *api;
namespace er::minimap {
Data gData;
static_assert(sizeof(WorldMapPointParam) == 256 && sizeof(BonfireWarpParam) == 236);
namespace {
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
// CSMenuMarkersSaveData reserves ten records (RVA 0x81A550), while the
// ordinary placement path limits active numbered beacons to five (0x887440).
constexpr size_t PLAYER_MARKER_LIMIT = 5;
constexpr size_t PLAYER_MARKER_CAPACITY = 10;
struct SavedPlayerMarker {
    int32_t id;
    float x, y;
    uint8_t map, icon;
    uint16_t padding;
};
static_assert(sizeof(SavedPlayerMarker) == 16 && offsetof(SavedPlayerMarker, map) == 12 && offsetof(SavedPlayerMarker, icon) == 13);
// Returns the copied list capacity, or 0 when the list is unreadable or changes.
template<size_t Capacity>
[[nodiscard]] size_t readSavedMarkers(uintptr_t view, size_t saveOffset, std::array<SavedPlayerMarker, Capacity> &records) {
    if (!view)
        return 0;
    struct Header {
        uintptr_t slots;
        uint64_t capacity;
    } first{}, after{};
    auto save = pointer(view + saveOffset); // WorldMapMarkerDataList +0x38.
    uint64_t count = 0, afterCount = 0;
    std::array<SavedPlayerMarker, Capacity> afterRecords{};
    if (!save || !read(save + 8, first) || !first.slots || !first.capacity || first.capacity > records.size() || !read(save + 0x40, count) || count > first.capacity)
        return 0;
    size_t bytes = static_cast<size_t>(first.capacity) * sizeof(SavedPlayerMarker);
    // Copy values, never retain game-owned slots. A concurrent insertion,
    // deletion or load discards this sample and is retried on the next update.
    if (!readBytes(first.slots, records.data(), bytes) || !readBytes(first.slots, afterRecords.data(), bytes) || !read(save + 8, after) || !read(save + 0x40, afterCount) ||
        pointer(view + saveOffset) != save || first.slots != after.slots || first.capacity != after.capacity || count != afterCount ||
        std::memcmp(records.data(), afterRecords.data(), bytes) ||
        static_cast<uint64_t>(std::count_if(records.begin(), records.begin() + first.capacity, [](const auto &record) { return record.id >= 0; })) != count)
        return 0;
    return static_cast<size_t>(first.capacity);
}
// A live record at finite map coordinates on the surface, underground or DLC map.
bool placed(const SavedPlayerMarker &record) {
    return record.id >= 0 && std::isfinite(record.x) && std::isfinite(record.y) && (record.map == 0 || record.map == 1 || record.map == 10);
}
void readPlayerMarkers(uintptr_t view, PlayerMarkers &markers) {
    markers.clear();
    std::array<SavedPlayerMarker, PLAYER_MARKER_CAPACITY> records{};
    size_t capacity = readSavedMarkers(view, 0x338, records);
    for (size_t slot = 0; slot < std::min(capacity, PLAYER_MARKER_LIMIT); ++slot) {
        const auto &record = records[slot];
        // 0x879330 formats Text_0 with slot+1, independent of the save ID
        // and of the active list's ordering. These are already map coordinates.
        if (placed(record) && record.icon == 1)
            markers.push_back({record.id, record.x, record.y, static_cast<uint8_t>(slot + 1), record.map});
    }
}
void readMemoMarkers(uintptr_t view, MemoMarkers &markers) {
    markers.clear();
    std::array<SavedPlayerMarker, 100> records{};
    // MemoList binds view+0x340; the same saved-record layout is used for
    // up to 100 stamps. Icon_0 selects the stored one-based frame directly.
    size_t capacity = readSavedMarkers(view, 0x378, records);
    for (size_t slot = 0; slot < capacity; ++slot) {
        const auto &record = records[slot];
        if (placed(record) && record.icon >= 1 && record.icon <= 10)
            markers.push_back({record.id, record.x, record.y, record.icon, record.map});
    }
}
bool flag(uint32_t id) { return nativeApi && nativeApi->readEventFlag(id); }
// WorldMapPinData::SetTo (RVA 0x87BE10) shows Cleared only for an active,
// nonzero completion event. Native constructors normalize -1 to zero.
bool cleared(uint32_t id) { return id && id != UINT32_MAX && flag(id); }
bool enabled(uint32_t id) { return !id || id == UINT32_MAX || flag(id); }
template<typename T>
uint32_t value(const T &row, size_t offset) {
    uint32_t v;
    std::memcpy(&v, reinterpret_cast<const uint8_t *>(&row) + offset, 4);
    return v;
}
template<typename T>
bool textActive(const T &row, size_t index, size_t secondEnable, size_t secondDisable) {
    if (static_cast<int32_t>(value(row, 48 + index * 12)) < 0)
        return false;
    auto enable1 = value(row, 52 + index * 12), enable2 = value(row, secondEnable + index * 4);
    if (!enabled(enable1) || !enabled(enable2))
        return false;
    unsigned activeDisable = 0;
    for (auto id: {value(row, 56 + index * 12), value(row, secondDisable + index * 4)}) {
        if (!id || id == UINT32_MAX)
            continue;
        if (!flag(id))
            return true;
        ++activeDisable;
    }
    return !activeDisable;
}
template<typename T>
bool alternate(const T &row, size_t secondEnable, size_t secondDisable) {
    for (size_t i = 0; i < 8; ++i) {
        const auto type = reinterpret_cast<const uint8_t *>(&row)[144 + i];
        if (type == 1 && textActive(row, i, secondEnable, secondDisable))
            return true;
    }
    return false;
}
bool hasText(const WorldMapPointParam &row) {
    for (size_t i = 0; i < 8; ++i)
        if (textActive(row, i, 192, 224))
            return true;
    return false;
}
template<typename T, typename F>
size_t rows(uint32_t group, size_t minimum, F function) {
    auto table = nativeApi->findParamTable(group);
    util::ParamRows reader;
    if (!table)
        return 0;
    if (!reader.open(table)) {
        if (nativeApi->log) {
            char line[120];
            std::snprintf(line, sizeof(line), "minimap-param group=%u invalid-directory\n", group);
            nativeApi->log(line);
        }
        return 0;
    }
    for (const auto &entry: reader.rows()) {
        T row{};
        if (!reader.read(entry, row, minimum)) {
            if (nativeApi->log) {
                char line[150];
                std::snprintf(line, sizeof(line), "minimap-param group=%u row=%u bytes=%zu minimum=%zu unreadable-or-short-row\n", group, entry.id, entry.size, minimum);
                nativeApi->log(line);
            }
            continue;
        }
        function(entry.id, row, entry.size);
    }
    return reader.rows().size();
}
// Read the game's already-built legacy-conversion trees. No Scaleform calls
// or allocations are required on the overlay update thread. Converter headers
// are read once per refresh instead of once per marker; tree lookups are kept
// across refreshes, keyed by the tree head that a rebuilt tree would replace.
class MapConverter {
public:
    MapConverter(uintptr_t view, uint32_t mapMask, MapConversionCache &cache) : cache_(cache) {
        uint64_t count = 0;
        if (!read(view + 0x280, count) || !count || count > 8)
            return;
        for (uint64_t i = 0; i < count; ++i) {
            uintptr_t address = view + 0xF8 + i * 48;
            Converter converter{};
            if (!read(address + 8, converter.origin) || (converter.origin[3] != 60 && (converter.origin[3] != 61 || !(mapMask & 4))) || !read(address + 12, converter.settings))
                continue;
            auto conversion = pointer(address + 40);
            converter.head = conversion ? pointer(conversion + 16) : 0;
            converters_.push_back(converter);
        }
    }
    bool convert(uint32_t raw, float x, float z, float &mapX, float &mapY) {
        for (const auto &converter: converters_) {
            uint32_t target = raw;
            float px = x, pz = z;
            if ((raw >> 24) != 60 && (raw >> 24) != 61) {
                const auto *conversion = lookup(converter.head, raw);
                if (!conversion)
                    continue;
                target = conversion->target;
                px += conversion->offset[0];
                pz += conversion->offset[2];
            }
            const auto &origin = converter.origin;
            if ((target >> 24) != origin[3])
                continue;
            const auto &settings = converter.settings;
            mapX = (px + (int((target >> 16) & 255) - int(origin[2])) * 256.f - settings[0]) * settings[5] + settings[3];
            mapY = -(pz + (int((target >> 8) & 255) - int(origin[1])) * 256.f - settings[2]) * settings[5] + settings[4];
            return std::isfinite(mapX) && std::isfinite(mapY);
        }
        return false;
    }

private:
    struct Converter {
        uint8_t origin[4];
        float settings[6];
        uintptr_t head;
    };
    const MapConversion *lookup(uintptr_t head, uint32_t raw) {
        if (!head)
            return nullptr;
        auto found = cache_.find({head, raw});
        if (found == cache_.end()) {
            MapConversion conversion;
            // An unreadable tree is not cached; the next refresh retries it.
            if (!find(head, raw, conversion))
                return nullptr;
            found = cache_.emplace(std::pair{head, raw}, conversion).first;
        }
        return found->second.found ? &found->second : nullptr;
    }
    // Native map lower_bound: +0 left, +16 right, +25 nil, +28 key, +32 target, +36 offset.
    static bool find(uintptr_t head, uint32_t raw, MapConversion &conversion) {
        uintptr_t node = pointer(head + 8), candidate = head;
        for (unsigned depth = 0;; ++depth) {
            uint8_t nil = 1;
            uint32_t key = 0;
            if (!node || depth >= 64 || !read(node + 25, nil))
                return false;
            if (nil)
                break;
            if (!read(node + 28, key))
                return false;
            if (key >= raw) {
                candidate = node;
                node = pointer(node);
            } else
                node = pointer(node + 16);
        }
        uint32_t key = 0;
        if (candidate == head)
            return true;
        if (!read(candidate + 28, key))
            return false;
        if (key != raw)
            return true;
        conversion.found = read(candidate + 32, conversion.target) && read(candidate + 36, conversion.offset);
        return conversion.found;
    }
    MapConversionCache &cache_;
    std::vector<Converter> converters_;
};
uint32_t rawMap(uint8_t area, uint8_t x, uint8_t z) { return (uint32_t(area) << 24) | (uint32_t(x) << 16) | (uint32_t(z) << 8); }
} // namespace

// Chest dataset loading: chest_coords.json supplies positions, chests.json the
// per-lot dataset flag. Both live in the Boss plugin's data folder, shared by
// every plugin through the module path. Load once, lazily, on the update
// thread; missing files silently disable chest markers for the session.
bool Data::loadChests() {
    if (collectedChests_)
        return !chests_.empty();
    collectedChests_ = true;
    std::wstring lang = api->configGetString("common.language", L"");
    if (lang.empty())
        lang = api->getGameLanguage();
    std::wstring dir = std::wstring(api->getModulePath()) + L"\\data\\";
    auto read = [&](const wchar_t *name) -> nlohmann::json {
        std::ifstream ifs((dir + lang + L"\\" + name).c_str());
        if (!ifs) {
            // English fallback, matching the boss plugin's data loader.
            lang = L"engUS";
            ifs.open((dir + lang + L"\\" + name).c_str());
            if (!ifs)
                return {};
        }
        return nlohmann::json::parse(ifs, nullptr, false);
    };
    nlohmann::json coords = read(L"chest_coords.json"), dataset = read(L"chests.json");
    if (!coords.is_object() || !coords.contains("chests") || !coords["chests"].is_array() || !dataset.is_array()) {
        // Mirrored on stderr (see the success log below): nativeApi->log is
        // null without a diagnostics log_file, hiding this from the console.
        std::fprintf(stderr, "[Minimap] chest data missing or invalid in data/%ls (chest_coords.json + chests.json required)\n", lang.c_str());
        return false;
    }
    // The dataset tree nests chests at any depth; walk it and index lot ids.
    std::unordered_map<uint64_t, uint32_t> flags;
    std::function<void(const nlohmann::json &)> walk = [&](const nlohmann::json &node) {
        if (node.is_array()) {
            for (const auto &child: node)
                walk(child);
        } else if (node.is_object()) {
            auto lot = node.find("lot_id"), flag = node.find("flag_id");
            if (lot != node.end() && flag != node.end() && lot->is_number_unsigned() && flag->is_number_unsigned())
                flags.emplace(lot->get<uint64_t>(), static_cast<uint32_t>(flag->get<uint64_t>()));
            for (const auto &child: node.items())
                walk(child.value());
        }
    };
    walk(dataset);
    chests_.reserve(coords["chests"].size());
    for (const auto &chest: coords["chests"]) {
        auto lot = chest.find("lot_id"), raw = chest.find("raw_map_id");
        auto x = chest.find("x"), z = chest.find("z");
        if (lot == chest.end() || !lot->is_number_unsigned() || lot->get<uint64_t>() > 0xFFFFFFFFu)
            continue;
        auto flag = flags.find(lot->get<uint64_t>());
        if (flag == flags.end())
            continue; // No dataset entry: the chest cannot be tracked reliably.
        ChestEntry entry;
        entry.lotId = static_cast<uint32_t>(lot->get<uint64_t>());
        entry.flagId = flag->second;
        entry.rawMapId = raw != chest.end() && raw->is_number_unsigned() && raw->get<uint64_t>() <= 0xFFFFFFFFu ? static_cast<uint32_t>(raw->get<uint64_t>()) : 0;
        entry.x = x != chest.end() && x->is_number() ? x->get<float>() : 0;
        entry.z = z != chest.end() && z->is_number() ? z->get<float>() : 0;
        if (entry.rawMapId)
            chests_.push_back(entry);
    }
    if (nativeApi && nativeApi->log) {
        char line[120];
        std::snprintf(line, sizeof(line), "minimap-chests loaded=%zu\n", chests_.size());
        nativeApi->log(line);
    }
    // Mirror to stderr: nativeApi->log is only wired when the diagnostics
    // log_file is set, and a silent no-data session is undiagnosable otherwise.
    std::fprintf(stderr, "[Minimap] chests loaded=%zu (lang=%ls, data dir found)\n", chests_.size(), lang.c_str());
    return !chests_.empty();
}

// Mirror the boss plugin's ItemLotParam walk in miniature: the randomizer
// rewrites each chest's vanilla lot row IN PLACE, so its own row's live
// getItemFlagId (offset 0x80) is the open signal that follows randomization.
// Tables are resolved once; rows are cached per lot id and re-read only when
// the flag id changes. Guarded everywhere: missing tables degrade the chest
// markers to dataset event flags only (vanilla permanent-flag chests 60xxx
// then stay unopened until a live lot flag can be read).
void Data::refreshChestLotFlags() {
    if (!lotFlags_.empty())
        return;
    if (!lotTables_[0]) {
        // api->paramFindTable returns a live regulation table or null; ER has no
        // generic ItemLotParam, chests live in _map and aux rows in _enemy.
        for (size_t i = 0; i < 2; ++i)
            lotTables_[i] = api->paramFindTable(i == 0 ? L"ItemLotParam_map" : L"ItemLotParam_enemy");
        if (!lotTables_[0] && !lotTables_[1])
            return; // Regulation not loaded yet; retried on the next refresh.
    }
    // Walk each table once, keeping only rows for tracked lots (map wins on
    // id collisions, matching the boss plugin's resolution order).
    std::unordered_set<uint32_t> wanted;
    for (const auto &chest: chests_)
        wanted.insert(chest.lotId);
    for (const auto *tablePtr: lotTables_) {
        if (!tablePtr)
            continue;
        const auto *table = static_cast<const er::params::ParamTable *>(tablePtr);
        for (uint16_t i = 0; i < table->count; ++i) {
            const auto &entry = table->entries[i];
            if (!wanted.contains(entry.paramId))
                continue;
            const auto *row = reinterpret_cast<const uint8_t *>(reinterpret_cast<uintptr_t>(table) + entry.offset);
            uint32_t flag;
            std::memcpy(&flag, row + 0x80, 4);
            lotFlags_[entry.paramId] = flag; // operator[] keeps the earlier (_map) value.
        }
    }
}

uint64_t Data::chestStateHash() const {
    // Order-independent fold of the open bits; a changed count/hash invalidates
    // the cached marker snapshot so newly opened chests redraw promptly.
    uint64_t hash = 0;
    for (const auto &chest: chests_)
        hash += (bool(flag(chest.flagId)) || lotFlags_.contains(chest.lotId)) ? chest.lotId : 0;
    return hash;
}

// True while the game shows no meaningful game UI: loading screens, logos or
// (without the display-state extension) any open screen. Callers that must
// keep working while the fullscreen map is open use loadingHidden() instead.
bool loadingHidden() {
    if (nativeApi && nativeApi->size >= offsetof(EROverlayNativeAPI, readDisplayState) + sizeof(nativeApi->readDisplayState) && nativeApi->readDisplayState) {
        ERDisplayState state{true, false};
        return !nativeApi->readDisplayState(&state) || state.loadingOrLogo;
    }
    // Older cores expose only the loading state. Do not reintroduce the old
    // blanket "any menu open" condition in this compatibility fallback.
    return api->screenState() != 0;
}

// Hidden for the corner minimap widget: also true while the fullscreen map is
// open. Data::update() uses loadingHidden() so markers stay fresh there.
bool hiddenByGame() {
    if (nativeApi && nativeApi->size >= offsetof(EROverlayNativeAPI, readDisplayState) + sizeof(nativeApi->readDisplayState) && nativeApi->readDisplayState) {
        ERDisplayState state{true, false};
        return !nativeApi->readDisplayState(&state) || state.loadingOrLogo || state.fullScreenMap;
    }
    return api->screenState() != 0;
}

void Data::update() {
    MapSnapshot next;
    const bool showOthers = showOthers_.load(std::memory_order_relaxed);
    const bool showChests = showChests_.load(std::memory_order_relaxed);
    // Keep updating during the fullscreen map: readMapState reads the same
    // view there, so the snapshot (and chest markers for the fullscreen map)
    // stays fresh while the corner widget itself is hidden.
    if (loadingHidden() || !nativeApi || !nativeApi->readMapState(&next.state)) {
        std::lock_guard lock(mutex_);
        snapshot_ = std::move(next);
        return;
    }
    auto addresses = api->getGameAddresses();
    next.valid = true;
    auto camera = pointer(addresses.fieldArea);
    camera = camera ? pointer(camera + 0x20) : 0;
    camera = camera ? pointer(camera + 0x18) : 0;
    if (camera)
        read(camera + 0x10, next.camera);
    if (!std::isfinite(next.camera.yawCos) || !std::isfinite(next.camera.yawSin))
        next.camera = {};
    auto publish = [&] {
        readPlayerMarkers(next.state.viewModel, next.playerMarkers);
        if (showOthers)
            readMemoMarkers(next.state.viewModel, next.memoMarkers);
        ERMapState after{};
        if (!nativeApi->readMapState(&after) || after.generation != next.state.generation || after.viewModel != next.state.viewModel || after.rawMapId != next.state.rawMapId ||
            after.mapId != next.state.mapId || after.underground != next.state.underground) {
            next.valid = false;
            next.state.deathValid = false;
            next.decorations = {};
            next.decorationStorage_.reset();
            next.playerMarkers.clear();
            next.memoMarkers.clear();
        }
        std::lock_guard lock(mutex_);
        snapshot_ = std::move(next);
    };
    bool cached = false;
    // Chest open state changes without generation/rawMapId/viewModel changing;
    // fold it into the cached condition so opened chests redraw at once.
    uint64_t nextChestHash = 0;
    if (showChests && loadChests()) {
        refreshChestLotFlags();
        nextChestHash = chestStateHash();
        // Publish the embedded chest icons once, alongside the dataset load.
        // Missing PNGs disable chest markers silently (like missing data files).
        // The decode failure is retried a bounded number of times, then logged
        // once — the icons cannot appear without a successful decode.
        if (!gResources.runtimeIcon(CHEST_ICON_CLOSED) || !gResources.runtimeIcon(CHEST_ICON_OPENED)) {
            if (chestIconRetries_ < 3) {
                ++chestIconRetries_;
                std::wstring dir = std::wstring(api->getModulePath()) + L"\\data\\" + L"engUS\\"; // Icons are language-independent.
                auto readPng = [&](const wchar_t *name) -> std::vector<uint8_t> {
                    std::ifstream ifs((dir + name).c_str(), std::ios::binary);
                    return ifs ? std::vector<uint8_t>(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>()) : std::vector<uint8_t>{};
                };
                auto closed = readPng(L"chest_closed.png"), opened = readPng(L"chest_opened.png");
                if (!closed.empty() && !opened.empty()) {
                    std::array<EmbeddedIcon, 2> icons{{{CHEST_ICON_CLOSED, closed}, {CHEST_ICON_OPENED, opened}}};
                    if (!gResources.loadEmbeddedIcons(icons))
                        std::fprintf(stderr, "[Minimap] chest icons failed to decode (data/engUS/chest_closed.png + chest_opened.png); retrying %d more time(s)\n", 3 - chestIconRetries_);
                } else if (chestIconRetries_ == 3) {
                    std::fprintf(stderr, "[Minimap] chest icon PNGs missing in data/engUS (markers disabled)\n");
                }
            }
        }
    }
    {
        std::lock_guard lock(mutex_);
        if (GetTickCount64() < markerRefresh_ && collectedOthers_ == showOthers && collectedChests_ == showChests && chestStateHash_ == nextChestHash && snapshot_.valid &&
            snapshot_.state.generation == next.state.generation && snapshot_.state.rawMapId == next.state.rawMapId && snapshot_.state.viewModel == next.state.viewModel) {
            next.roundtable = snapshot_.roundtable;
            next.homeIcon = snapshot_.homeIcon;
            next.decorations = snapshot_.decorations;
            next.decorationStorage_ = snapshot_.decorationStorage_;
            cached = true;
        }
    }
    if (cached) {
        publish();
        return;
    }
    markerRefresh_ = GetTickCount64() + 200;
    collectedOthers_ = showOthers;
    collectedChests_ = showChests;
    chestStateHash_ = nextChestHash;
    auto decorations = std::make_shared<std::vector<DecorationInfo>>();
    size_t previousCount = 0;
    {
        std::lock_guard lock(mutex_);
        previousCount = snapshot_.decorations.size();
    }
    decorations->reserve(previousCount);
    const auto layout = gameLayout();
    uint32_t homeId = 0;
    auto common = nativeApi->findParamTable(141);
    util::ParamRows commonRows;
    if (commonRows.open(common))
        for (const auto &entry: commonRows.rows())
            if (entry.id == 0) {
                (void)commonRows.field(entry, 0x278, homeId);
                break;
            }
    struct GraceIcons {
        uint32_t base = 0, alternate = 0;
    };
    std::unordered_map<uint64_t, GraceIcons> nativeGraceIcons;
    auto view = next.state.viewModel;
    if (conversionGeneration_ != next.state.generation || conversions_.size() > 4096) {
        conversions_.clear();
        conversionGeneration_ = next.state.generation;
    }
    MapConverter converter(view, layout.mapMask, conversions_);
    uintptr_t graces = pointer(view + 0x2E8), end = pointer(view + 0x2F0);
    if (graces && end >= graces && layout.graceStride && (end - graces) % layout.graceStride == 0 && (end - graces) / layout.graceStride < 2000) {
        // Copy the native grace array once; fields past its end, or an
        // unreadable copy, fall back to individual reads.
        std::vector<uint8_t> graceBytes(end - graces);
        bool copied = readBytes(graces, graceBytes.data(), graceBytes.size());
        auto field = [&](uintptr_t address, auto &value) {
            size_t offset = address - graces;
            if (copied && offset <= graceBytes.size() && sizeof(value) <= graceBytes.size() - offset) {
                std::memcpy(&value, graceBytes.data() + offset, sizeof(value));
                return true;
            }
            return read(address, value);
        };
        for (auto entry = graces; entry < end; entry += layout.graceStride) {
            uint32_t id;
            uint8_t normal = 1;
            if (!field(entry + 0x238, id) || !field(entry + layout.graceNormalOffset, normal))
                continue;
            GraceIcons icons{};
            if (field(entry + (normal ? 0x248 : 0x288), icons.base)) {
                if (layout.alternateIcons)
                    (void)field(entry + (normal ? 0x2C8 : 0x308), icons.alternate);
                nativeGraceIcons[id] = icons;
            }
        }
    }
    rows<BonfireWarpParam>(43, 48, [&](uint64_t id, const BonfireWarpParam &row, size_t size) {
        // Only the home grace and discovered graces need an icon, so skip
        // the alternate-text flag reads for every undiscovered grace.
        bool home = id == homeId, discovered = flag(row.eventflagId);
        if (!home && !discovered)
            return;
        uint32_t raw = rawMap(row.areaNo, row.gridXNo, row.gridZNo);
        uint32_t selected = row.iconId;
        auto game = nativeGraceIcons.find(id);
        bool alt = layout.alternateIcons && size >= sizeof(row) && alternate(row, 168, 200);
        if (game != nativeGraceIcons.end())
            selected = alt ? game->second.alternate : game->second.base;
        else if (alt && row.altIconId)
            selected = row.altIconId;
        if (home) {
            next.roundtable = next.state.rawMapId == raw;
            next.homeIcon = selected;
        }
        if (!discovered)
            return;
        DecorationInfo marker;
        marker.id = id;
        marker.iconId = selected;
        marker.source = DecorationSource::Grace;
        marker.maps = (row.dispMask00 ? 1 : 0) | (row.dispMask01 ? 2 : 0) | (row.dispMask02 ? 4 : 0);
        marker.maps &= layout.mapMask;
        if (!marker.maps || !selected || home || !converter.convert(raw, row.posX, row.posZ, marker.x, marker.y))
            return;
        marker.cleared = cleared(row.clearedEventFlagId);
        decorations->push_back(marker);
    });
    size_t pointStart = decorations->size();
    size_t pointRows =
        rows<WorldMapPointParam>(87, offsetof(WorldMapPointParam, posZ_forDistViewMark) + sizeof(float), [&](uint64_t id, const WorldMapPointParam &row, size_t size) {
            // Our own injected chest rows are drawn by the ENGINE on the native
            // map; the corner minimap must not double-draw them.
            if (id >= 950000)
                return;
            // NPC pins and the low-ID points used by map mods have a separate
            // switch. Other points, including quest pins (87/88), stay landmarks.
            const bool other = id < 78500 || row.iconId == 80;
            if ((other && !showOthers) || (!row.iconId && !row.distViewIconId && (!layout.alternateIcons || !row.altIconId)))
                return;
            const uint32_t maps = ((row.dispMask00 ? 1u : 0u) | (row.dispMask01 ? 2u : 0u) | (row.dispMask02 ? 4u : 0u)) & layout.mapMask;
            if (!maps)
                return; // Runtime DLL markers zero these masks and use their own visibility.
            // A missing opening condition is always enabled. Map for Goblins
            // uses zero here and controls visibility through the active text flags.
            bool opened = enabled(row.eventFlagId), distant = !opened && flag(row.distViewEventFlagId);
            if (!opened && !distant)
                return;
            // WorldMapPinData::_Update (0x87BF90): ordinary points require an
            // active text slot. Mod completion points disable theirs when the
            // colocated grace activates, while area/no-text points remain visible.
            if (!row.isAreaIcon && !row.isEnableNoText && !hasText(row))
                return;
            DecorationInfo marker;
            marker.id = id;
            marker.iconId = row.iconId;
            marker.source = other ? DecorationSource::Other : DecorationSource::Landmark;
            marker.areaIcon = row.isAreaIcon;
            marker.maps = maps;
            if (!opened && distant && row.distViewIconId)
                marker.iconId = row.distViewIconId;
            else if (layout.alternateIcons && size >= sizeof(row) && alternate(row, 192, 224) && row.altIconId)
                marker.iconId = row.altIconId;
            uint32_t raw = rawMap(row.areaNo, row.gridXNo, row.gridZNo);
            float x = row.posX, z = row.posZ;
            if (distant && row.isOverrideDistViewMarkPos) {
                raw = rawMap(row.areaNo_forDistViewMark, row.gridXNo_forDistViewMark, row.gridZNo_forDistViewMark);
                x = row.posX_forDistViewMark;
                z = row.posZ_forDistViewMark;
            }
            if (!marker.iconId || !converter.convert(raw, x, z, marker.x, marker.y))
                return;
            marker.cleared = cleared(row.clearedEventFlagId);
            marker.rotationRad = row.angle * std::numbers::pi_v<float> / 180.f;
            decorations->push_back(marker);
        });
    // Native Item_i clones are inserted at the template's child index
    // (0x74C0D0). Earlier entries in the ascending-ID pin list are on top.
    // Preserve that order for all points, independent of icon/category.
    {
        auto points = std::span(*decorations).subspan(pointStart);
        if (std::ranges::is_sorted(points, {}, &DecorationInfo::id))
            std::ranges::reverse(points);
        else
            std::ranges::sort(points, std::greater{}, &DecorationInfo::id);
    }
    if (showOthers && !next.roundtable && (next.state.mapId == 0 || next.state.mapId == 10)) {
        const uint32_t layer = next.state.mapId == 10 ? 2 : (next.state.underground & 1) ? 1 : 0;
        // The DLL adds native children to ItemList after the game's pins.
        // Its API supplies their own child depths, not category priorities.
        for (const auto &point: gGoblins.viewPoints(layer)) {
            DecorationInfo marker;
            marker.id = point.id;
            marker.iconId = point.icon_id;
            marker.maps = (1u << layer) & layout.mapMask;
            marker.source = DecorationSource::Other;
            marker.runtimeIcon = true;
            if (marker.maps && converter.convert(point.raw_map_id, point.x, point.z, marker.x, marker.y))
                decorations->push_back(marker);
        }
    }
    size_t visibleChests = 0, skippedChests = 0;
    if (showChests && !chests_.empty()) {
        // Chests' raw map ids are always m60/m61. m61 (DLC) chests belong to
        // layer 2 only; m60 chests use both base layers so the converter's
        // layer placement decides where each actually renders — the same
        // convention the grace markers follow through their dispMask.
        const uint32_t baseMaps = 1u | 2u;
        for (const auto &chest: chests_) {
            DecorationInfo marker;
            marker.id = chest.lotId;
            marker.iconId = (bool(flag(chest.flagId)) || lotFlags_.contains(chest.lotId)) ? CHEST_ICON_OPENED : CHEST_ICON_CLOSED;
            marker.maps = (chest.rawMapId >> 24) == 61 ? (1u << 2) : baseMaps;
            marker.source = DecorationSource::Chest;
            marker.runtimeIcon = true;
            if ((marker.maps & layout.mapMask) && converter.convert(chest.rawMapId, chest.x, chest.z, marker.x, marker.y)) {
                decorations->push_back(marker);
                ++visibleChests;
            } else
                ++skippedChests;
        }
        // Chest ids are lot ids (~10^9), far above native pin ids: appending
        // after the points' descending sort keeps them underneath everything,
        // matching the native pin layering.
        std::ranges::sort(std::span(*decorations).subspan(decorations->size() - visibleChests), std::greater{}, &DecorationInfo::id);
    }
    if (nativeApi->log) {
        uint64_t others = 0, missingIcons = 0;
        for (const auto &marker: *decorations) {
            others += marker.source == DecorationSource::Other;
            missingIcons += !(marker.runtimeIcon ? gResources.runtimeIcon(marker.iconId) : gResources.icon(marker.iconId));
        }
        std::array<uint64_t, 9> counts{next.state.generation, pointRows, decorations->size() - pointStart, others, missingIcons, gResources.iconCount(), uint64_t(showOthers), visibleChests, skippedChests};
        if (counts != diagnosticCounts_) {
            char line[260];
            std::snprintf(line, sizeof(line), "minimap-markers others=%d point-rows=%zu visible-points=%zu visible-others=%llu missing-icons=%llu recipes=%zu visible-chests=%zu skipped-chests=%zu\n",
                          showOthers, pointRows, decorations->size() - pointStart, static_cast<unsigned long long>(others), static_cast<unsigned long long>(missingIcons),
                          gResources.iconCount(), visibleChests, skippedChests);
            nativeApi->log(line);
            diagnosticCounts_ = counts;
        }
    }
    next.decorationStorage_ = std::move(decorations);
    next.decorations = *next.decorationStorage_;
    publish();
}
MapSnapshot Data::snapshot() const {
    std::lock_guard lock(mutex_);
    return snapshot_;
}
} // namespace er::minimap
