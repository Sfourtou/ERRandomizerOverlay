#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

#include "chestinject.hpp"
#include "data.hpp"

#include "api.h"
#include "resources.hpp"

extern EROverlayAPI *api;
extern const EROverlayNativeAPI *nativeApi;

namespace er::minimap {
ChestInjector gChestInjector;
namespace {
// WorldMapPointParam row layout (256 bytes) — field offsets from the shared
// paramdef header, re-asserted here so a struct change cannot silently break
// the hand-built rows.
constexpr size_t ROW_SIZE = 256;
constexpr size_t OFF_EVENT_FLAG = 0x04;
constexpr size_t OFF_ICON_ID = 0x0C;
constexpr size_t OFF_DISP_MASK = 0x18; // dispMask00 bit0, dispMask01 bit1, dispMask02 bit2.
constexpr size_t OFF_AREA_NO = 0x20;
constexpr size_t OFF_GRID_X = 0x21;
constexpr size_t OFF_GRID_Z = 0x22;
constexpr size_t OFF_POS_X = 0x24;
constexpr size_t OFF_POS_Z = 0x2C;
constexpr size_t OFF_TEXT_ID_1 = 0x30;
constexpr size_t OFF_TEXT_DISABLE_1 = 0x38;
constexpr size_t OFF_SELECT_MIN_ZOOM = 0xB4;

// Param file layout (per ERR-MapForGoblins-DLL, live-verified).
constexpr size_t WRAPPER_HEADER = 0x10; // Wrapper in front of the file: +0 u32 locator offset, +4 i32 rows.
constexpr size_t FILE_HEADER = 0x40;    // num_rows u16@0x0A, type-string offset u64@0x10, data_start u64@0x30.
constexpr size_t LOCATOR_SIZE = 24;     // {row_id u64, param_offset u64, param_end_offset u64}.
constexpr size_t WRAPPER_LOC_SIZE = 8;  // {i32 row, i32 index} — engine id-lookup, 16-aligned offset.

// Injected row ids live above the vanilla range (vanilla WorldMapPointParam
// ids are < 790000); 950000+ cannot collide and is easy to filter downstream.
constexpr uint32_t INJECTED_ROW_BASE = 950000;

// Vanilla treasure-style icon frame (stock 02_120_worldmap.gfx, frames 1..348).
constexpr uint16_t CHEST_ICON = 46;

void log(const char *line) { std::fprintf(stderr, "[Minimap] %s\n", line); }
} // namespace

// One chest row per tracked chest. data.chests() supplies the dataset rows
// (raw map id with area/grid packing, tile-local x/z, lot id) and the live
// grant flags resolved from the actual lot rows, so hiding follows
// randomization exactly.
void buildChestRows(std::vector<uint8_t> &rows) {
    rows.clear();
    rows.reserve(gData.chests().size() * ROW_SIZE);
    uint32_t nextRowId = INJECTED_ROW_BASE;
    for (const auto &chest: gData.chests()) {
        if (!chest.rawMapId)
            continue;
        uint8_t row[ROW_SIZE]{};
        const uint32_t area = (chest.rawMapId >> 24) & 0xFF;
        const uint32_t gridX = (chest.rawMapId >> 16) & 0xFF;
        const uint32_t gridZ = (chest.rawMapId >> 8) & 0xFF;
        // Page masks: bit0 overworld (M00), bit1 underground (M01), bit2 DLC (M02).
        // Interior areas fold onto their base page via the engine's own
        // WorldMapLegacyConvParam; the masks below follow the areas the game's
        // own param rows use (MFG reference data, area -> mask table).
        uint8_t mask = 1;
        if (area == 12)
            mask = 2;
        else if ((area >= 20 && area <= 28) || (area >= 40 && area <= 43) || area == 61)
            mask = 4;
        uint32_t dispMask = 0;
        if (mask & 1)
            dispMask |= 0x01u;
        if (mask & 2)
            dispMask |= 0x02u;
        if (mask & 4)
            dispMask |= 0x04u;
        std::memcpy(row + OFF_DISP_MASK, &dispMask, 4);
        // Open gate: the live getItemFlagId of the chest's lot row (the
        // randomizer rewrites the lot in place) — when the chest is looted the
        // engine hides the marker on the next frame. UINT32_MAX would be
        // "always visible": use the chest's dataset flag when no live lot
        // flag is known, and fall back to a never-set flag id that cannot
        // hide the marker prematurely.
        uint32_t openFlag = gData.lotFlag(chest.lotId);
        if (!openFlag)
            openFlag = chest.flagId;
        if (!openFlag)
            openFlag = 0xFFFFFFFFu; // No gate known: always show.
        std::memcpy(row + OFF_TEXT_DISABLE_1, &openFlag, 4);
        const uint16_t icon = CHEST_ICON;
        std::memcpy(row + OFF_ICON_ID, &icon, 2);
        row[OFF_AREA_NO] = static_cast<uint8_t>(area);
        row[OFF_GRID_X] = static_cast<uint8_t>(gridX);
        row[OFF_GRID_Z] = static_cast<uint8_t>(gridZ);
        std::memcpy(row + OFF_POS_X, &chest.x, 4);
        std::memcpy(row + OFF_POS_Z, &chest.z, 4);
        // No label: textless points are dropped by the engine unless
        // isEnableNoText is set (bit0 of the byte holding dispMask00..07 at
        // +0x18's bit field cluster — same byte row as the disp masks).
        row[OFF_TEXT_ID_1] = 0xFF; // textId1 = -1
        row[OFF_TEXT_ID_1 + 1] = row[OFF_TEXT_ID_1 + 2] = row[OFF_TEXT_ID_1 + 3] = 0xFF;
        row[OFF_DISP_MASK + 2] |= 0x01u; // isEnableNoText = 1 (byte 0x1A bits 0-5).
        row[OFF_SELECT_MIN_ZOOM] = 2;    // Visible at every zoom step the map allows.
        uint32_t rowId = nextRowId++;
        std::memcpy(row, &rowId, 4); // Row id dword at +0x00 (dword form of the locator key).
        rows.insert(rows.end(), row, row + ROW_SIZE);
    }
}

bool ChestInjector::buildBlob(uintptr_t paramFile, size_t paramFileBytes) {
    // Validate the vanilla blob exactly like our ParamRows reader before
    // trusting the header offsets we are about to rebuild.
    uint8_t header[FILE_HEADER]{};
    if (paramFileBytes < FILE_HEADER + 0x10 || paramFile & 0xF)
        return false;
    SIZE_T copied = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(paramFile), header, FILE_HEADER, &copied) || copied != FILE_HEADER)
        return false;
    if (header[0x2C])
        return false;
    uint16_t vanillaRows = 0;
    std::memcpy(&vanillaRows, header + 0x0A, 2);
    uint64_t typeOffset = 0, dataStart = 0;
    std::memcpy(&typeOffset, header + 0x10, 8);
    std::memcpy(&dataStart, header + 0x30, 8);
    if (!vanillaRows || vanillaRows > 20000 || dataStart < FILE_HEADER || dataStart > paramFileBytes || typeOffset < dataStart || typeOffset > paramFileBytes)
        return false;
    const size_t locatorsEnd = FILE_HEADER + size_t(vanillaRows) * LOCATOR_SIZE;
    if (dataStart < locatorsEnd || locatorsEnd > paramFileBytes)
        return false;
    // The wrapper in front of the file: locator array offset must be 16-aligned
    // (the engine rounds it up before binary-searching) and the row count must
    // match the file header.
    uint8_t wrapper[WRAPPER_HEADER]{};
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(paramFile - WRAPPER_HEADER), wrapper, WRAPPER_HEADER, &copied) || copied != WRAPPER_HEADER)
        return false;
    uint32_t wrapperLocOffset = 0;
    int32_t wrapperRows = 0;
    std::memcpy(&wrapperLocOffset, wrapper, 4);
    std::memcpy(&wrapperRows, wrapper + 4, 4);
    if (wrapperRows != vanillaRows || (wrapperLocOffset & 0xF) || wrapperLocOffset < typeOffset || wrapperLocOffset + size_t(vanillaRows) * WRAPPER_LOC_SIZE > paramFileBytes)
        return false;

    // Copy vanilla rows: locators + row data (row bytes are read once into a
    // local buffer — the blob must not alias game memory).
    std::vector<uint64_t> vanillaIds(vanillaRows);
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> allRows;
    allRows.reserve(size_t(vanillaRows) + 256);
    std::vector<uint8_t> locatorBuf(size_t(vanillaRows) * LOCATOR_SIZE);
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(paramFile + FILE_HEADER), locatorBuf.data(), locatorBuf.size(), &copied) || copied != locatorBuf.size())
        return false;
    const char *typeString = reinterpret_cast<const char *>(header) + (typeOffset - dataStart) + (dataStart - dataStart);
    // Read the type-name string from the live file (offset from file start).
    char typeName[64]{};
    size_t typeLen = std::min<uint64_t>(sizeof(typeName) - 1, paramFileBytes - typeOffset);
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(paramFile + typeOffset), typeName, typeLen, &copied) || !copied)
        return false;
    typeName[sizeof(typeName) - 1] = 0;
    typeLen = std::strlen(typeName) + 1;
    for (uint16_t i = 0; i < vanillaRows; ++i) {
        const uint8_t *loc = locatorBuf.data() + i * LOCATOR_SIZE;
        uint64_t rowId = 0, rowOffset = 0, rowEnd = 0;
        std::memcpy(&rowId, loc, 8);
        std::memcpy(&rowOffset, loc + 8, 8);
        std::memcpy(&rowEnd, loc + 16, 8);
        // param_end_offset is a shared end marker (the type-string start), not
        // a per-row bound — MFG's builder writes the same end for every row.
        if (rowOffset < dataStart || rowOffset > paramFileBytes || rowEnd != typeOffset)
            return false;
        std::vector<uint8_t> data(ROW_SIZE);
        if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(paramFile + rowOffset), data.data(), ROW_SIZE, &copied) || copied != ROW_SIZE)
            return false;
        allRows.emplace_back(rowId, std::move(data));
    }

    // Chest rows from the dataset (already validated when loaded).
    std::vector<uint8_t> chestRows;
    buildChestRows(chestRows);
    if (chestRows.empty()) {
        log("chest injection: no chest rows built (dataset empty)");
        return false;
    }
    for (size_t i = 0; i < chestRows.size(); i += ROW_SIZE) {
        uint32_t rowId = 0;
        std::memcpy(&rowId, chestRows.data() + i, 4);
        allRows.emplace_back(rowId, std::vector<uint8_t>(chestRows.begin() + i, chestRows.begin() + i + ROW_SIZE));
    }
    std::sort(allRows.begin(), allRows.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    for (size_t i = 1; i < allRows.size(); ++i)
        if (allRows[i].first == allRows[i - 1].first)
            return false; // Duplicate row id: engine id-lookup would be ambiguous.

    const size_t totalRows = allRows.size();
    const size_t rowLocStart = FILE_HEADER;
    const size_t dataStartNew = rowLocStart + totalRows * LOCATOR_SIZE;
    const size_t typeStrStart = dataStartNew + totalRows * ROW_SIZE;
    const size_t wrapperLocStart = (typeStrStart + typeLen + 0xFu) & ~size_t(0xF);
    const size_t fileSizeNew = wrapperLocStart + totalRows * WRAPPER_LOC_SIZE;
    const size_t allocBytes = WRAPPER_HEADER + fileSizeNew;

    // The engine frees the param file with _aligned_free(file - 0x10); placing
    // the wrapper at the _aligned_malloc base makes that free receive exactly
    // the pointer this allocation returned — matched free, no shutdown crash.
    uint8_t *base = static_cast<uint8_t *>(_aligned_malloc(allocBytes, 16));
    if (!base)
        return false;
    std::memset(base, 0, allocBytes);
    uint8_t *file = base + WRAPPER_HEADER;
    std::memcpy(file, header, FILE_HEADER);
    *reinterpret_cast<uint16_t *>(file + 0x0A) = static_cast<uint16_t>(totalRows);
    *reinterpret_cast<uint64_t *>(file + 0x10) = typeStrStart;
    *reinterpret_cast<uint32_t *>(file + 0x00) = static_cast<uint32_t>(typeStrStart);
    *reinterpret_cast<uint16_t *>(file + 0x04) = static_cast<uint16_t>(dataStartNew);
    *reinterpret_cast<uint64_t *>(file + 0x30) = dataStartNew;
    std::memcpy(file + typeStrStart, typeName, typeLen);
    for (size_t i = 0; i < totalRows; ++i) {
        const size_t dataOffset = dataStartNew + i * ROW_SIZE;
        uint8_t *loc = file + rowLocStart + i * LOCATOR_SIZE;
        const uint64_t rowId = allRows[i].first;
        std::memcpy(loc, &rowId, 8);
        const uint64_t off = dataOffset, end = typeStrStart;
        std::memcpy(loc + 8, &off, 8);
        std::memcpy(loc + 16, &end, 8);
        std::memcpy(file + dataOffset, allRows[i].second.data(), ROW_SIZE);
        uint8_t *wrap = file + wrapperLocStart + i * WRAPPER_LOC_SIZE;
        const int32_t id32 = static_cast<int32_t>(rowId);
        const int32_t idx = static_cast<int32_t>(i);
        std::memcpy(wrap, &id32, 4);
        std::memcpy(wrap + 4, &idx, 4);
    }
    *reinterpret_cast<uint32_t *>(base) = static_cast<uint32_t>(wrapperLocStart);
    *reinterpret_cast<int32_t *>(base + 4) = static_cast<int32_t>(totalRows);

    blob_ = base;
    blobBytes_ = allocBytes;
    totalRows_ = totalRows;
    return true;
}

void ChestInjector::swapIn(uintptr_t rescap, size_t totalRows) {
    // Size first, then pointer: the engine never sees the new pointer with a
    // stale too-small size. Both stores are aligned 8-byte atomic writes on
    // x64; the engine reads the pair on the next map open.
    const int64_t size = static_cast<int64_t>(blobBytes_ - WRAPPER_HEADER);
    SIZE_T written = 0;
    if (!WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<void *>(rescap + 0x78), &size, sizeof(size), &written) || written != sizeof(size))
        return;
    const uint8_t *file = blob_ + WRAPPER_HEADER;
    if (!WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<void *>(rescap + 0x80), &file, sizeof(file), &written) || written != sizeof(file))
        return;
    injected_ = true;
    char line[128];
    std::snprintf(line, sizeof(line), "chest injection: %zu rows swapped in (blob %zu bytes)", totalRows, blobBytes_ - WRAPPER_HEADER);
    log(line);
}

bool ChestInjector::update() {
    if (injected_ || failed_)
        return injected_;
    // The native API grew findParamResCap in version 1; check the size the
    // same way every other optional member is guarded. Older cores never get
    // the injection (they also lack the display-state extension).
    if (!nativeApi || !nativeApi->findParamResCap || nativeApi->size < offsetof(EROverlayNativeAPI, findParamResCap) + sizeof(nativeApi->findParamResCap))
        return false;
    const uintptr_t rescap = nativeApi->findParamResCap(87);
    if (!rescap)
        return false; // Regulation not loaded yet; retried next update.
    // Validate before swapping: the vanilla file pointer must parse as a
    // param file with the row count the wrapper header claims.
    uintptr_t vanillaFile = 0;
    SIZE_T copied = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(rescap + 0x80), &vanillaFile, sizeof(vanillaFile), &copied) || copied != sizeof(vanillaFile) || !vanillaFile)
        return false;
    int64_t vanillaSize = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(rescap + 0x78), &vanillaSize, sizeof(vanillaSize), &copied) || copied != sizeof(vanillaSize) || vanillaSize <= 0)
        return false;
    if (!buildBlob(vanillaFile, static_cast<size_t>(vanillaSize))) {
        failed_ = true; // Never guess into a neighboring field on an unknown build.
        log("chest injection: vanilla param header failed validation; aborted for this session");
        return false;
    }
    swapIn(rescap, totalRows_);
    return injected_;
}

} // namespace er::minimap
