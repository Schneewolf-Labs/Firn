#pragma once
struct SDL_Window;
union SDL_Event;
namespace native_pointer {
struct Gestures {
    float magnify_factor = 1.0f;
    float magnify_x = 0.0f, magnify_y = 0.0f;
    bool has_precise_scroll = false;
    float scroll_dx = 0.0f, scroll_dy = 0.0f;
};
#ifdef __APPLE__
void init(SDL_Window* window);
bool handles(const SDL_Event& event);
bool has_pending();
const Gestures& gestures();
void before_backend();
void before_frame(bool scripted);
void shutdown();
#else
inline void init(SDL_Window*) {}
inline bool handles(const SDL_Event&) { return false; }
inline bool has_pending() { return false; }
inline const Gestures& gestures() { static const Gestures empty{}; return empty; }
inline void before_backend() {}
inline void before_frame(bool) {}
inline void shutdown() {}
#endif
}
