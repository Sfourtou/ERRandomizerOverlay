#pragma once

#include "gfx.hpp"

namespace er::minimap {

struct RuntimeIcon {
    uint32_t id;
    util::Bytes lossless2;
    util::Bytes matrix;
};

// A PNG image imported as a runtime icon, e.g. the embedded chest markers.
struct EmbeddedIcon {
    uint32_t id;
    util::Bytes png;
};

// Decode SWF DefineBitsLossless2 (palette RGBA or premultiplied ARGB) into
// a straight-alpha RGBA8 DDS. The caller bounds the whole imported catalog.
[[nodiscard]] bool decodeRuntimeIcon(const RuntimeIcon &source, IconRecipe &recipe, std::vector<uint8_t> &dds, size_t byteLimit);

// Decode a PNG into a straight-alpha RGBA8 DDS with an identity matrix
// centered on the origin (PNG alpha is already straight, no premultiply).
[[nodiscard]] bool decodeEmbeddedIcon(const EmbeddedIcon &source, IconRecipe &recipe, std::vector<uint8_t> &dds, size_t byteLimit);

} // namespace er::minimap
