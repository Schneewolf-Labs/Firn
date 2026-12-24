#pragma once
#include <cstdint>
#include <deque>
#include <string>

#include "imgui.h"
#include "UiSnapshot.h"

struct App;
struct SDL_Window;

// Scripted driving over a Unix socket (FIRN_DRIVE=<socket path>): synthetic
// ImGui mouse and keyboard events for a virtual cursor, framebuffer
// screenshots, and state queries. The system pointer is never moved.
// FIRN_SHARED_INPUT lets a person use it between scripted gestures.
// Each command is acknowledged with "ok ...\n" once its frames
// have run, so clients never guess at timing. See scripts/drive.py.
// On Windows FIRN_DRIVE names an address file for a loopback TCP port
// instead (DriveAddress.h); the protocol is the same once connected.
class Driver {
public:
    ~Driver();
    bool start(const std::string& socket_path);
    bool active() const { return listen_fd_ >= 0; }
    bool blocks_pointer() const { return active() && (!shared_input || !steps_.empty() || held_buttons_); }
    void resume_pointer() { cursor_valid_ = false; }
    bool shared_input = false;
    // Call between ImGui_ImplSDL2_NewFrame() and ImGui::NewFrame().
    void before_frame(App& app, SDL_Window* window);
    // Call after ImGui::Render() and the GL draw, before the swap.
    void after_render(App& app);
    // Draws the virtual cursor; call inside the frame.
    void draw_cursor();

private:
    struct Step {
        enum Kind { MousePos, MouseDown, MouseUp, KeyDown, KeyUp, Chars, Wheel, Wait, Shot, Tool, Ack, Layer, Quit, Set, Save, Open, Adjust, Do, Profile, Drop, DblWindow, Inspect, Locate, Verify, Result } kind = MousePos;
        Step() = default;
        Step(Kind k) : kind(k) {}   // NOLINT: implicit on purpose, steps_.push_back({Step::Ack})
        float x = 0, y = 0;
        int button = 0;
        ImGuiKey key = ImGuiKey_None;
        std::string text;
        int frames = 0;
        double seconds = 0;      // Wait: minimum wall time as well (double-click separation).
                                 // DblWindow: the double-click time to impose, 0 to restore.
        double deadline = 0;
    };
    void poll_socket();
    void drop_client();
    bool parse_line(const std::string& line, App& app);
    void queue_window_action(const std::string& name, const firn::json::Value& params, App& app);
    void finish_inspection();
    firn::json::Value window_info() const;
    void ack(const std::string& payload);
    std::string state_text(App& app) const;
    std::string state_json(App& app) const;   // the same facts, for clients that parse JSON
    bool state_json_ = false;
    float dbl_time_ = 0.0f;   // io.MouseDoubleClickTime as it was before DblWindow widened it
    ImVec2 image_to_window(const App& app, float x, float y) const;

    SDL_Window* window_ = nullptr;
    // File descriptors, or Winsock SOCKETs (whose INVALID_SOCKET is also -1 here).
    std::intptr_t listen_fd_ = -1, client_fd_ = -1;
    std::string address_path_;   // Windows: the address file this instance wrote
    std::string token_;          // Windows: what a client must send first
#ifdef _WIN32
    bool authed_ = true;
#endif
    std::string inbuf_;
    std::deque<Step> steps_;
    bool cursor_valid_ = false;
    unsigned held_buttons_ = 0;
    float cx_ = 0, cy_ = 0;
    std::string pending_shot_;
    UiSnapshot ui_;
    bool inspecting_ = false;
    std::string target_window_;
    ImGuiID target_id_ = 0;
    bool shot_after_render_ = false;
};
