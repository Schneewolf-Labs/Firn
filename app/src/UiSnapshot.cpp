#include "UiSnapshot.h"

#include <algorithm>
#include <cctype>
#include "imgui_internal.h"

using firn::json::Value;

namespace {
std::string visible_label(const char* label) {
    return {label, ImGui::FindRenderedTextEnd(label)};
}

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string window_name(ImGuiWindow* window) {
    const std::string name = window->RootWindow->Name;
    if (name == "##toolbar") return "Toolbar";
    if (name == "##MainMenuBar") return "Menu bar";
    if (name.starts_with("##Menu")) return "Menu";
    if (name.starts_with("##Popup")) return "Popup";
    if (name.starts_with("##Combo")) return "Combo";
    return visible_label(name.c_str());
}
}  // namespace

// ImGui calls ItemAdd before clipping, then ItemInfo with the label and
// semantic flags. Some widgets (menus, numeric inputs) report twice.
void ImGuiTestEngineHook_ItemAdd(ImGuiContext* ctx, ImGuiID id, const ImRect& bounds,
                                 const ImGuiLastItemData* data) {
    auto* ui = static_cast<UiSnapshot*>(ctx->TestEngine);
    ImGuiWindow* window = ctx->CurrentWindow;
    if (!ui || !data || !window || window->Hidden || window->SkipItems) return;
    ImRect rect = bounds;
    rect.ClipWith(window->ClipRect);
    rect.ClipWith(ctx->Viewports[0]->GetMainRect());
    if (rect.GetWidth() < 1 || rect.GetHeight() < 1) return;
    ui->items.push_back({id, window, rect.Min, rect.Max, !(data->ItemFlags & ImGuiItemFlags_Disabled),
                         0, {}, window_name(window)});
}

void ImGuiTestEngineHook_ItemInfo(ImGuiContext* ctx, ImGuiID id, const char* label, ImGuiItemStatusFlags flags) {
    auto* ui = static_cast<UiSnapshot*>(ctx->TestEngine);
    if (!ui || !label) return;
    for (auto it = ui->items.rbegin(); it != ui->items.rend(); ++it) {
        if (it->id != id || it->owner != ctx->CurrentWindow) continue;
        it->label = visible_label(label);
        it->flags |= flags;
        return;
    }
}

void ImGuiTestEngineHook_Log(ImGuiContext*, const char*, ...) {}
const char* ImGuiTestEngine_FindItemDebugLabel(ImGuiContext*, ImGuiID) { return nullptr; }

void label_last_control(const char* label) {
    ImGuiContext& g = *ImGui::GetCurrentContext();
    IMGUI_TEST_ENGINE_ITEM_INFO(g.LastItemData.ID, label, g.LastItemData.StatusFlags);
}

void label_control(ImGuiID id, const char* label) {
    ImGuiContext& g = *ImGui::GetCurrentContext();
    IMGUI_TEST_ENGINE_ITEM_INFO(id, label, ImGuiItemStatusFlags_None);
}

void UiSnapshot::begin() {
    items.clear();
    ImGuiContext& g = *ImGui::GetCurrentContext();
    g.TestEngine = this;
    g.TestEngineHookItems = true;
}

void UiSnapshot::finish() {
    ImGuiContext& g = *ImGui::GetCurrentContext();
    g.TestEngineHookItems = false;
    g.TestEngine = nullptr;
    // Check the final stacking order, including floating windows, dock tabs
    // and modal popups. A control behind a dialog must never be a target.
    std::erase_if(items, [](const Item& item) {
        if (item.label.empty() || item.owner->Hidden || !ImGui::IsWindowContentHoverable(item.owner)) return true;
        ImGuiWindow* hovered = nullptr;
        ImGui::FindHoveredWindowEx(item.center(), true, &hovered, nullptr);
        return hovered != item.owner;
    });
}

Value UiSnapshot::describe(const std::string& query) const {
    Value list = Value::array();
    const std::string filter = lower(query);
    for (const auto& item : items) {
        if (!filter.empty() && lower(item.label).find(filter) == std::string::npos) continue;
        Value row = Value::object(), rect = Value::array();
        row.set("window", Value::string(item.window));
        row.set("label", Value::string(item.label));
        row.set("enabled", Value::boolean(item.enabled));
        for (float v : {item.lo.x, item.lo.y, item.hi.x, item.hi.y}) rect.push(Value::number(v));
        row.set("bounds", std::move(rect));
        if (item.flags & ImGuiItemStatusFlags_Checkable)
            row.set("checked", Value::boolean(item.flags & ImGuiItemStatusFlags_Checked));
        if (item.flags & ImGuiItemStatusFlags_Openable)
            row.set("open", Value::boolean(item.flags & ImGuiItemStatusFlags_Opened));
        if (item.flags & ImGuiItemStatusFlags_Inputable) row.set("input", Value::boolean(true));
        list.push(std::move(row));
    }
    return list;
}

const UiSnapshot::Item* UiSnapshot::target(const std::string& label, const std::string& window,
                                            std::string& error) const {
    const Item* match = nullptr;
    for (const auto& item : items) {
        if (item.label != label || (!window.empty() && item.window != window)) continue;
        if (match) {
            error = "ambiguous control, check app.ui and specify a window";
            return nullptr;
        }
        match = &item;
    }
    if (!match) error = "no visible control with that label, check app.ui";
    else if (!match->enabled) error = "control is disabled";
    else return match;
    return nullptr;
}
