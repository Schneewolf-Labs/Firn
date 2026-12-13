#pragma once

#include <string>
#include <vector>
#include "imgui.h"
#include "firn/json.h"

struct ImGuiWindow;

// Only one frame is instrumented per request. No text buffers or widget
// values are read. Custom-drawn controls can supply a human-readable label.
void label_last_control(const char* label);
void label_control(ImGuiID id, const char* label);

struct UiSnapshot {
    struct Item {
        ImGuiID id;
        ImGuiWindow* owner;
        ImVec2 lo, hi;
        bool enabled;
        int flags = 0;
        std::string label, window;
        ImVec2 center() const { return {(lo.x + hi.x) / 2, (lo.y + hi.y) / 2}; }
    };
    std::vector<Item> items;
    void begin();
    void finish();
    firn::json::Value describe(const std::string& query) const;
    const Item* target(const std::string& label, const std::string& window, std::string& error) const;
};
