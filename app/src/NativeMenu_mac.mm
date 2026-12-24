// The real macOS menu bar. Built from App::draw_menu through NativeMenuBuilder,
// which reconciles a persistent NSMenu tree by position against what that one
// shared function body describes (the same body the in-window ImGui menu draws
// from on every other platform, see ui/MenuBuilder.h) rather than duplicating
// the ~200-item tree by hand.
//
// Each NSMenuItem caches its last-applied state in FirnMenuAction so steady-
// state frames allocate no Objective-C objects and perform no AppKit menu-bar
// mutations unless an item actually changed.
#include "NativeMenu.h"

#import <Cocoa/Cocoa.h>
#include <SDL.h>
#include <SDL_syswm.h>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "App.h"
#include "ui/MenuBuilder.h"

// Carries a std::function across into Cocoa's target-action dispatch and caches
// the last-applied item properties so unchanged frames avoid AppKit setter churn.
@interface FirnMenuAction : NSObject
@property(nonatomic) std::function<void()> fn;
@property(nonatomic) std::string title;
@property(nonatomic) std::string shortcut;
@property(nonatomic) std::string tooltip;
@property(nonatomic) bool enabled;
@property(nonatomic) bool selected;
@property(nonatomic) bool shortcutsBlocked;
@property(nonatomic) int kind;  // 0 = uninitialized, 1 = action, 2 = submenu, 3 = text
@end
@implementation FirnMenuAction
@end

@interface FirnMenuDispatcher : NSObject
- (void)fire:(NSMenuItem*)sender;
@end
@implementation FirnMenuDispatcher
- (void)fire:(NSMenuItem*)sender {
    if (FirnMenuAction* a = sender.representedObject)
        if (a.fn) a.fn();
}
@end

namespace {

FirnMenuDispatcher* g_dispatcher = nil;
__weak NSWindow* g_window = nil;
int g_last_modified = -1;
std::string g_last_doc_path;

FirnMenuAction* state_for(NSMenuItem* item) {
    id obj = item.representedObject;
    if ([obj isKindOfClass:[FirnMenuAction class]]) return static_cast<FirnMenuAction*>(obj);
    FirnMenuAction* a = [[FirnMenuAction alloc] init];
    item.representedObject = a;
    return a;
}

void set_action(NSMenuItem* item, std::function<void()> action) {
    FirnMenuAction* a = state_for(item);
    a.fn = std::move(action);
    if (item.target != g_dispatcher) item.target = g_dispatcher;
    if (item.action != @selector(fire:)) item.action = @selector(fire:);
}

// Only "Ctrl+..." shortcuts (the app's Cmd-accepting accelerators, see
// App::handle_shortcuts) become real key equivalents. Bare shortcuts like
// "+"/"-"/"Delete"/"Shift+I" stay off the native menu: Cocoa would intercept
// them globally, including while a text field has focus, where the app's
// own ImGui-level handling already correctly defers to io.WantTextInput.
void apply_shortcut(NSMenuItem* item, const char* shortcut, bool blocked) {
    if (!shortcut || !std::strstr(shortcut, "Ctrl") || blocked) {
        if (item.keyEquivalent.length != 0) item.keyEquivalent = @"";
        if (item.keyEquivalentModifierMask != 0) item.keyEquivalentModifierMask = 0;
        return;
    }
    NSEventModifierFlags mods = 0;
    std::string key;
    const std::string s(shortcut);
    for (size_t pos = 0; pos <= s.size();) {
        const size_t plus = s.find('+', pos);
        const std::string tok = s.substr(pos, plus == std::string::npos ? std::string::npos : plus - pos);
        if (tok == "Ctrl") mods |= NSEventModifierFlagCommand;
        else if (tok == "Shift") mods |= NSEventModifierFlagShift;
        else if (tok == "Alt") mods |= NSEventModifierFlagOption;
        else key = tok;
        if (plus == std::string::npos) break;
        pos = plus + 1;
    }
    NSString* ke = key.size() == 1
                       ? [NSString stringWithFormat:@"%c", static_cast<char>(std::tolower(static_cast<unsigned char>(key[0])))]
                       : @"";
    if (![item.keyEquivalent isEqualToString:ke]) item.keyEquivalent = ke;
    if (item.keyEquivalentModifierMask != mods) item.keyEquivalentModifierMask = mods;
}

void sync_window_state(App& app) {
    NSWindow* win = g_window;
    if (!win) return;
    const int mod = app.modified() ? 1 : 0;
    if (mod != g_last_modified) {
        win.documentEdited = mod != 0;
        g_last_modified = mod;
    }
    if (app.doc_path != g_last_doc_path) {
        g_last_doc_path = app.doc_path;
        std::error_code ec;
        if (!g_last_doc_path.empty() && std::filesystem::exists(g_last_doc_path, ec)) {
            win.representedURL = [NSURL fileURLWithPath:@(g_last_doc_path.c_str())];
        } else {
            win.representedURL = nil;
        }
    }
}

// Reconciles a persistent NSMenu tree by position: the Nth begin_menu/item/
// separator call this frame addresses the Nth child of the current NSMenu,
// reusing it when its kind already matches (a plain item can't become a
// separator in place) and replacing it otherwise. Only changed properties are
// written through to AppKit.
class NativeMenuBuilder final : public MenuBuilder {
public:
    explicit NativeMenuBuilder(NSMenu* root, NSInteger start_index, bool shortcuts_blocked)
        : shortcuts_blocked_(shortcuts_blocked) {
        stack_.push_back({root, start_index});
    }
    ~NativeMenuBuilder() override { trim(); }

    bool begin_menu(const char* label, bool enabled) override {
        NSMenuItem* item = slot(false);
        FirnMenuAction* st = state_for(item);
        const bool kind_changed = st.kind != 2;
        if (kind_changed || st.title != label) {
            NSString* ns_title = @(label);
            item.title = ns_title;
            if (item.submenu) item.submenu.title = ns_title;
            st.title = label;
        }
        if (kind_changed || st.enabled != enabled) {
            item.enabled = enabled;
            st.enabled = enabled;
        }
        if (kind_changed) {
            item.action = nil;   // a submenu parent is never itself clickable
            item.target = nil;
            st.fn = {};
            if (item.keyEquivalent.length != 0) item.keyEquivalent = @"";
            if (item.keyEquivalentModifierMask != 0) item.keyEquivalentModifierMask = 0;
            if (item.toolTip != nil) item.toolTip = nil;
            st.shortcut.clear();
            st.tooltip.clear();
            st.selected = false;
            st.kind = 2;
        }
        if (!item.submenu) {
            NSMenu* sub = [[NSMenu alloc] initWithTitle:@(label)];
            sub.autoenablesItems = NO;
            item.submenu = sub;
        }
        // Matches ImGui::BeginMenu exactly: a disabled menu is never entered.
        // The menu bodies rely on that to dereference doc/layer unconditionally
        // once past their enabled check; a disabled submenu can't be opened
        // regardless of what (possibly stale) items are left inside it.
        if (!enabled) return false;
        stack_.push_back({item.submenu, 0});
        return true;
    }

    void end_menu() override {
        trim();
        stack_.pop_back();
    }

    void item(const char* label, const char* shortcut, bool enabled, const std::function<void()>& action,
              bool selected, const char* tooltip) override {
        NSMenuItem* mi = slot(false);
        FirnMenuAction* st = state_for(mi);
        const bool kind_changed = st.kind != 1;
        if (kind_changed || st.title != label) {
            mi.title = @(label);
            st.title = label;
        }
        if (kind_changed || st.enabled != enabled) {
            mi.enabled = enabled;
            st.enabled = enabled;
        }
        if (kind_changed) {
            if (mi.submenu != nil) mi.submenu = nil;
            mi.target = g_dispatcher;
            mi.action = @selector(fire:);
            st.kind = 1;
        }
        if (kind_changed || st.selected != selected) {
            mi.state = selected ? NSControlStateValueOn : NSControlStateValueOff;
            st.selected = selected;
        }
        const char* tip = tooltip ? tooltip : "";
        if (kind_changed || st.tooltip != tip) {
            mi.toolTip = tooltip ? @(tooltip) : nil;
            st.tooltip = tip;
        }
        const char* sc = shortcut ? shortcut : "";
        if (kind_changed || st.shortcut != sc || st.shortcutsBlocked != shortcuts_blocked_) {
            apply_shortcut(mi, shortcut, shortcuts_blocked_);
            st.shortcut = sc;
            st.shortcutsBlocked = shortcuts_blocked_;
        }
        st.fn = action;
    }

    void separator() override { slot(true); }

    void text(const char* label) override {
        NSMenuItem* mi = slot(false);
        FirnMenuAction* st = state_for(mi);
        const bool kind_changed = st.kind != 3;
        if (kind_changed || st.title != label) {
            mi.title = @(label);
            st.title = label;
        }
        if (kind_changed) {
            mi.enabled = NO;
            if (mi.submenu != nil) mi.submenu = nil;
            mi.state = NSControlStateValueOff;
            if (mi.keyEquivalent.length != 0) mi.keyEquivalent = @"";
            if (mi.keyEquivalentModifierMask != 0) mi.keyEquivalentModifierMask = 0;
            if (mi.toolTip != nil) mi.toolTip = nil;
            mi.action = nil;
            mi.target = nil;
            st.fn = {};
            st.enabled = false;
            st.selected = false;
            st.shortcut.clear();
            st.tooltip.clear();
            st.kind = 3;
        }
    }

    void imgui_only(const std::function<void()>&) override {}   // no native equivalent; see MenuBuilder.h
    void push_id(int) override {}                               // native addresses by position, not label
    void pop_id() override {}

private:
    struct Frame { NSMenu* menu; NSInteger next; };
    std::vector<Frame> stack_;
    bool shortcuts_blocked_ = false;

    NSMenuItem* slot(bool want_separator) {
        Frame& f = stack_.back();
        const NSInteger count = static_cast<NSInteger>(f.menu.numberOfItems);
        if (f.next < count) {
            NSMenuItem* existing = [f.menu itemAtIndex:f.next];
            if (existing.isSeparatorItem == want_separator) { ++f.next; return existing; }
            [f.menu removeItemAtIndex:f.next];
        }
        NSMenuItem* fresh = want_separator ? [NSMenuItem separatorItem] : [[NSMenuItem alloc] initWithTitle:@"" action:nil keyEquivalent:@""];
        [f.menu insertItem:fresh atIndex:f.next];
        ++f.next;
        return fresh;
    }

    void trim() {
        Frame& f = stack_.back();
        NSInteger count = static_cast<NSInteger>(f.menu.numberOfItems);
        while (count > f.next) {
            [f.menu removeItemAtIndex:count - 1];
            --count;
        }
    }
};

}  // namespace

namespace native_menu {

void init(App& app, SDL_Window* window) {
    if (g_dispatcher) return;
    g_dispatcher = [[FirnMenuDispatcher alloc] init];
    if (window) {
        SDL_SysWMinfo info{};
        SDL_VERSION(&info.version);
        if (SDL_GetWindowWMInfo(window, &info)) g_window = info.info.cocoa.window;
    }
    NSMenu* main_menu = NSApp.mainMenu;
    if (!main_menu || main_menu.numberOfItems == 0) return;   // SDL always creates the app menu at index 0
    // Route the app menu's SDL-provided About/Quit through the app's own
    // logic instead of Cocoa's generic panel and an unconditional terminate:
    // request_quit() is what makes an unsaved-changes prompt possible.
    NSMenu* app_menu = [main_menu itemAtIndex:0].submenu;
    if (!app_menu) return;
    NSInteger about_idx = -1;
    bool has_prefs = false;
    for (NSInteger i = 0; i < app_menu.numberOfItems; ++i) {
        NSMenuItem* item = [app_menu itemAtIndex:i];
        if (item.action == @selector(orderFrontStandardAboutPanel:)) {
            set_action(item, [&app] { app.show_about_dialog = true; });
            about_idx = i;
        } else if (item.action == @selector(terminate:)) {
            set_action(item, [&app] { app.request_quit(); });
        } else if ([item.keyEquivalent isEqualToString:@","]) {
            has_prefs = true;
        }
    }
    // Add the standard macOS Settings… (Cmd+,) entry to the application menu.
    if (!has_prefs) {
        const NSInteger insert_at = about_idx >= 0 ? about_idx + 1 : 0;
        if (about_idx >= 0) [app_menu insertItem:[NSMenuItem separatorItem] atIndex:insert_at];
        NSMenuItem* prefs = [[NSMenuItem alloc] initWithTitle:@"Settings…" action:nil keyEquivalent:@","];
        prefs.keyEquivalentModifierMask = NSEventModifierFlagCommand;
        set_action(prefs, [&app] {
            if (!ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) app.open_preferences();
        });
        [app_menu insertItem:prefs atIndex:(about_idx >= 0 ? insert_at + 1 : insert_at)];
    }
}

void update(App& app) {
    if (!g_dispatcher) return;
    NSMenu* main_menu = NSApp.mainMenu;
    if (!main_menu) return;
    // SDL's main loop is a plain while(), not [NSApp run]: nothing else drains
    // an autorelease pool between frames, so wrap any Cocoa work here.
    @autoreleasepool {
        sync_window_state(app);
        const bool shortcuts_blocked =
            ImGui::GetIO().WantTextInput || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
        NativeMenuBuilder m(main_menu, 1, shortcuts_blocked);   // index 0 is the app menu SDL created; leave it alone
        app.draw_menu(m);
    }
}

}  // namespace native_menu
