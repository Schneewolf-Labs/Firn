// Ctrl+K: type a few letters of a menu command or tool and press Return.
// The list comes from walking the real menu tree through
// CollectorMenuBuilder, so it cannot fall behind what the menus offer.
#include <algorithm>
#include <cctype>
#include <cstring>

#include "App.h"
#include "UiSnapshot.h"
#include "imgui.h"
#include "ui/CollectorMenuBuilder.h"
#include "ui/PaletteState.h"
#include "ui/Shortcut.h"

using namespace firn;

namespace {

// Subsequence matching with a score: letters in order, rewarding matches
// that start a word and runs that stay together, so "mosgl" finds
// "Mosaic - Glass" and "nwl" finds "New Raster Layer". Returns false when
// the needle is not a subsequence at all.
bool fuzzy(const std::string& haystack, const std::string& needle, int* score) {
    if (needle.empty()) { *score = 0; return true; }
    int s = 0, run = 0;
    size_t h = 0;
    for (size_t n = 0; n < needle.size(); ++n) {
        const char want = static_cast<char>(std::tolower(static_cast<unsigned char>(needle[n])));
        bool found = false;
        while (h < haystack.size()) {
            const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(haystack[h])));
            if (c == want) {
                const bool word_start = h == 0 || haystack[h - 1] == ' ' || haystack[h - 1] == '>' || haystack[h - 1] == '-';
                s += word_start ? 12 : 3;
                run = run ? run + 1 : 1;
                s += run * 2;
                ++h;
                found = true;
                break;
            }
            run = 0;
            ++h;
        }
        if (!found) return false;
    }
    // An exact leaf wins even if characters earlier in the menu path
    // would pull a fuzzy match away from the tool or command itself.
    const size_t last = haystack.rfind(" > ");
    const size_t leaf = last == std::string::npos ? 0 : last + 3;
    if (haystack.size() - leaf >= needle.size() &&
        std::equal(needle.begin(), needle.end(), haystack.begin() + leaf,
                   [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); })) {
        s += haystack.size() - leaf == needle.size() ? 120 : 55;
    }
    // A short path that matched is usually the one meant.
    s -= static_cast<int>(haystack.size()) / 8;
    *score = s;
    return true;
}

}  // namespace

void App::open_command_palette() {
    palette_state->cmd_query[0] = 0;
    palette_state->cmd_selected = 0;
    show_command_palette = true;
}

void App::draw_command_palette() {
    if (show_command_palette) {
        // Collect on the way in: the menu predicates read the document, so
        // what is enabled reflects the moment the palette was opened.
        CollectorMenuBuilder collector;
        draw_menu(collector);
        palette_state->cmd_entries.clear();
        for (CollectorMenuBuilder::Entry& e : collector.entries)
            palette_state->cmd_entries.push_back({e.path, e.shortcut, e.enabled, std::move(e.action)});
        for (size_t i = 0; i < tools.size(); ++i) {
            const auto& t = *tools[i];
            palette_state->cmd_entries.push_back({std::string("Tools > ") + t.name(), t.shortcut() ? t.shortcut() : "",
                                                   true, [this, i] { select_tool(static_cast<int>(i)); }});
        }
        ImGui::OpenPopup("Command Palette");
        show_command_palette = false;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.22f), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(std::max(1.0f, std::min(620 * ui_scale, vp->WorkSize.x - 24)), 0), ImGuiCond_Always);
    if (!ImGui::BeginPopup("Command Palette", ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) return;

    ImGui::SetNextItemWidth(-FLT_MIN);
    const bool appearing = ImGui::IsWindowAppearing();
    if (appearing) ImGui::SetKeyboardFocusHere();
    const bool submitted = ImGui::InputTextWithHint("##cmd", "Search commands and tools...", palette_state->cmd_query,
                                                    sizeof palette_state->cmd_query, ImGuiInputTextFlags_EnterReturnsTrue);

    label_last_control("Search commands and tools");
    const bool changed = appearing || ImGui::IsItemEdited();
    if (changed) palette_state->cmd_selected = 0;

    // Rank what matches. Disabled entries stay in the list, greyed, so a
    // search never silently comes up empty because of the current selection.
    struct Hit { int score; size_t index; };
    std::vector<Hit> hits;
    const std::string query = palette_state->cmd_query;
    for (size_t i = 0; i < palette_state->cmd_entries.size(); ++i) {
        int score = 0;
        if (!fuzzy(palette_state->cmd_entries[i].path, query, &score)) continue;
        if (!palette_state->cmd_entries[i].enabled) score -= 40;
        hits.push_back({score, i});
    }
    std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.score > b.score; });
    if (hits.size() > 60) hits.resize(60);

    int& selected = palette_state->cmd_selected;
    const int last = static_cast<int>(hits.size()) - 1;
    const bool down = ImGui::IsKeyPressed(ImGuiKey_DownArrow, true);
    const bool up = ImGui::IsKeyPressed(ImGuiKey_UpArrow, true);
    selected = std::clamp(selected, 0, std::max(0, last));
    if (!hits.empty() && down) selected = selected == last ? 0 : selected + 1;
    if (!hits.empty() && up) selected = selected == 0 ? last : selected - 1;

    std::function<void()> run_now;
    const float rows = static_cast<float>(std::max<size_t>(2, hits.size()));
    const float list_height = std::min({320 * ui_scale, vp->WorkSize.y * 0.48f, rows * ImGui::GetFrameHeightWithSpacing()});
    ImGui::BeginChild("##cmdlist", ImVec2(0, list_height), false);
    if (changed) ImGui::SetScrollY(0);
    if (hits.empty()) ImGui::TextWrapped("No matches. Try a tool name like Crop or a command like Resize.");
    for (size_t k = 0; k < hits.size(); ++k) {
        const auto& e = palette_state->cmd_entries[hits[k].index];
        ImGui::PushID(static_cast<int>(hits[k].index));
        const bool current = static_cast<int>(k) == selected;
        ImGui::BeginDisabled(!e.enabled);
        if (ImGui::Selectable(e.path.c_str(), current, ImGuiSelectableFlags_NoAutoClosePopups,
                              ImVec2(0, ImGui::GetFrameHeight()))) run_now = e.action;
        if (current && (down || up)) ImGui::SetScrollHereY(0.5f);
        const char* hint = e.enabled ? SC(e.shortcut.c_str()) : "Unavailable";
        const float w = ImGui::CalcTextSize(hint).x;
        const float right = ImGui::GetItemRectMax().x - 8 * ui_scale;
        if (*hint && right - w > ImGui::GetItemRectMin().x + ImGui::CalcTextSize(e.path.c_str()).x + 12)
            ImGui::GetWindowDrawList()->AddText(ImVec2(right - w, ImGui::GetItemRectMin().y + ImGui::GetStyle().ItemSpacing.y / 2),
                                               ImGui::GetColorU32(ImGuiCol_Text, 0.75f), hint);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) &&
            ImGui::CalcTextSize(e.path.c_str()).x > ImGui::GetItemRectSize().x)
            ImGui::SetTooltip("%s", e.path.c_str());
        ImGui::EndDisabled();
        ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::Separator();
    ImGui::TextDisabled("Up / Down   Navigate      Enter   Run      Esc   Close");

    if (submitted && !hits.empty()) {
        const auto& e = palette_state->cmd_entries[hits[static_cast<size_t>(palette_state->cmd_selected)].index];
        if (e.enabled) run_now = e.action;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup();
    if (run_now) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        // After the popup is closed: an action may open another modal, close
        // the document or replace the layer stack.
        run_now();
        return;
    }
    ImGui::EndPopup();
}
