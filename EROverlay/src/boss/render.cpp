#include "render.hpp"

#include "data.hpp"

#include "api.h"
#include "util/string.hpp"

#include <imgui.h>

#include <algorithm>
#include <cstdio>
#include <functional>
#include <map>
#include <vector>

extern EROverlayAPI *api;

namespace fmt {
template<>
struct formatter<er::bosses::IntProxy>: formatter<int> {
    auto format(const er::bosses::IntProxy &value, format_context &ctx) const { return formatter<int>::format(value.value, ctx); }
};
} // namespace fmt

namespace er::bosses {

void Renderer::init(void *context, void *allocFunc, void *freeFunc, void *userData) {
    ImGui::SetCurrentContext((ImGuiContext *)context);
    ImGui::SetAllocatorFunctions((ImGuiMemAllocFunc)allocFunc, (ImGuiMemFreeFunc)freeFunc, userData);
    killText_ = api->configGet("boss.boss_kill_text");
    challengeText_ = api->configGet("boss.challenge_status_text");
    const std::string newlinePlaceholder = "$n";
    const std::string newline = "\n";
    const std::string igtPlaceholder = "{igt}";
    const std::string igtMinSec = "{igt:.0%M:%S}";
    const std::string igtHourMinSec = "{igt:.0%H:%M:%S}";
    util::replaceAll(killText_, newlinePlaceholder, newline);
    util::replaceAll(challengeText_, newlinePlaceholder, newline);
    // Duplicate before substituting igt format — hour variant uses %H:%M:%S
    killTextHour_ = killText_;
    challengeTextHour_ = challengeText_;
    util::replaceAll(killText_, igtPlaceholder, igtMinSec);
    util::replaceAll(challengeText_, igtPlaceholder, igtMinSec);
    util::replaceAll(killTextHour_, igtPlaceholder, igtHourMinSec);
    util::replaceAll(challengeTextHour_, igtPlaceholder, igtHourMinSec);
    allowRevive_ = api->configEnabled("boss.allow_revive");
    // Randomizer placements are hidden until the boss dies unless always-reveal is set.
    revealOnKill_ = api->configGetString("boss.randomizer_reveal", L"on_kill") == L"always" ? false : true;
    showDefeatedFilter_ = api->configEnabled("boss.randomizer_pool_filter");
    showRemaining_ = api->configGetString("boss.randomizer_pool", L"true") == std::wstring(L"true");
    std::wstring language = api->configGetString("common.language", L"");
    if (language.empty())
        language = api->getGameLanguage();
    chinese_ = _wcsicmp(language.c_str(), L"zhoCN") == 0 || _wcsicmp(language.c_str(), L"zhoTW") == 0;
    const auto &pos = api->configGet("boss.panel_pos");
    auto posVec = util::strSplitToFloatVec(pos);
    if (posVec.size() >= 4) {
        posX_ = posVec[0];
        posY_ = posVec[1];
        width_ = posVec[2];
        height_ = posVec[3];
    }
    args_.clear();
    args_.push_back(fmt::arg("kills", std::cref(kills_)));
    args_.push_back(fmt::arg("total", std::cref(total_)));
    args_.push_back(fmt::arg("deaths", std::cref(deaths_)));
    args_.push_back(fmt::arg("pb", std::cref(pb_)));
    args_.push_back(fmt::arg("tries", std::cref(tries_)));
    args_.push_back(fmt::arg("chests", std::cref(chests_)));
    args_.push_back(fmt::arg("chest_total", std::cref(chestTotal_)));
    args_.push_back(fmt::arg("chest_pb", std::cref(chestPb_)));
    args_.push_back(fmt::arg("igt", std::cref(igt_)));
}

static float calculatePos(float w, float n) {
    if (n >= 1.f)
        return n;
    if (n >= 0.f)
        return w * n;
    if (n <= -1.f)
        return w + n;
    return w + w * n;
}

std::string Renderer::formatStatusText(int igt, bool challengeMode) const {
    if (challengeMode) {
        return fmt::vformat(igt < 3600000 ? challengeText_ : challengeTextHour_, args_);
    }
    return fmt::vformat(igt < 3600000 ? killText_ : killTextHour_, args_);
}

void Renderer::renderMini(const RenderState &state) {
    if (ImGui::Begin("##bosses_window", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) {
        auto text = formatStatusText(state.inGameTime, state.challengeMode);
        ImGui::TextUnformatted(text.c_str());
        if (gBossDataSet.chestTotal() > 0) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.85f, 0.75f, 0.45f, 1.f), "%dC", state.chestCount);
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Chests opened: %d/%d", state.chestCount, state.chestTotal);
            }
        }
        ImGui::SameLine();
        if (ImGui::ArrowButton("##bosses_arrow", ImGuiDir_Down)) {
            showFull_ = true;
        }
    }
}

void Renderer::renderFull(const RenderState &state) {
    auto *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowSize(ImVec2(calculatePos(vp->Size.x, std::abs(width_)), calculatePos(vp->Size.y, std::abs(height_))), ImGuiCond_Always);
    if (ImGui::Begin("##bosses_window", nullptr, (ImGuiWindowFlags_NoDecoration & ~ImGuiWindowFlags_NoScrollbar) | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
        auto text = formatStatusText(state.inGameTime, state.challengeMode);
        ImGui::TextUnformatted(text.c_str());
        auto &style = ImGui::GetStyle();
        ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetFrameHeight() - style.WindowPadding.x - style.FramePadding.x);
        if (ImGui::ArrowButton("##bosses_arrow", ImGuiDir_Up)) {
            showFull_ = false;
        }

        // "Hide defeated" filter (opt-in via randomizer_pool_filter).
        if (showDefeatedFilter_) {
            ImGui::Checkbox("Hide defeated", &hideDefeated_);
        }

        // Show which spoiler log the randomizer placements come from.
        if (gBossDataSet.randoLoaded()) {
            const auto &logPath = gBossDataSet.randoPath();
            auto pos = logPath.find_last_of(L"\\/");
            std::wstring fileNameW = pos == std::wstring::npos ? logPath : logPath.substr(pos + 1);
            // Log filenames are ASCII (date, seed, hash); strip non-ASCII defensively.
            std::string fileName;
            for (wchar_t c: fileNameW) {
                fileName.push_back(c >= 32 && c < 127 ? static_cast<char>(c) : '?');
            }
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::TextUnformatted(fmt::format("Randomizer: {}", fileName).c_str());
            ImGui::PopStyleColor();
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%ls", logPath.c_str());
            }
        }

        bool popup = false;
        if (ImGui::BeginChild("##bosses_list", ImGui::GetContentRegionAvail())) {
            // Top-level regions; the tree renderer walks children recursively.
            std::vector<size_t> roots;
            const auto &regions = gBossDataSet.regions();
            for (size_t i = 0; i < regions.size(); i++) {
                if (regions[i].parent == kNoRegion) {
                    roots.push_back(i);
                }
            }
            renderRegionTree(roots, state, 0, popup);
        }
        ImGui::EndChild();

        renderRemainingPool(state);

        renderChestDebugLog(state);

        if (popup) {
            ImGui::OpenPopup("##bosses_revive_confirm");
            ImGui::SetNextWindowPos(ImVec2(vp->Size.x * 0.94f, vp->Size.y / 2.0f), ImGuiCond_Appearing, ImVec2(.5f, .5f));
        }
        renderRevivePopup();
    }
}

void Renderer::renderRegionTree(const std::vector<size_t> &regionIndices, const RenderState &state, int depth, bool &popup) {
    const auto &regions = gBossDataSet.regions();
    const auto &bosses = gBossDataSet.bosses();
    for (size_t idx: regionIndices) {
        const auto &region = regions[idx];
        if (hideDefeated_ && showDefeatedFilter_) {
            bool anyAlive = false;
            std::function<void(size_t)> checkAlive = [&](size_t ri) {
                const auto &r = regions[ri];
                for (auto bi: r.bosses) {
                    if (state.dead[bi] == 0) { anyAlive = true; }
                }
                for (auto ci: r.chests) {
                    if (state.chestsOpened[ci] == 0) { anyAlive = true; }
                }
                for (auto child: r.children) checkAlive(child);
            };
            checkAlive(idx);
            if (!anyAlive) {
                continue;
            }
        }

        // Tally boss/chest counts over the region and all descendants.
        int bossAlive = 0, bossTotal = 0, chestAlive = 0, chestTotal = 0;
        std::function<void(size_t)> tally = [&](size_t ri) {
            const auto &r = regions[ri];
            for (auto bi: r.bosses) {
                bossTotal++;
                if (state.dead[bi] == 0) bossAlive++;
            }
            for (auto ci: r.chests) {
                chestTotal++;
                if (state.chestsOpened[ci] == 0) chestAlive++;
            }
            for (auto child: r.children) tally(child);
        };
        tally(idx);

        std::string countSuffix;
        if (bossTotal > 0) {
            countSuffix = fmt::format(" | {}/{}B", bossAlive, bossTotal);
        }
        std::string indent(depth * 2, ' ');
        ImGui::SetNextItemOpen(depth < 2, ImGuiCond_Once);
        if (ImGui::TreeNode(&region, "%s%s  %d/%dC%s", indent.c_str(), region.name.c_str(),
                            chestAlive, chestTotal, countSuffix.c_str())) {
            // Sub-groups: Bosses and Chests as separate tree nodes.
            if (!region.bosses.empty()) {
                int alive = 0;
                for (auto bi: region.bosses) {
                    if (state.dead[bi] == 0) alive++;
                }
                if (ImGui::TreeNode(&region.bosses, "Bosses  %d/%d", alive, static_cast<int>(region.bosses.size()))) {
                    for (int j = 0; j < static_cast<int>(region.bosses.size()); j++) {
                        auto &bd = bosses[region.bosses[j]];
                        bool dead = state.dead[bd.index] != 0;
                        // "Hide defeated" filter: skip defeated bosses.
                        if (hideDefeated_ && showDefeatedFilter_ && dead) continue;
                        // In randomizer mode, reveal the placed enemy's name only once the
                        // boss is defeated (unless always_reveal is enabled); both names go
                        // to the tooltip.
                        bool rando = bd.randoPlacements != nullptr && !bd.randoPlacements->empty();
                        bool label = rando && (revealOnKill_ ? dead : true) && !bd.displayLabel.empty();
                        if (ImGui::Checkbox(label ? bd.displayLabel.c_str() : bd.boss.c_str(), &dead, dead) && dead && allowRevive_) {
                            popupBossIndex_ = static_cast<int>(bd.index);
                            reviveFailed_ = false;
                            popup = true;
                        }
                        if (ImGui::IsItemHovered()) {
                            if (rando && (dead || !revealOnKill_)) {
                                std::string placed = bd.displayLabel.empty() ? bd.boss : bd.displayLabel;
                                std::string tooltip = fmt::format("{}\nVanilla: {}", bd.place.empty() ? "(no location)" : bd.place.c_str(), bd.boss);
                                tooltip += fmt::format("\nPlaced: {}", placed);
                                const auto &first = bd.randoPlacements->front();
                                if (!first.sourcePlace.empty()) {
                                    tooltip += fmt::format(" (from {})", first.sourcePlace);
                                }
                                ImGui::SetTooltip("%s", tooltip.c_str());
                            } else if (rando) {
                                ImGui::SetTooltip("%s\nVanilla: %s\nRandomized — defeat the boss to reveal it", bd.place.empty() ? "(no location)" : bd.place.c_str(), bd.boss.c_str());
                            } else {
                                ImGui::SetTooltip("%s: %s", bd.boss.c_str(), bd.place.c_str());
                            }
                        }
                    }
                    ImGui::TreePop();
                }
            }
            if (!region.chests.empty()) {
                int alive = 0;
                for (auto ci: region.chests) {
                    if (state.chestsOpened[ci] == 0) alive++;
                }
                if (ImGui::TreeNode(&region.chests, "Chests  %d/%d", alive, static_cast<int>(region.chests.size()))) {
                    renderChestList(region.chests, state);
                    ImGui::TreePop();
                }
            }
            renderRegionTree(region.children, state, depth + 1, popup);
            ImGui::TreePop();
        }
    }
}

void Renderer::renderChestList(const std::vector<size_t> &chestIndices, const RenderState &state) {
    const auto &chests = gBossDataSet.chests();
    for (size_t ci: chestIndices) {
        auto &cd = chests[ci];
        if (hideDefeated_ && showDefeatedFilter_ && state.chestsOpened[ci]) continue;
        bool opened = state.chestsOpened[ci] != 0;
        std::string label = (cd.flagId == 0 && cd.lotFlagId == 0) ? cd.chest + " (?)" : cd.chest;
        if (ImGui::Checkbox(label.c_str(), &opened, opened)) {
            // Toggling is display-only; chest state comes from the game's open flags.
        }
        if (ImGui::IsItemHovered()) {
            std::string tooltip = cd.place.empty() ? cd.chest : fmt::format("{}: {}", cd.place, cd.chest);
            if (cd.flagId == 0 && cd.lotFlagId == 0) {
                tooltip += "\nNo event flag — track this chest on the website";
            }
            ImGui::SetTooltip("%s", tooltip.c_str());
        }
    }
}

// Debug watcher output (boss.chest_debug_watch=true): every flag bit change inside the
// tracked chests' event flag categories, newest last. Plain text lines "<flag> 0->1".
void Renderer::renderChestDebugLog(const RenderState &state) {
    const auto &log = gBossDataSet.chestDebugLog();
    if (log.empty()) {
        return;
    }
    if (ImGui::TreeNode("##chest_debug", "Chest flag changes (%zu)", log.size())) {
        for (const auto &line: log) {
            ImGui::TextUnformatted(line.c_str());
        }
        ImGui::TreePop();
    }
    // Flag resolution status for every tracked chest: which of the two candidate flags
    // (dataset / live ItemLotParam) is set. Catches chests whose grant wrote neither.
    if (ImGui::TreeNode("##chest_flags", "Chest flag status")) {
        const auto &chests = gBossDataSet.chests();
        for (size_t i = 0; i < chests.size(); i++) {
            const auto &cd = chests[i];
            bool opened = i < state.chestsOpened.size() && state.chestsOpened[i] != 0;
            ImGui::TextUnformatted(fmt::format("{}  dataset={} lot={} slot#{} extra#{} -> {}",
                                               cd.chest, cd.flagId, cd.lotFlagId, cd.slotFlagIds.size(),
                                               cd.extraFlags.size(), opened ? "OPEN" : "closed").c_str());
        }
        ImGui::TreePop();
    }
}

void Renderer::renderRemainingPool(const RenderState &state) {    if (!showRemaining_ || gBossDataSet.total() == 0) {
        return;
    }
    const auto &bosses = gBossDataSet.bosses();
    const auto &regions = gBossDataSet.regions();
    // Group alive bosses by the identity of the placed enemy (sourceId from the
    // spoiler log, known from the start — no location is revealed). The randomizer
    // can place the same boss at several locations, so groups show copy counts.
    // Bosses missing from the log (unidentified) are grouped by vanilla name.
    // Entries are split base game / Shadow of the Erdtree by their region's dlc flag.
    struct PoolEntry {
        std::string label;          // identity label
        uint32_t sourceId = 0;      // identity key (0 for vanilla-name groups)
        bool dlc = false;           // belongs to the Shadow of the Erdtree DLC
        int remaining = 0;          // copies not yet defeated
        int total = 0;              // copies in the whole run
    };
    std::vector<PoolEntry> pool;
    std::map<uint32_t, size_t> identifiedIndex;
    std::map<std::string, size_t> vanillaIndex;
    int remainingTotal = 0;
    for (const auto &bd: bosses) {
        bool dead = bd.index < state.dead.size() && state.dead[bd.index] != 0;
        bool dlc = false;
        if (bd.regionIndex < regions.size()) {
            dlc = regions[bd.regionIndex].dlc;
        }
        size_t index;
        if (bd.randoPlacements != nullptr && !bd.randoPlacements->empty()) {
            uint32_t sourceId = bd.randoPlacements->front().sourceId;
            auto it = identifiedIndex.find(sourceId);
            if (it == identifiedIndex.end()) {
                PoolEntry entry;
                entry.label = bd.randoPlacements->front().name;
                entry.sourceId = sourceId;
                entry.dlc = dlc;
                identifiedIndex[sourceId] = pool.size();
                index = pool.size();
                pool.push_back(std::move(entry));
            } else {
                index = it->second;
            }
        } else {
            auto it = vanillaIndex.find(bd.boss);
            if (it == vanillaIndex.end()) {
                PoolEntry entry;
                entry.label = bd.boss;
                entry.dlc = dlc;
                vanillaIndex[bd.boss] = pool.size();
                index = pool.size();
                pool.push_back(std::move(entry));
            } else {
                index = it->second;
            }
        }
        pool[index].total++;
        if (!dead) {
            pool[index].remaining++;
            remainingTotal++;
        }
    }
    // Keep only alive entries, sorted by name, base game first.
    std::vector<const PoolEntry *> aliveBase;
    std::vector<const PoolEntry *> aliveDlc;
    for (const auto &entry: pool) {
        if (entry.remaining > 0) {
            (entry.dlc ? aliveDlc : aliveBase).push_back(&entry);
        }
    }
    auto byLabel = [](const PoolEntry *a, const PoolEntry *b) { return a->label < b->label; };
    std::sort(aliveBase.begin(), aliveBase.end(), byLabel);
    std::sort(aliveDlc.begin(), aliveDlc.end(), byLabel);

    char header[96];
    if (gBossDataSet.chestTotal() > 0) {
        snprintf(header, sizeof(header), "Remaining: %d/%dB, %d/%dC", remainingTotal, gBossDataSet.total(), state.chestCount, gBossDataSet.chestTotal());
    } else {
        snprintf(header, sizeof(header), "Remaining pool: %d/%d", remainingTotal, gBossDataSet.total());
    }
    if (!ImGui::CollapsingHeader(header)) {
        return;
    }
    auto renderEntries = [](const std::vector<const PoolEntry *> &entries) {
        for (const auto *entry: entries) {
            if (entry->total == 1) {
                ImGui::BulletText("%s", entry->label.c_str());
            } else {
                ImGui::BulletText("%s (x%d remaining of %d in run)", entry->label.c_str(), entry->remaining, entry->total);
            }
        }
    };
    if (!aliveDlc.empty()) {
        if (ImGui::TreeNode("##pool_base", "Base game (%d remaining)", static_cast<int>(aliveBase.size()))) {
            renderEntries(aliveBase);
            ImGui::TreePop();
        }
        if (ImGui::TreeNode("##pool_dlc", "Shadow of the Erdtree (%d remaining)", static_cast<int>(aliveDlc.size()))) {
            renderEntries(aliveDlc);
            ImGui::TreePop();
        }
    } else {
        renderEntries(aliveBase);
    }
}

void Renderer::renderRevivePopup() {
    if (!allowRevive_)
        return;
    if (ImGui::BeginPopupModal("##bosses_revive_confirm", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize)) {
        const auto &bosses = gBossDataSet.bosses();
        if (popupBossIndex_ < 0 || static_cast<size_t>(popupBossIndex_) >= bosses.size()) {
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            return;
        }
        ImGui::Text(chinese_ ? "复活 %s？" : "Revive %s?", bosses[popupBossIndex_].boss.c_str());
        ImGui::TextUnformatted(chinese_ ? "复活后请传送或重新加载场地。" : "Travel or reload the area after reviving.");
        switch (bosses[popupBossIndex_].flagId) {
            case 31000800:
                ImGui::TextUnformatted(chinese_ ? "帕奇会返回蒙流洞窟，重置求饶与所在位置进度。" : "Patches returns to Murkwater; his surrender and quest location are reset.");
                break;
            case 1252380800:
            case 1051360800:
                ImGui::TextUnformatted(chinese_ ? "会切换红狮子城的祭典与双人战共用场地。" : "This switches Redmane Castle's shared festival/duo arena.");
                break;
            case 12030850:
                ImGui::TextUnformatted(chinese_ ? "重新加载后会进入弗尔桑克斯的梦境。" : "Reloading enters Fortissax's dream.");
                break;
            case 2049440800:
                ImGui::TextUnformatted(chinese_ ? "重新加载后会进入丹恩的对战场地。" : "Reloading enters Dane's duel.");
                break;
        }
        if (ImGui::Button(chinese_ ? "复活" : "Yes!")) {
            if (gBossDataSet.revive(popupBossIndex_)) {
                ImGui::CloseCurrentPopup();
                popupBossIndex_ = -1;
            } else {
                reviveFailed_ = true;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button(chinese_ ? "取消" : "NO!")) {
            ImGui::CloseCurrentPopup();
            popupBossIndex_ = -1;
        }
        if (reviveFailed_) {
            ImGui::TextUnformatted(chinese_ ? "复活失败，未修改 flag。请查看控制台，重新加载场地后重试。"
                                            : "Revival failed; no flags changed. Check the console, reload the area, and retry.");
        }
        ImGui::EndPopup();
    }
}

bool Renderer::render() {
    auto toggleFullModeKey = gBossDataSet.toggleFullModeKey();
    if (toggleFullModeKey != 0 && api->inputIsKeyPressed(toggleFullModeKey)) {
        showFull_ = !showFull_;
    }

    // Take a thread-safe snapshot of all mutable state (single mutex acquisition)
    gBossDataSet.fillRenderState(renderState_);
    kills_ = renderState_.count;
    total_ = gBossDataSet.total();
    deaths_ = renderState_.deaths;
    chests_ = renderState_.chestCount;
    chestTotal_ = renderState_.chestTotal;
    chestPb_ = renderState_.chestBest;
    if (renderState_.challengeMode) {
        pb_ = renderState_.challengeBest;
        tries_ = renderState_.challengeTries;
    }
    igt_ = std::chrono::milliseconds(renderState_.inGameTime);

    auto *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(calculatePos(vp->Size.x, posX_), calculatePos(vp->Size.y, posY_)), ImGuiCond_Always, ImVec2(posX_ >= 0 ? 0.f : 1.f, posY_ >= 0 ? 0.f : 1.f));
    ImGui::SetNextWindowFocus();

    if (showFull_) {
        renderFull(renderState_);
    } else {
        renderMini(renderState_);
    }
    ImGui::End();
    renderKillNotifications(renderState_);
    return showFull_;
}

void Renderer::renderKillNotifications(const RenderState &state) {
    if (state.notifications.empty()) {
        return;
    }
    auto *vp = ImGui::GetMainViewport();
    float y = vp->Size.y * 0.12f;
    for (const auto &note: state.notifications) {
        float age = std::chrono::duration<float>(std::chrono::steady_clock::now() - note.time).count();
        if (age >= kKillNotificationMaxAgeSeconds) {
            continue;
        }
        // Steady for most of the lifetime, fade out over the last 2 seconds.
        float alpha = std::clamp((kKillNotificationMaxAgeSeconds - age) / 2.f, 0.f, 1.f);
        // Prefer the placed enemy's name (randomizer mode); fall back to the vanilla boss.
        const std::string &name = note.placed.empty() ? note.boss : note.placed;
        std::string text = note.place.empty() ? fmt::format("Boss defeated: {}", name)
                                              : fmt::format("Boss defeated: {} ({})", name, note.place);
        ImGui::SetNextWindowPos(ImVec2(vp->Size.x / 2.0f, y), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
        ImGui::SetNextWindowBgAlpha(0.6f * alpha);
        if (ImGui::Begin("##boss_kill_toast", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) {
            ImGui::TextColored(ImVec4(1.f, 0.9f, 0.6f, alpha), "%s", text.c_str());
        }
        ImGui::End();
        y += ImGui::GetFrameHeightWithSpacing() + 6.f;
    }
}

} // namespace er::bosses
