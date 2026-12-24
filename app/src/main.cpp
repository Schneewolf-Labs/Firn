// Firn: SDL2 + OpenGL3 + Dear ImGui (docking) bootstrap.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>

#include <SDL.h>
#include <SDL_opengl.h>
#ifdef _WIN32
#include <windows.h>  // SDL_opengl.h needs it first on Windows; NOMINMAX is set project-wide
#include <SDL_syswm.h>
#endif

#include "App.h"
#include "Drive.h"
#include "NativeMenu.h"
#include "NativePointer.h"
#include "ui/ImGuiMenuBuilder.h"
#include "Tablet.h"
#include "Config.h"
#include "firn/io.h"
#include "imgui.h"
#include "imgui_impl_opengl3.h"
#include "imgui_internal.h"  // DockBuilder
#include "imgui_impl_sdl2.h"

// Set in one place so the About box, window title, and docs stay in sync.
static const char* kAppTitle = "Firn";

#ifdef _WIN32
static float window_ui_scale(SDL_Window* window) {
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    // Resolve dynamically to retain the SDL fallback on older Windows.
    using GetDpi = UINT (WINAPI*)(HWND);
    static const auto get_dpi = reinterpret_cast<GetDpi>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
    if (get_dpi && SDL_GetWindowWMInfo(window, &info)) {
        const UINT dpi = get_dpi(info.info.win.window);
        if (dpi) return static_cast<float>(dpi) / 96.0f;
    }
    float dpi = 96.0f;
    return SDL_GetDisplayDPI(SDL_GetWindowDisplayIndex(window), &dpi, nullptr, nullptr) == 0 ? dpi / 96.0f : 1.0f;
}
#endif

static void update_pixel_density(App& app, SDL_Window* window) {
    int ww = 0, wh = 0, dw = 0, dh = 0;
    SDL_GetWindowSize(window, &ww, &wh);
    SDL_GL_GetDrawableSize(window, &dw, &dh);
    if (ww <= 0 || dw <= 0) return;
    const float density = static_cast<float>(dw) / static_cast<float>(ww);
    if (std::abs(app.font_density - density) > 0.01f) {
        app.font_density = density;
        app.font_pending = true;
    }
}

// Default workspace, applied only when no imgui.ini layout exists:
//   Tools strip | Tool Options across the top, Image center | Materials/Overview
//   over Layers/History on the right.
static bool build_default_layout(App& app, ImGuiID dockspace_id) {
    ImGuiDockNode* node = ImGui::DockBuilderGetNode(dockspace_id);
    if (node && !node->IsLeafNode()) return false;  // preserve the saved layout and selected tab

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::DockBuilderRemoveNode(dockspace_id);
    ImGui::DockBuilderAddNode(dockspace_id, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodePos(dockspace_id, ImVec2(vp->WorkPos.x, vp->WorkPos.y + app.toolbar_height));
    ImGui::DockBuilderSetNodeSize(dockspace_id, ImVec2(vp->WorkSize.x, vp->WorkSize.y - app.toolbar_height - app.status_height));

    ImGuiID center = dockspace_id;
    const float left_ratio = std::clamp(250.0f * app.ui_scale / vp->WorkSize.x, 0.18f, 0.28f);
    const float right_ratio = std::clamp(260.0f * app.ui_scale / (vp->WorkSize.x * (1 - left_ratio)), 0.22f, 0.36f);
    ImGuiID left = ImGui::DockBuilderSplitNode(center, ImGuiDir_Left, left_ratio, nullptr, &center);
    ImGuiID right = ImGui::DockBuilderSplitNode(center, ImGuiDir_Right, right_ratio, nullptr, &center);
    ImGuiID top = ImGui::DockBuilderSplitNode(center, ImGuiDir_Up, 0.07f, nullptr, &center);
    ImGuiID right_bottom = 0;
    ImGuiID right_top = ImGui::DockBuilderSplitNode(right, ImGuiDir_Up, 0.57f, nullptr, &right_bottom);

    ImGui::DockBuilderDockWindow("Tools", left);
    ImGui::DockBuilderDockWindow("Tool Options", top);
    ImGui::DockBuilderDockWindow("Image", center);
    ImGui::DockBuilderDockWindow("Materials", right_top);
    ImGui::DockBuilderDockWindow("Overview", right_top);
    ImGui::DockBuilderDockWindow("Generate", right_top);
    ImGui::DockBuilderDockWindow("Layers", right_bottom);
    ImGui::DockBuilderDockWindow("History", right_bottom);
    ImGui::DockBuilderFinish(dockspace_id);
    return true;
}

// A palette added after a workspace was saved has no entry in the layout and
// would arrive floating over the picture, which reads as a stray window
// rather than as part of the program. It is docked alongside a palette that
// is already there, once, the first time it is seen.
static void dock_new_palette(const char* window, const char* beside) {
    ImGuiWindow* w = ImGui::FindWindowByName(window);
    ImGuiWindow* n = ImGui::FindWindowByName(beside);
    if (!w || !n || w->DockId != 0 || n->DockId == 0) return;
    ImGui::DockBuilderDockWindow(window, n->DockId);
    ImGui::DockBuilderFinish(n->DockId);
}

// The icon is embedded at build time from assets/icon-128.png (see
// app/CMakeLists.txt); Windows builds also carry it as an exe resource.
extern const unsigned char kFirnIconPng[];
extern const size_t kFirnIconPng_size;

static void set_window_icon(SDL_Window* window) {
    std::string err;
    auto icon = firn::io::load_memory(kFirnIconPng, kFirnIconPng_size, &err);
    if (!icon) { std::fprintf(stderr, "window icon: %s\n", err.c_str()); return; }
    SDL_Surface* s = SDL_CreateRGBSurfaceWithFormatFrom(icon->data(), icon->width(), icon->height(), 32, icon->width() * 4, SDL_PIXELFORMAT_RGBA32);
    if (!s) return;
    SDL_SetWindowIcon(window, s);
    SDL_FreeSurface(s);
}

int main(int argc, char** argv) {
#ifdef SDL_MAIN_HANDLED
    SDL_SetMainReady();
#endif
    // Leave SIGINT/SIGTERM to the OS: SDL would otherwise convert them into a
    // quit request, and a modified document would sit on the unsaved-changes
    // prompt instead of the process ending.
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
#ifdef _WIN32
    // Keep SDL/input/ImGui coordinates in physical pixels. Windows must not
    // bitmap-stretch the framebuffer; Firn scales and rasterizes its own UI.
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_SCALING, "0");
#endif
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) {
        std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }

    // macOS never grants a 3.0 core context: it silently promotes the request
    // to its highest core profile (3.2+), which only accepts GLSL 150, so
    // asking for 130 there fails shader compilation at startup.
#ifdef __APPLE__
    const char* glsl_version = "#version 150";
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
#else
    const char* glsl_version = "#version 130";
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, 0);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
#endif
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
    // Ask for eight bits a channel. These are minimums, and SDL's defaults
    // are 3/3/2, which most drivers quietly exceed but a software renderer
    // does not: the Windows CI runner was handing back a four-bit visual, so
    // every colour came out quantised (32 became 34, 64 became 68). An image
    // editor cannot be left to the driver's taste here.
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);

    auto flags = (SDL_WindowFlags)(SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    // Window size is overridable for driving the app from scripts/screenshots.
    Config boot;
    boot.load();
    int win_w = boot.window_w, win_h = boot.window_h;
    if (const char* e = std::getenv("FIRN_WINDOW")) std::sscanf(e, "%dx%d", &win_w, &win_h);
    SDL_Window* window = SDL_CreateWindow(kAppTitle, SDL_WINDOWPOS_CENTERED,
                                          SDL_WINDOWPOS_CENTERED, win_w, win_h, flags);
    if (!window) {
        std::fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError());
        return 1;
    }
    set_window_icon(window);
    SDL_EventState(SDL_DROPFILE, SDL_ENABLE);
    SDL_GLContext gl_context = SDL_GL_CreateContext(window);
    if (!gl_context || SDL_GL_MakeCurrent(window, gl_context) != 0) {
        std::fprintf(stderr, "OpenGL context: %s\n", SDL_GetError());
        if (gl_context) SDL_GL_DeleteContext(gl_context);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    SDL_GL_SetSwapInterval(1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    const std::string ini_path = Config::layout_path();
    io.IniFilename = ini_path.c_str();
    ImGui::StyleColorsDark();

    if (!ImGui_ImplSDL2_InitForOpenGL(window, gl_context) || !ImGui_ImplOpenGL3_Init(glsl_version)) {
        std::fprintf(stderr, "Unable to initialize the UI renderer\n");
        return 1;
    }

    App app;
    // Pixel density (the drawable/window ratio: Retina, Wayland buffer scale)
    // sharpens font rendering but never changes logical sizes on its own —
    // a real macOS or Wayland app does not get bigger UI just because the
    // display is high-density, only crisper text. Set before the UI-scale
    // block below so a font rebuild it triggers already has the right value.
    update_pixel_density(app, window);
    // UI scale: an explicit "make text and widgets bigger" desktop
    // preference, which is a different thing from pixel density above. X11
    // and Windows expose this as a DPI percentage; macOS and Wayland have no
    // such preference to read here (their buffer-scale signal is density,
    // handled above), so this stays at 1.0 there unless FIRN_UI_SCALE or
    // Preferences > UI scale asks for more.
    {
        float scale = 1.0f;
#if defined(_WIN32)
        scale = window_ui_scale(window);
#elif !defined(__APPLE__)
        const char* driver = SDL_GetCurrentVideoDriver();
        const bool x11 = driver && std::strcmp(driver, "x11") == 0;
        float ddpi = 0.0f;
        // X11 reports the monitor's physical DPI, which says nothing about the
        // desktop's scale; there the toolkit scale variables decide instead.
        if (!x11 && SDL_GetDisplayDPI(SDL_GetWindowDisplayIndex(window), &ddpi, nullptr, nullptr) == 0 && ddpi > 0.0f) scale = ddpi / 96.0f;
        if (scale <= 1.01f) {
            if (const char* e = std::getenv("GDK_SCALE")) scale = static_cast<float>(std::atof(e));
            else if (const char* q = std::getenv("QT_SCALE_FACTOR")) scale = static_cast<float>(std::atof(q));
        }
#if !defined(_WIN32)
        if (scale <= 1.01f && x11) {
            // Xft.dpi is what X11 desktops set when the user picks a scale.
            if (FILE* p = popen("xrdb -query 2>/dev/null", "r")) {
                char line[256];
                while (std::fgets(line, sizeof(line), p))
                    if (std::strncmp(line, "Xft.dpi:", 8) == 0) { const float dpi = static_cast<float>(std::atof(line + 8)); if (dpi > 0) scale = dpi / 96.0f; }
                pclose(p);
            }
        }
#endif
#endif
        if (const char* e = std::getenv("FIRN_UI_SCALE")) scale = static_cast<float>(std::atof(e));
        scale = std::round(scale * 4.0f) / 4.0f;   // quarter steps: 1, 1.25, 1.5, ...
        if (scale > 1.01f) app.set_auto_ui_scale(scale);
    }
    Driver driver;
    if (const char* sock = std::getenv("FIRN_DRIVE")) { if (!driver.start(sock)) return 1; }
    if (const char* shared = std::getenv("FIRN_SHARED_INPUT")) driver.shared_input = std::strcmp(shared, "1") == 0;
    bool first_frame = true;
    int layout_frames = 0;   // see dock_new_palette
    // What the palette pair should go back to, taken before the first frame
    // because drawing them overwrites the live value with whatever is
    // currently showing.
    const std::string wanted_palette = app.config.right_palette;
    int restore_palette = 3;   // frames over which the saved palette tab is asked for
    if (argc > 1 && std::strncmp(argv[1], "-psn_", 5) != 0) {
        if (!app.open_document(argv[1])) std::fprintf(stderr, "%s\n", app.status.c_str());
    }
    app.check_recovery();
    app.start_update_check(false);   // opt-in, at most once a day; see UpdateCheck.h
    app.autosave_last = 0.0;
    tablet::init(window);
    native_pointer::init(window);
    native_menu::init(app, window);

    using Clock = std::chrono::steady_clock;
    auto last_activity = Clock::now();
    auto handle_event = [&](const SDL_Event& event) {
        last_activity = Clock::now();
        if (event.type == SDL_MOUSEMOTION || event.type == SDL_MOUSEBUTTONDOWN ||
            event.type == SDL_MOUSEBUTTONUP || event.type == SDL_MOUSEWHEEL) {
            if (driver.blocks_pointer()) return;
            driver.resume_pointer();
        }
        if (!native_pointer::handles(event)) ImGui_ImplSDL2_ProcessEvent(&event);
        if (event.type == SDL_SYSWMEVENT) tablet::syswm(event, app.pen);
        if (event.type == SDL_QUIT) app.request_quit();
        // Files dropped onto the window open as documents (one per file).
        if (event.type == SDL_DROPFILE && event.drop.file) {
            app.open_document_async(event.drop.file);
            SDL_free(event.drop.file);
        }
        if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_CLOSE &&
            event.window.windowID == SDL_GetWindowID(window))
            app.request_quit();
    };

    while (!app.quit) {
        const auto now = Clock::now();
        if (native_pointer::has_pending()) last_activity = now;
        const bool busy = driver.active() || first_frame || restore_palette > 0 || layout_frames < 4 ||
                          app.font_pending || app.fit_requested || app.job_running() || app.update_checking ||
                          app.preview.active || app.active_button >= 0 ||
                          (app.doc && app.canvas_tex_revision != app.doc->revision()) ||
                          (now - last_activity < std::chrono::milliseconds(600));
        SDL_Event event;
        if (!busy) {
            const bool animating_marquee = app.doc && app.doc->has_selection() && app.show_marquee;
            const bool focused = (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS) != 0;
            const int wait_ms = animating_marquee ? 33 : (focused ? 50 : 100);
            if (SDL_WaitEventTimeout(&event, wait_ms)) handle_event(event);
        }
        while (SDL_PollEvent(&event)) handle_event(event);
        if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) {
            SDL_Delay(10);
            if (!driver.active()) continue;  // a minimized editor must still answer its clients
        }

        update_pixel_density(app, window);
#ifdef _WIN32
        if (!std::getenv("FIRN_UI_SCALE")) app.set_auto_ui_scale(window_ui_scale(window));
#endif
        app.apply_pending_font();
        ImGui_ImplOpenGL3_NewFrame();
        native_pointer::before_backend();
        ImGui_ImplSDL2_NewFrame();
        native_pointer::before_frame(driver.blocks_pointer());
        // Establish the dock layout before answering even the first client.
        if (driver.active() && restore_palette == 0) driver.before_frame(app, window);
        ImGui::NewFrame();

        app.handle_shortcuts();
        app.autosave_tick();
        tablet::poll(app.pen);
        app.pen_tick();
        app.sync_canvas_texture();

        // Toolbar above and status bar below the dock space.
        app.draw_toolbar();
        app.draw_status_bar();
        ImGuiViewport* vp = ImGui::GetMainViewport();
        const ImVec2 dock_pos(vp->WorkPos.x, vp->WorkPos.y + app.toolbar_height);
        const ImVec2 dock_size(vp->WorkSize.x, vp->WorkSize.y - app.toolbar_height - app.status_height);
        ImGui::SetNextWindowPos(dock_pos);
        ImGui::SetNextWindowSize(dock_size);
        ImGui::SetNextWindowViewport(vp->ID);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::Begin("##dockhost", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus | ImGuiWindowFlags_NoSavedSettings);
        ImGui::PopStyleVar(3);
        const ImGuiID dockspace_id = ImGui::GetID("MainDockSpace");
        ImGui::DockSpace(dockspace_id, ImVec2(0, 0), ImGuiDockNodeFlags_PassthruCentralNode);
        ImGui::End();
        const bool default_layout_created = first_frame && build_default_layout(app, dockspace_id);
        first_frame = false;
#ifdef __APPLE__
        native_menu::update(app);
#else
        if (ImGui::BeginMainMenuBar()) {
            ImGuiMenuBuilder menu_builder;
            app.draw_menu(menu_builder);
            ImGui::EndMainMenuBar();
            menu_builder.dispatch();
        }
#endif
        app.draw_canvas();
        app.draw_palettes();
        // A palette added since this workspace was saved joins the tabs it
        // belongs with rather than floating over the picture. It can only be
        // found once it has drawn itself, so not on the first frame.
        if (!default_layout_created && layout_frames < 4) { dock_new_palette("Generate", "Materials"); ++layout_frames; }
        // Put the right-hand palette back where it was left. A fresh
        // workspace starts on Materials; with a saved one ImGui restores the
        // dock layout but hands the tab to whichever of the pair drew last,
        // so it is asked for explicitly over the first few frames, after
        // both windows exist. Doing it once is not enough: the tab bar
        // settles over several frames.
        if (restore_palette > 0) {
            const std::string& want = default_layout_created ? std::string("Materials") : wanted_palette;
            if (!want.empty()) ImGui::SetWindowFocus(want.c_str());
            --restore_palette;
        }
        app.draw_dialogs();
        if (app.show_imgui_demo) ImGui::ShowDemoWindow(&app.show_imgui_demo);
        if (driver.active()) driver.draw_cursor();

        ImGui::Render();
        // The drawable's pixel size, not io.DisplaySize (logical points): on a
        // Retina/HiDPI display they differ, and ImGui_ImplOpenGL3_RenderDrawData
        // restores GL_VIEWPORT to whatever this was set to before it runs.
        int fb_w = 1, fb_h = 1;
        SDL_GL_GetDrawableSize(window, &fb_w, &fb_h);
        glViewport(0, 0, fb_w, fb_h);
        glClearColor(0.16f, 0.16f, 0.16f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        if (driver.active()) driver.after_render(app);
        SDL_GL_SwapWindow(window);
    }

    if (!std::getenv("FIRN_WINDOW")) SDL_GetWindowSize(window, &app.config.window_w, &app.config.window_h);
    app.config.show_rulers = app.show_rulers;
    app.config.show_grid = app.show_grid;
    app.config.grid_spacing = app.grid_spacing;
    app.config.jpeg_quality = app.jpeg_quality;
    app.config.save();
    if (app.canvas_tex) glDeleteTextures(1, &app.canvas_tex);
    if (app.about_tex) glDeleteTextures(1, &app.about_tex);
    if (app.overlay_tex) glDeleteTextures(1, &app.overlay_tex);
    native_pointer::shutdown();
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();
    SDL_GL_DeleteContext(gl_context);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
