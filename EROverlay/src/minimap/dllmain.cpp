#include "chestinject.hpp"
#include "data.hpp"
#include "fullmap.hpp"
#include "goblins.hpp"
#include "render.hpp"
#include "resources.hpp"

#include "api.h"

#define WIN32_LEAN_AND_MEAN
#include <cstdio>
#include <windows.h>

EROverlayAPI *api;

int init(EROverlayAPI *erOverlayAPI) {
    api = erOverlayAPI;

    auto core = GetModuleHandleW(L"EROverlay.dll");
    if (!core)
        core = GetModuleHandleW(L"winhttp.dll");
    auto getNative = core ? reinterpret_cast<const EROverlayNativeAPI *(*)(uint32_t)>(GetProcAddress(core, "getEROverlayNativeAPI")) : nullptr;
    er::minimap::nativeApi = getNative ? getNative(1) : nullptr;
    if (er::minimap::nativeApi && (er::minimap::nativeApi->size < ER_NATIVE_API_V1_SIZE || er::minimap::nativeApi->version != 1))
        er::minimap::nativeApi = nullptr;

    // Lifecycle heartbeat: proves this exact build is loaded and the plugin
    // entry points are wired, independent of any game-memory feature.
    std::fprintf(stderr, "[Minimap] plugin v1.9.4 alive (update thread will report fullscreen-map state)\n");
    std::fflush(stderr);

    return 0;
}

void update() {
    er::minimap::gResources.update();
    er::minimap::gData.update();
    er::minimap::gFullscreenMap.update();
    er::minimap::gChestInjector.update();
}

static er::minimap::Renderer *renderer = nullptr;

int createRenderer(void *context, void *allocFunc, void *freeFunc, void *userData) {
    renderer = new er::minimap::Renderer();
    renderer->init(context, allocFunc, freeFunc, userData);
    return 0;
}

void destroyRenderer() {
    delete renderer;
    renderer = nullptr;
}

bool render() {
    if (!renderer)
        return false;
    return renderer->render();
}

void uninit() {
    destroyRenderer();
    er::minimap::gResources.stop();
    er::minimap::gGoblins.stop();
    er::minimap::nativeApi = nullptr;
}

static PluginExports exports = {init, uninit, update, createRenderer, destroyRenderer, render};

PLUGIN_DEFINE(exports)

// Immutable definitions, atomic CPU jobs and snapshots allow update/render
// concurrency; create/destroy/uninit remain excluded by the core lifecycle lock.
PLUGIN_EXPORT bool supportsConcurrentUpdateRender() { return true; }

PLUGIN_EXPORT ERRenderLayer getRenderLayer() { return ER_RENDER_LAYER_BELOW_UI; }
