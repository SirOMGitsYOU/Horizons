// The settings screen's pages: game, video, audio, controls, saves, about. Every choice is written to config.ini at
// once (config.h); the ones the runtime can change live are applied here, the others say they need a restart.
//
// Layout: a cream card over the dimmed game, the pages as round coloured buttons down its left side (along its top
// when the screen is narrow or portrait), each setting a row with its name and a short explanation on the left and
// the control on the right (under them when narrow). Sizes are in design pixels times `scale` (ui.cpp).
#include "../hle_ldn.h"
#include "../nextendo.h"
#include "../rustendo.h"
#include "../online_diag.h"
#include "../save_unlink.h"
#include "ui/settings.h"

#if !defined(__ANDROID__)
#include <SDL3/SDL.h>
#endif

#include <algorithm>
#include <cfloat>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"  // ClearActiveID: a drag that scrolls is not a tap (drag_scroll)

#include <nx/runtime.h>

#include "brand.h"
#include "bug_report.h"
#include "config.h"
#include "touch_layout.h"
#include "game_clock.h"
#include "mods.h"
#include "platform.h"
#include "saves.h"
#include "users.h"
#include "ui/amiibo_importer.h"
#include "ui/i18n.h"
#include "ui/theme.h"
#include "ui/ui_internal.h"

namespace nx {
void olsc_backup_on_exit();  // hle_olsc.cpp
}

namespace nx::nvn {
float uw_factor();      // nvn_ultrawide.cpp: the picture's aspect over 16:9
float uw_resolution();  // and its rows over the game's
bool gpu_is_nvidia();   // nvn_vk.cpp: the device in use is NVIDIA's (DLSS)
}  // namespace nx::nvn

namespace nx::ui {

namespace {

namespace fs = std::filesystem;

ImU32 rgb(int r, int g, int b, int a = 255) { return IM_COL32(r, g, b, a); }

// The tabs, in order. Saves and amiibo are sections of the Game page and Discord one of About's; Mods shows only
// when mods are loaded. g_page is one of these, not a position in the strip.
enum PageId { kPageGame, kPageVideo, kPageAudio, kPageControls, kPageOnline, kPageMods, kPageAbout, kPageCount };
struct Page {
    const char* key;
    int icon;
};
const Page kPages[kPageCount] = {{"tab.game", kIconLeaf},         {"tab.video", kIconScreen},
                                 {"tab.audio", kIconNote},        {"tab.controls", kIconController},
                                 {"tab.online", kIconSignal},     {"tab.mods", kIconPuzzle},
                                 {"tab.about", kIconInfo}};

std::vector<int> visible_pages() {
    std::vector<int> v;
    for (int k = 0; k < kPageCount; k++)
        if (k != kPageMods || mods_loaded()) v.push_back(k);
    return v;
}

// The page `step` tabs after `page` in the strip, going round.
int page_after(int page, int step) {
    const std::vector<int> v = visible_pages();
    const int at = int(std::find(v.begin(), v.end(), page) - v.begin());
    const int n = int(v.size());
    return v[((at < n ? at : 0) + step % n + n) % n];
}

int g_page = kPageGame;
std::atomic<bool> g_show_online{false};  // the game asked for local play with the setting off (hle_ldn.cpp)
float g_scale = 1;
ThemeFonts g_fonts;  // settings_draw's fonts
std::string g_footer;  // the hovered or focused row's description, shown at the bottom left

// The Importer's divider: a row of dashes across the content width, as the rows' separator.
void dashes() {
    ImGui::Dummy(ImVec2(0, 2.0f * g_scale));
    const ImVec2 p = ImGui::GetCursorScreenPos();
    hz_dashes(ImGui::GetWindowDrawList(), ImVec2(p.x, p.y + 1.0f * g_scale), ImGui::GetContentRegionAvail().x, g_scale);
    ImGui::Dummy(ImVec2(ImGui::GetContentRegionAvail().x, 2.5f * g_scale));
}

int g_nav_index = 0, g_nav_target = -1, g_nav_count = 0;
bool g_dpad_moved = false;  // this frame's d-pad left / right went to an item beside the focused one (settings_draw)
bool g_page_navigation = false;
bool g_row_focus = false;  // an item registered since the row began has the focus (row's bar and hand)
bool g_row_hover = false;  // the pointer is over the row being drawn (last frame's: its height is known after it)
float g_card_right = 0;    // the card's content edge at the right (the key guides'): a choice's list opens up to it
std::vector<ImVec2> g_nav_positions;
constexpr int kQuitFocus = -3;

void action_nav_item(int index) {
    if (ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) return;
    if (g_nav_target == index) {
        ImGuiContext& ctx = *ImGui::GetCurrentContext();
        ImGui::ClearActiveID();
        ImGui::FocusWindow(ctx.CurrentWindow);
        ImGui::SetFocusID(ImGui::GetItemID(), ctx.CurrentWindow);
        ctx.NavInitRequest = false;
        ctx.NavInitResult.Clear();
        ImGui::NavMoveRequestCancel();
        ImGui::SetNavCursorVisibleAfterMove();  // the focused item lit, not the hovered one (hz_nav_driving)
        g_nav_target = -1;
        g_nav_index = index;
    } else if (ImGui::IsItemFocused() && g_nav_target == -1) {
        g_nav_index = index;
    }
}

// The page's text in the rows' face at 26 px (settings_draw pushes the 42 px face). A window's font scale is its own:
// popups and tooltips opened on the page take the face but not the scale, so they set it too.
void page_font_scale() {
    if (g_fonts.large && ImGui::GetFont() == g_fonts.large) ImGui::SetWindowFontScale(26.0f / 42.0f);
}
void page_tooltip(const char* text) {
    if (!ImGui::BeginTooltip()) return;
    page_font_scale();
    ImGui::TextUnformatted(text);
    ImGui::EndTooltip();
}

// Register controls in display order instead of relying on geometric navigation between columns.
void page_nav_item() {
    if (!g_page_navigation || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) return;
    ImGuiContext& ctx = *ImGui::GetCurrentContext();
    if (!ctx.LastItemData.ID || (ctx.LastItemData.ItemFlags & ImGuiItemFlags_Disabled)) return;
    const int index = g_nav_count++;
    const ImRect rect = ctx.LastItemData.Rect;
    g_nav_positions.push_back(rect.GetCenter());
    if (index == g_nav_target) {
        ImGui::ClearActiveID();
        ImGui::FocusWindow(ctx.CurrentWindow);
        ImGui::SetFocusID(ctx.LastItemData.ID, ctx.CurrentWindow);
        ImGui::SetNavCursorVisibleAfterMove();  // the focused item lit, not the hovered one (hz_nav_driving)
        ImGui::SetScrollHereY();
        g_nav_index = index;
        g_nav_target = -1;
    } else if (ImGui::IsItemFocused() && g_nav_target < 0) {
        g_nav_index = index;
    }
    g_row_focus |= ImGui::IsItemFocused();
}
std::string g_toast;
double g_toast_until = 0;
bool g_restart_note = false;
void drag_scroll(bool horizontal = false);  // below: a finger dragged over a list scrolls it
void section(const char* key);

void toast(const std::string& text) {
    g_toast = text;
    g_toast_until = ImGui::GetTime() + 4.0;
}

// config.ini written; a failure said once a session (a setting that won't stay is otherwise a mystery; nx.log has why)
void save_settings() {
    static bool told = false;
    if (!config_save() && !told) told = true, toast(tr("settings.save_failed"));
}

// ---- settings helpers -----------------------------------------------------------------------------------------

// Whether a setting waits for the game to start again. On phones the picture's upscaling, sharpness, anti-aliasing and
// frame generation are read while the game runs (nvn_present.cpp, nvn_framegen.cpp); elsewhere they are not (the
// desktop's present pass is chosen at start).
bool needs_restart(const std::string& key) {
    if (key.rfind("online.", 0) == 0) {
        if (key == "online.mode" || key == "online.rustendo_api" || key == "online.rustendo.custom") {
            ::nx::nextendo::load_account();    // each server keeps its own sign-in
            ::nx::nextendo::presence_start();  // starts once, when signed in and online; idles while not online
        }
        return false;  // LDN reads online.enabled at session start; Nextendo reads mode live
    }
#if defined(__ANDROID__)
    for (const char* k : {"video.upscaler", "video.fsr_sharpness_pct", "video.antialiasing", "video.frame_gen"})
        if (key == k) return false;
#endif
    // Supersampling (ssaa15 / ssaa2) is the screen scale, taken live (nvn_ultrawide.cpp); FXAA is the present pass's,
    // chosen at start: only a change to or from it waits.
    if (key == "video.antialiasing") {
        static const bool fxaa_at_start = config_get("video.antialiasing", "off") == "fxaa";
        return fxaa_at_start != (config_get("video.antialiasing", "off") == "fxaa");
    }
    // Only the built-in frame generation is chosen at start (NX_FRAMEGEN); AMD's is read live (config.cpp).
    if (key == "video.frame_gen") {
        static const bool builtin_at_start = config_get("video.frame_gen", "off") == "builtin";
        return builtin_at_start != (config_get("video.frame_gen", "off") == "builtin");
    }
    return config_needs_restart(key);
}

// Each setting's value when the game started, kept from its first change here: a row says "applies after a
// restart" only while its value differs from that.
std::map<std::string, std::string> g_at_start;
void set_config(const std::string& key, const std::string& value) {
    g_at_start.try_emplace(key, config_get(key));
    config_set(key, value);
}
bool changed_since_start(const std::string& key) {
    const auto it = g_at_start.find(key);
    return it != g_at_start.end() && it->second != config_get(key);
}

std::string g_row_key;  // the setting the row's control changes (combo, toggle, slider set it): its restart tag
void apply_live(const std::string& key, const std::string& value) {
    if (key == "video.fullscreen") plat::set_fullscreen(value == "1");
    else if (key == "video.show_fps") {
#if defined(_WIN32)
        _putenv_s("NX_SHOW_FPS", value.c_str());
#else
        setenv("NX_SHOW_FPS", value.c_str(), 1);
#endif
    }
    else if (key == "video.mode") {
#if defined(_WIN32)
        if (value == "handheld") _putenv_s("NX_HANDHELD", "1");
        else _putenv_s("NX_HANDHELD", "0");
#else
        if (value == "handheld") setenv("NX_HANDHELD", "1", 1);
        else unsetenv("NX_HANDHELD");
#endif
    }
    else if (key == "video.upscaler") {
#if defined(_WIN32)
        if (value == "fsr") _putenv_s("NX_FSR", "1");
        else _putenv_s("NX_FSR", "0");
#else
        if (value == "fsr") setenv("NX_FSR", "1", 1);
        else unsetenv("NX_FSR");
#endif
    }
#if !defined(__ANDROID__)  // SDL reads the hint again
    else if (key == "input.background") SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, value == "1" ? "1" : "0");
#endif
    else if (key == "audio.volume") plat::set_master_volume(std::clamp(std::atoi(value.c_str()), 0, 100) / 100.0f);
    else if (key == "ui.language") ui_set_language(value);
    else if (key == "game.time_travel_enabled" || key == "game.clock_speed") game_clock_apply_config();
    if (needs_restart(key) && changed_since_start(key)) g_restart_note = true;
}

void store(const std::string& key, const std::string& value) {
    if (config_get(key) == value) return;
    // Leaving real-time sync: start custom time at the computer's clock, not the last offset.
    if (key == "game.time_travel_enabled" && value == "0") set_config("game.time_travel_offset", "0");
    set_config(key, value);
    if (key == "video.preset") {  // a preset writes its settings
        for (auto& [k, v] : config_preset(value))
            if (config_get(k) != v) set_config(k, v), apply_live(k, v);
    } else {  // a setting changed by hand away from the preset's value: the preset becomes "custom"
        for (auto& [k, v] : config_preset(config_get("video.preset", "custom")))
            if (k == key && v != value) set_config("video.preset", "custom");
    }
    save_settings();
    apply_live(key, value);
}

// A setting row as the catalogue's: the name at the left, the control at the right (under the name when narrow),
// 53 px apart. Hovered or focused, the striped bar lies under it and its explanation shows at the bottom left. A
// setting changed to a value that waits for a restart says so under its name; the name and the value stay centred
// on the row. The page's padding is the rows' inset: a row reaches that far past it either side, so text between
// rows lines up with names.
constexpr float kRowInset = 26.67f;
float g_value_w = -1;  // the width the last value_text took from its control's right edge (-1: not a value)

void row(const char* label, const char* desc, const std::function<void(float width)>& control) {
    const float s = g_scale, inset = kRowInset * s, pitch = 53.33f * s;
    const ImVec2 p(ImGui::GetCursorScreenPos().x - inset, ImGui::GetCursorScreenPos().y);
    const float avail = ImGui::GetContentRegionAvail().x + inset * 2;
    const bool narrow = avail < 560.0f * s;
    const float ctrl_w = narrow ? avail - inset * 2 : std::min(360.0f * s, avail * 0.45f);
    ImGui::PushID(label);
    // The row's height is known once its name and note are laid out, after the control: last frame's centres it.
    // By ID, not GetFloatRef: the control adds keys of its own to the storage, which moves the refs.
    ImGuiStorage* st = ImGui::GetStateStorage();
    const ImGuiID h_id = ImGui::GetID("##h"), hover_id = ImGui::GetID("##hover"), ctrl_id = ImGui::GetID("##ctrl");
    const float last_h = st->GetFloat(h_id, pitch);
    g_row_hover = st->GetBool(hover_id) && !hz_nav_driving();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImDrawListSplitter split;  // the bar goes under the row, drawn once its height and state are known
    split.Split(dl, 2);
    split.SetCurrentChannel(dl, 1);
    ImFont* f = g_fonts.large ? g_fonts.large : ImGui::GetFont();
    const float fs = f->FontSize, fh = ImGui::GetFrameHeight();
    const float last_ctrl_h = st->GetFloat(ctrl_id, fh);  // a control of two items stacked (Friends: code, Send)
    const char* name = tr(label);
    g_row_key.clear();
    g_row_focus = false;
    g_value_w = -1;
    ImFont* nf = ImGui::GetFont();
    const float note_fs = ImGui::GetFontSize() * 0.8f;
    const char* note = tr("common.on_restart");
    float bottom = p.y;
    if (narrow) {
        const ImVec2 ns = f->CalcTextSizeA(fs, FLT_MAX, avail - inset * 2, name);
        dl->AddText(f, fs, ImVec2(p.x + inset, p.y + 6.0f * s), kHzText, name, nullptr, avail - inset * 2);
        bottom = p.y + 6.0f * s + ns.y;
    }
    ImGui::SetCursorScreenPos(narrow ? ImVec2(p.x + inset, bottom + 8.0f * s)
                                     : ImVec2(p.x + avail - inset - ctrl_w, std::round(p.y + (last_h - last_ctrl_h) * 0.5f)));
    const float ctrl_top = ImGui::GetCursorScreenPos().y;
    ImGui::SetNextItemWidth(ctrl_w);
    control(ctrl_w);
    const float ctrl_bottom = ImGui::GetItemRectMax().y;
    st->SetFloat(ctrl_id, ctrl_bottom - ctrl_top);
    const bool restart = !g_row_key.empty() && needs_restart(g_row_key) && changed_since_start(g_row_key);
    const float note_h = restart ? nf->CalcTextSizeA(note_fs, FLT_MAX, 0, note).y : 0;
    float h;
    if (narrow) {
        if (restart) dl->AddText(nf, note_fs, ImVec2(p.x + inset, ctrl_bottom + 2.0f * s), theme_shade(kThemeBell, 0.78f), note);
        h = std::max(pitch, ctrl_bottom + (restart ? note_h + 2.0f * s : 0) - p.y + 8.0f * s);
    } else {  // the name takes what the value leaves; it and its note centred as one block
        const float text_w = avail - inset * 2 - (g_value_w >= 0 ? g_value_w : ctrl_w) - 24.0f * s;
        const ImVec2 ns = f->CalcTextSizeA(fs, FLT_MAX, text_w, name);
        const float block = ns.y + (restart ? note_h - 2.0f * s : 0);
        h = std::max({pitch, block + 12.0f * s, ctrl_bottom - ctrl_top + 12.0f * s});
        const float y = p.y + (h - block) * 0.5f;
        dl->AddText(f, fs, ImVec2(p.x + inset, std::round(y)), kHzText, name, nullptr, text_w);
        if (restart) dl->AddText(nf, note_fs, ImVec2(p.x + inset, std::round(y + ns.y - 2.0f * s)),
                                 theme_shade(kThemeBell, 0.78f), note);
    }
    st->SetFloat(h_id, h);
    const ImVec2 a(p.x, p.y), z(p.x + avail, p.y + h);
    const bool hovered = ImGui::IsMouseHoveringRect(a, z) &&
                         ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
                         !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
    st->SetBool(hover_id, hovered);
    // One row lit: the focused one while a keyboard or controller drives, else the one under the pointer.
    split.SetCurrentChannel(dl, 0);
    if (hz_nav_driving() ? g_row_focus : hovered) {
        const float bar = 49.33f * s, top = h > pitch ? a.y + 2.0f * s : a.y + (pitch - bar) * 0.5f;
        hz_focus_bar(dl, ImVec2(a.x, top), ImVec2(z.x, h > pitch ? z.y - 2.0f * s : top + bar), s);
        if (desc && *desc) g_footer = tr(desc);
    }
    split.Merge(dl);
    ImGui::SetCursorScreenPos(ImVec2(p.x + inset, p.y));
    ImGui::Dummy(ImVec2(avail - inset * 2, h + 2.0f * s));
    ImGui::PopID();
}

using Choices = std::vector<std::pair<std::string, std::string>>;  // value, shown text (already translated)

// A combo whose choice is not one key's value: `pick` stores what it means (the anti-aliasing choice writes several).
// `restart_key`: the key whose restart tag the row shows.
void choice(const std::string& restart_key, const std::string& cur, const Choices& choices, float width,
            const std::function<void(const std::string&)>& pick);  // below combo_control

// A row's value as the catalogue shows it: the text at the right; while the row is hovered or focused, chevrons
// either side. Returns -1 or 1 while the pointer is over a chevron, 0 otherwise.
int value_text(ImVec2 p, float width, float h, const std::string& text, ImU32 col, bool arrows) {
    return hz_value(p, width, h, text.c_str(), col, arrows, g_scale, g_fonts, &g_value_w);
}

// `text` as a row's value: ending in "…" when wider than `room`, cut between whole UTF-8 characters.
std::string fit_value(std::string text, float room) {
    ImFont* f = g_fonts.large ? g_fonts.large : ImGui::GetFont();
    const float fs = f->FontSize * 0.94f;
    if (room <= 0 || f->CalcTextSizeA(fs, FLT_MAX, 0, text.c_str()).x <= room) return text;
    while (!text.empty() && f->CalcTextSizeA(fs, FLT_MAX, 0, (text + "…").c_str()).x > room) {
        text.pop_back();
        while (!text.empty() && (uint8_t(text.back()) & 0xC0) == 0x80) text.pop_back();
        if (!text.empty() && uint8_t(text.back()) >= 0xC0) text.pop_back();
    }
    return text + "…";
}

// A choice: its value, < and > step through the choices (also left / right while focused), a click or A on the
// value opens the whole list under it.
void combo_control(const std::string& cur, const Choices& choices, float width,
                   const std::function<void(const std::string&)>& pick) {
    std::string shown = cur;
    int cur_idx = -1;
    for (size_t i = 0; i < choices.size(); i++) {
        if (choices[i].first == cur) {
            shown = choices[i].second;
            cur_idx = int(i);
            break;
        }
    }
    // The console's choice keeps its tag (console()) in the list only: on the row it pushed the value past its room.
    const std::string tag = std::string(" · ") + tr("common.console_tag");
    if (shown.size() > tag.size() && shown.compare(shown.size() - tag.size(), tag.size(), tag) == 0)
        shown.resize(shown.size() - tag.size());
    // A value wider than the room ends in "…" (the full text in the list and on hover), instead of being cut mid-word.
    const std::string full = shown;
    shown = fit_value(shown, (width > 0 ? width : ImGui::CalcItemWidth()) - 2 * 22.0f * g_scale);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetFrameHeight();
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
    const bool clicked = ImGui::InvisibleButton("##c", ImVec2(width, h), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    page_nav_item();
    theme_hover();
    const bool focused = ImGui::IsItemFocused(), hovered = ImGui::IsItemHovered();
    if (full != shown && hovered) page_tooltip(full.c_str());
    const int zone = value_text(p, width, h, shown, kHzText, hz_nav_driving() ? focused || g_row_focus : hovered || g_row_hover);
    const int n = int(choices.size());
    const bool by_mouse = ImGui::GetIO().MouseReleased[ImGuiMouseButton_Left];
    if (clicked && by_mouse && zone && cur_idx >= 0 && n > 1) {
        pick(choices[(cur_idx + zone + n) % n].first);
    } else if (clicked) {
        ImGui::OpenPopup("##list");
    } else if (const int step = focused && cur_idx >= 0 && n > 1 ? hz_value_step(!g_dpad_moved) : 0) {
        pick(choices[(cur_idx + step + n) % n].first);
    }
    std::vector<std::string> labels;
    for (auto& [v, t] : choices) labels.push_back(t);
    // a long list (the resolutions) scrolls under the finger too
    const int k = hz_choice_list("##list", ImVec2(std::max(p.x + width, g_card_right), p.y + h), labels, cur_idx, g_scale, g_fonts,
                                 [] { drag_scroll(); });
    if (k >= 0) pick(choices[size_t(k)].first);
}

void choice(const std::string& restart_key, const std::string& cur, const Choices& choices, float width,
            const std::function<void(const std::string&)>& pick) {
    g_row_key = restart_key;
    combo_control(cur, choices, width, pick);
}

void combo(const std::string& key, const std::string& fallback, const Choices& choices, float width) {
    g_row_key = key;
    combo_control(config_get(key, fallback), choices, width, [&](const std::string& value) { store(key, value); });
}

// On/off: a switch at the right of the control (hz_switch); a click or A flips it, left / right set it from the
// keyboard or a controller. Returns whether the value flipped this frame.
bool draw_toggle_pill(bool& on, float width = 0) {
    const float h = ImGui::GetFrameHeight(), w = width > 0 ? width : hz_switch_width(g_scale);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
    const bool clicked = ImGui::InvisibleButton("##t", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    page_nav_item();
    theme_hover();
    const bool was = on;
    if (clicked) on = !on;
    else if (const int step = ImGui::IsItemFocused() ? hz_value_step(!g_dpad_moved) : 0) on = step > 0;
    hz_switch(ImGui::GetWindowDrawList(), p, ImVec2(p.x + w, p.y + h), on, g_scale);
    g_value_w = hz_switch_width(g_scale);  // the name may take the rest
    return on != was;
}

// An on/off switch.
void toggle(const std::string& key, bool fallback, float width = 0) {
    g_row_key = key;
    bool on = config_get_bool(key, fallback);
    const bool was_on = on;
    if (draw_toggle_pill(on, width)) {
        store(key, on ? "1" : "0");
        if (key == "input.rumble" && !was_on && on) {
            plat::rumble(0.45f, 0.70f, 180);
        }
    }
}

bool g_slider_held = false;  // a slider under the finger this frame: it takes the drag, the page does not scroll


bool slider_control(int& v, int lo, int hi, const char* fmt, float width) {
    const bool changed = hz_slider("##s", v, lo, hi, fmt, width, !g_dpad_moved, g_scale);
    page_nav_item();
    g_slider_held |= ImGui::IsItemActive();
    return changed;
}

void slider(const std::string& key, int lo, int hi, int fallback, const char* fmt, float width) {
    g_row_key = key;
    int v = config_get_int(key, fallback);
    const bool changed = slider_control(v, lo, hi, fmt, width);
    if (changed) {
        set_config(key, std::to_string(v));
        apply_live(key, std::to_string(v));
    }
    if (ImGui::IsItemDeactivatedAfterEdit() || (changed && !ImGui::IsItemActive())) save_settings();  // a drag, a step
}

bool button(const char* text, float width = 0) {
    bool res = theme_button(text, ImVec2(width, 0));
    page_nav_item();
    return res;
}

#if defined(__ANDROID__)
// Settings > Controls > Edit layout: the screen in small, with the on-screen buttons where they are drawn. A
// finger drags a button, and the group it belongs to (the face buttons and the d-pad move as a whole), to where it
// should be; input.touch_layout keeps the offsets (touch_layout.cpp). Reset puts every button back.
bool g_touch_edit = false;

void touch_layout_editor() {
    ImGuiIO& io = ImGui::GetIO();
    const float aspect = io.DisplaySize.y > 0 ? io.DisplaySize.x / io.DisplaySize.y : 16.0f / 9.0f;
    const float w = ImGui::GetContentRegionAvail().x, h = w / aspect;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##touch_layout", ImVec2(w, h));
    const bool active = ImGui::IsItemActive();
    g_slider_held |= active;  // the drag moves a button, not the page
    static int dragging = -1;
    size_t n = 0;
    const plat::TouchButton* b = plat::touch_buttons(n, aspect);
    if (ImGui::IsItemActivated()) {
        dragging = -1;
        float best = 1e9f;
        for (size_t k = 0; k < n; k++) {
            float d = std::hypot(io.MousePos.x - (p0.x + b[k].x * w), io.MousePos.y - (p0.y + b[k].y * h)) / (b[k].r * h);
            if (d < 1.35f && d < best) best = d, dragging = int(k);
        }
    }
    if (active && dragging >= 0 && (io.MouseDelta.x != 0 || io.MouseDelta.y != 0)) {
        plat::touch_layout_move(plat::touch_group(size_t(dragging)), io.MouseDelta.x / h, io.MouseDelta.y / h, aspect);
        b = plat::touch_buttons(n, aspect);
    }
    if (ImGui::IsItemDeactivated()) {
        if (dragging >= 0) save_settings();
        dragging = -1;
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, ImVec2(p0.x + w, p0.y + h), rgb(58, 92, 70), 10.0f * g_scale);
    dl->AddRect(p0, ImVec2(p0.x + w, p0.y + h), rgb(107, 79, 54), 10.0f * g_scale, 0, 2.0f * g_scale);
    // Where the stick starts (touch_zone), shaded.
    const float zone = plat::touch_stick_zone(aspect);
    const bool mirrored = plat::touch_mirrored();
    dl->AddRectFilled(ImVec2(p0.x + (mirrored ? 1.0f - zone : 0.0f) * w, p0.y),
                      ImVec2(p0.x + (mirrored ? 1.0f : zone) * w, p0.y + h), rgb(255, 255, 255, 22), 10.0f * g_scale,
                      mirrored ? ImDrawFlags_RoundCornersRight : ImDrawFlags_RoundCornersLeft);
    float sx, sy, sr;
    plat::touch_stick_rest(aspect, plat::touch_mirrored(), sx, sy, sr);
    dl->AddCircle(ImVec2(p0.x + sx * w, p0.y + sy * h), sr * h, rgb(255, 255, 255, 110), 0, 2.0f * g_scale);
    const char* held = dragging >= 0 ? plat::touch_group(size_t(dragging)) : nullptr;
    for (size_t k = 0; k < n; k++) {
        const ImVec2 c(p0.x + b[k].x * w, p0.y + b[k].y * h);
        const bool hot = held && std::strcmp(held, plat::touch_group(k)) == 0;
        if (b[k].button == plat::kTouchRightStick) {  // a ring with its knob, as it is drawn
            const ImU32 col = hot ? rgb(246, 170, 40, 230) : rgb(255, 255, 255, 150);
            dl->AddCircle(c, b[k].r * h, col, 0, 2.0f * g_scale);
            dl->AddCircleFilled(c, b[k].r * 0.45f * h, col);
            continue;
        }
        dl->AddCircleFilled(c, b[k].r * h, hot ? rgb(246, 170, 40, 230) : rgb(255, 255, 255, 150));
        const char* label = plat::touch_label(k);
        if (*label) {
            ImVec2 ts = ImGui::CalcTextSize(label);
            dl->AddText(ImVec2(c.x - ts.x * 0.5f, c.y - ts.y * 0.5f), rgb(60, 45, 30), label);
        }
    }
    ImGui::Dummy(ImVec2(0, 4.0f * g_scale));
    if (button(tr("controls.touch_layout.reset"))) {
        plat::touch_layout_reset();
        save_settings();
    }
    ImGui::SameLine();
    if (button(tr("controls.touch_layout.done"))) g_touch_edit = false;
}
#endif

// ---- pages ----------------------------------------------------------------------------------------------------

bool ptbr_installed() {
    std::error_code ec;
    return fs::is_directory(fs::u8path(plat::data_root() + "/mods/ptbr/romfs"), ec);
}

std::tm local_tm_from_unix(int64_t t) {
    time_t tt = time_t(t);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    return tm;
}

int days_in_month(int year, int month) {
    static const int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    month = std::clamp(month, 1, 12);
    int d = kDays[month - 1];
    if (month == 2) {
        const bool leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
        if (leap) d = 29;
    }
    return d;
}

// The numbers lo..hi as a value, not tied to config.ini (the time-travel date and time): < and > step it, a click or A
// opens its choice balloon. `fmt` shows each one.
bool int_choice(const char* id, int& value, int lo, int hi, const char* fmt, float width) {
    Choices numbers;
    for (int v = lo; v <= hi; v++) {
        char text[16];
        std::snprintf(text, sizeof text, fmt, v);
        numbers.emplace_back(std::to_string(v), text);
    }
    bool changed = false;
    ImGui::PushID(id);
    combo_control(std::to_string(value), numbers, width, [&](const std::string& v) {
        value = std::atoi(v.c_str());
        changed = true;
    });
    ImGui::PopID();
    return changed;
}

// The custom date and time, kept as an offset from the computer's clock so it goes on ticking from there.
void store_custom_game_time(int year, int month, int day, int hour, int minute) {
    std::tm tm{};
    tm.tm_year = year - 1900;
    tm.tm_mon = month - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = minute;
    tm.tm_isdst = -1;
    game_clock_set_offset(int64_t(std::mktime(&tm)) - game_clock_real_unix_seconds());
}

void page_game() {
    Choices langs = {{"auto", tr("game.language.system")},
                     {"en-US", "English (US)"},     {"en-GB", "English (UK)"},  {"es", "Español (España)"},
                     {"es-419", "Español (Latinoamérica)"}, {"fr", "Français"},   {"fr-CA", "Français (Canada)"},
                     {"de", "Deutsch"},             {"it", "Italiano"},         {"nl", "Nederlands"},
                     {"ru", "Русский"},             {"ja", "日本語"},            {"ko", "한국어"},
                     {"zh-CN", "简体中文"},          {"zh-TW", "繁體中文"},       {"pt-BR", "Português (Brasil)"}};
    row("game.language", "game.language.desc", [&](float w) { combo("game.language", "auto", langs, w); });
    if (config_get("game.language") == "pt-BR") {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kHzSubtext), "%s",
                           tr(ptbr_installed() ? "game.language.ptbr_note" : "game.language.ptbr_missing"));
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 6 * g_scale));
    }
    Choices ui_langs = {{"auto", tr("common.auto")}};
    for (const UiLanguage& l : ui_languages()) ui_langs.push_back({l.code, l.native_name});
    row("ui.language", "ui.language.desc", [&](float w) { combo("ui.language", "auto", ui_langs, w); });
    row("video.show_fps", nullptr, [&](float w) { toggle("video.show_fps", config_show_fps(), w); });

    section("game.section.time");
    row("game.time_travel.sync", "game.time_travel.sync.desc", [&](float w) { toggle("game.time_travel_enabled", true, w); });
    if (!config_get_bool("game.time_travel_enabled", true)) {
        static int s_year = 2020, s_month = 1, s_day = 1, s_hour = 0, s_minute = 0;
        static uint64_t s_time_fields_gen = 0;
        const uint64_t gen = config_generation();
        if (s_time_fields_gen != gen) {
            const std::tm tm = local_tm_from_unix(game_clock_unix_seconds());
            s_year = tm.tm_year + 1900;
            s_month = tm.tm_mon + 1;
            s_day = tm.tm_mday;
            s_hour = tm.tm_hour;
            s_minute = tm.tm_min;
            s_time_fields_gen = gen;
        }
        const float gap = 8.0f * g_scale;
        row("game.time_travel.date", nullptr, [&](float w) {
            const float part = (w - gap * 2.0f) / 3.0f;
            bool changed = int_choice("day", s_day, 1, days_in_month(s_year, s_month), "%02d", part);
            ImGui::SameLine(0, gap);
            changed |= int_choice("month", s_month, 1, 12, "%02d", part);
            ImGui::SameLine(0, gap);
            changed |= int_choice("year", s_year, 2000, 2060, "%d", part);
            if (changed) {
                s_day = std::min(s_day, days_in_month(s_year, s_month));  // 31 March -> February: its last day
                store_custom_game_time(s_year, s_month, s_day, s_hour, s_minute);
            }
        });
        row("game.time_travel.time", nullptr, [&](float w) {
            const float part = (w - gap) / 2.0f;
            bool changed = int_choice("hour", s_hour, 0, 23, "%02d", part);
            ImGui::SameLine(0, gap);
            changed |= int_choice("minute", s_minute, 0, 59, "%02d", part);
            if (changed) store_custom_game_time(s_year, s_month, s_day, s_hour, s_minute);
        });
        row("game.clock_speed", "game.clock_speed.desc", [&](float w) {
            combo("game.clock_speed", "1",
                  {{"0", tr("game.clock_speed.stopped")}, {"1", tr("game.clock_speed.real")},
                   {"2", "2×"}, {"4", "4×"}, {"12", trf("game.clock_speed.day", "2 h")},
                   {"24", trf("game.clock_speed.day", "1 h")}, {"60", "60×"}},
                  w);
        });
        {
            const std::tm now_tm = local_tm_from_unix(game_clock_unix_seconds());
            char when[64];
            std::snprintf(when, sizeof when, "%04d-%02d-%02d %02d:%02d", now_tm.tm_year + 1900, now_tm.tm_mon + 1,
                          now_tm.tm_mday, now_tm.tm_hour, now_tm.tm_min);
            ImGui::PushTextWrapPos(0);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kHzSubtext), "%s",
                               trf("game.time_travel.island_now", when).c_str());
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0, 6 * g_scale));
        }
    }
}

bool lsfg_available() {
    // lsfg-vk installs an implicit Vulkan layer manifest.
    std::error_code ec;
    std::string home = std::getenv("HOME") ? std::getenv("HOME") : "";
    for (const std::string& d : {std::string("/usr/share/vulkan/implicit_layer.d"),
                                 std::string("/etc/vulkan/implicit_layer.d"),
                                 home + "/.local/share/vulkan/implicit_layer.d"}) {
        if (!fs::is_directory(d, ec)) continue;
        for (auto& e : fs::directory_iterator(d, ec))
            if (e.path().filename().string().find("lsfg") != std::string::npos) return true;
    }
    return false;
}

// A heading over a group of rows: the title's face in the tabs' blue, dashes under it.
void section(const char* key) {
    ImGui::Dummy(ImVec2(0, 14 * g_scale));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImFont* f = g_fonts.large ? g_fonts.large : ImGui::GetFont();
    const float fs = f->FontSize * 0.94f, inset = kRowInset * g_scale;
    const ImVec2 ts = f->CalcTextSizeA(fs, FLT_MAX, 0, tr(key));
    dl->AddText(f, fs, p, kHzTabSel, tr(key));
    hz_dashes(dl, ImVec2(p.x - inset * 0.5f, p.y + ts.y + 4 * g_scale), ImGui::GetContentRegionAvail().x + inset,
              g_scale);
    ImGui::Dummy(ImVec2(ImGui::GetContentRegionAvail().x, ts.y + 8 * g_scale));
}

// A mod's heading on the Mods page: its rows fold under its name; folded or open, it stays so until the game closes.
bool fold_section(const char* name) {
    static std::map<std::string, bool> open;
    bool& o = open.try_emplace(name, true).first->second;
    ImGui::Dummy(ImVec2(0, 14 * g_scale));
    ImFont* f = g_fonts.large ? g_fonts.large : ImGui::GetFont();
    hz_fold_heading(name, name, &o, f, f->FontSize * 0.94f, kRowInset * g_scale, g_scale);
    page_nav_item();
    return o;
}

// The choice that matches the console, tagged as such ("1080p (TV mode) · console original").
std::string console(const char* key) { return std::string(tr(key)) + " · " + tr("common.console_tag"); }

// ---- Nextendo: server status and the Friends view of the Online page ------------------------------------------

namespace nxo = ::nx::nextendo;

// The status check runs on a worker thread (its HTTP requests take a moment); the page shows the last result.
struct StatusCheck {
    std::mutex mu;
    std::atomic<bool> running{false};
    bool done = false;
    bool rustendo = false;  // which server the last result is from: each has its own check
    nxo::ServiceStatus result;
    ::nx::rustendo::ServerStatus rustendo_result;
} g_status;

void status_check_start() {
    if (g_status.running.exchange(true)) return;
    std::thread([] {
        const bool rustendo = ::nx::rustendo::active();
        nxo::ServiceStatus s;
        ::nx::rustendo::ServerStatus rs;
        if (rustendo) rs = ::nx::rustendo::check_status();
        else s = nxo::check_service_status();
        std::lock_guard lk(g_status.mu);
        g_status.result = s;
        g_status.rustendo_result = rs;
        g_status.rustendo = rustendo;
        g_status.done = true;
        g_status.running = false;
    }).detach();
}

// One system's line: "Account service: OK" / "...: degraded (HTTP 502)" / "...: no answer". `any_answer`: any HTTP
// status means up (the game servers answer their root with an error page).
std::string status_line(const char* name_key, int http, bool any_answer, int& ok, int& total) {
    total++;
    std::string s = std::string(tr(name_key)) + ": ";
    if (http >= 200 && (any_answer || http < 300)) {
        ok++;
        return s + tr("online.server.ok");
    }
    if (http) return s + trf("online.server.degraded", std::to_string(http));
    return s + tr("online.server.down");
}

// Rustendo: each service as its status page shows it, then the game servers as seen from here.
std::string rustendo_status_text(const ::nx::rustendo::ServerStatus& s) {
    int ok = 0, total = 0;
    std::string lines;
    if (s.http != 200) {
        lines = status_line("online.server.rustendo", s.http, false, ok, total) + "\n";
    } else {
        for (const auto& svc : s.services) {
            total++;
            ok += svc.state == "operational";
            const char* key = svc.state == "operational" ? "online.server.ok"
                            : svc.state == "degraded"    ? "online.server.state.degraded"
                                                         : "online.server.state.outage";
            lines += svc.name + ": " + tr(key) + "\n";
        }
    }
    lines += status_line("online.server.game.here", s.game, true, ok, total);
    const char* overall = ok == total ? "online.server.operational" : ok ? "online.server.partial" : "online.server.offline";
    return std::string(tr(overall)) + "\n" + lines;
}

std::string status_text() {
    if (g_status.running) return tr("online.server.checking");
    std::lock_guard lk(g_status.mu);
    if (!g_status.done || g_status.rustendo != ::nx::rustendo::active()) return "";
    if (g_status.rustendo) return rustendo_status_text(g_status.rustendo_result);
    const nxo::ServiceStatus& s = g_status.result;
    int ok = 0, total = 0;
    std::string lines = status_line("online.server.health", s.health, false, ok, total) + "\n";
    if (s.account) lines += status_line("online.server.account", s.account, false, ok, total) + "\n";
    lines += status_line("online.server.game", s.game, true, ok, total);
    if (s.players >= 0) lines += "\n" + trf("online.server.players", std::to_string(s.players));
    const char* overall = ok == total ? "online.server.operational" : ok ? "online.server.partial" : "online.server.offline";
    return std::string(tr(overall)) + "\n" + lines;
}

// Friend actions (send a request, accept, decline) run on a worker thread too; their outcome shows on the Friends view.
struct FriendAction {
    std::mutex mu;
    std::atomic<bool> busy{false};
    std::string message;
} g_friend_action;

void friend_action(std::function<bool(std::string&)> fn, const char* done_key) {
    if (g_friend_action.busy.exchange(true)) return;
    std::thread([fn = std::move(fn), done_key] {
        std::string message;
        const bool ok = fn(message);
        std::lock_guard lk(g_friend_action.mu);
        g_friend_action.message = ok && message.empty() ? tr(done_key) : message;
        g_friend_action.busy = false;
    }).detach();
}

bool g_friends_view = false;  // the Online page shows the Friends view instead of its rows

std::string friend_state(const nxo::Friend& f) {
    if (f.status == 0) return tr("online.friends.offline");
    if (!f.app_id.empty() && std::strtoull(f.app_id.c_str(), nullptr, 16) == nxo::kAcnhTitleId)
        return tr(f.status == 2 ? "online.friends.acnh_online" : "online.friends.acnh");
    return tr(f.app_id.empty() ? "online.friends.online" : "online.friends.other_game");
}

// A line of the Friends view: the name and its state on the left, `buttons` (may be none) on the right.
void friend_line(const nxo::Friend& f, const std::string& state, const std::vector<std::pair<const char*, std::function<void()>>>& buttons) {
    ImGui::PushID(int(f.pid));
    const float avail = ImGui::GetContentRegionAvail().x;
    const float bw = 150.0f * g_scale, gap = ImGui::GetStyle().ItemSpacing.x;
    ImGui::BeginGroup();
    ImGui::TextUnformatted(f.name.c_str());
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.47f, 0.39f, 0.31f, 1.0f));
    ImGui::SetWindowFontScale(0.86f);
    ImGui::TextUnformatted(state.c_str());
    ImGui::SetWindowFontScale(1.0f);
    ImGui::PopStyleColor();
    ImGui::EndGroup();
    float x = avail - float(buttons.size()) * (bw + gap) + gap;
    for (const auto& [label, act] : buttons) {
        ImGui::SameLine(x);
        if (theme_button(tr(label), ImVec2(bw, 0)) && !g_friend_action.busy) act();
        page_nav_item();
        x += bw + gap;
    }
    ImGui::PopID();
    dashes();
}

void page_friends() {
    row("online.friends.back", nullptr, [&](float w) {
        if (theme_button(tr("online.friends.back"), ImVec2(w, 0))) g_friends_view = false;
        page_nav_item();
    });
    const nxo::Account acc = nxo::account();
    std::string add_desc;
    {
        std::lock_guard lk(g_friend_action.mu);
        add_desc = g_friend_action.busy ? tr("online.friends.sending") : g_friend_action.message;
    }
    if (add_desc.empty()) add_desc = trf("online.friends.add.desc", acc.friend_code.empty() ? "-" : acc.friend_code);
    row("online.friends.add", add_desc.c_str(), [&](float w) {
        static char code[40] = {};
        ImGui::SetNextItemWidth(w);
        ImGuiContext& ctx = *ImGui::GetCurrentContext();
        if (ctx.NavActivateId == ImGui::GetID("##friend_code") && ctx.NavInputSource == ImGuiInputSource_Gamepad)
            ctx.NavActivateFlags |= ImGuiActivateFlags_PreferInput;
        ImGui::InputTextWithHint("##friend_code", "SW-0000-0000-0000", code, sizeof code);
        page_nav_item();
        // under the code, in the value's column (the next line would start at the page's left edge)
        ImGui::SetCursorScreenPos(ImVec2(ImGui::GetItemRectMin().x, ImGui::GetItemRectMax().y + ImGui::GetStyle().ItemSpacing.y));
        if (theme_button(tr("online.friends.send"), ImVec2(w, 0)) && code[0] && !g_friend_action.busy) {
            const std::string c = code;
            friend_action([c](std::string& m) { return nxo::send_friend_request(c, m); }, "online.friends.sent");
            code[0] = 0;
        }
        page_nav_item();
    });
    const nxo::FriendLists lists = nxo::friend_lists_cached();
    if (!lists.loaded) {
        ImGui::TextWrapped("%s", tr("online.friends.loading"));
        return;
    }
    if (!lists.incoming.empty()) {
        section("online.friends.incoming");
        for (const auto& f : lists.incoming) {
            const uint64_t pid = f.pid;
            friend_line(f, tr("online.friends.wants"),
                        {{"online.friends.accept",
                          [pid] {
                              friend_action([pid](std::string& m) { return nxo::answer_friend_request(pid, true, m); },
                                            "online.friends.accepted");
                          }},
                         {"online.friends.decline", [pid] {
                              friend_action([pid](std::string& m) { return nxo::answer_friend_request(pid, false, m); },
                                            "online.friends.declined");
                          }}});
        }
    }
    if (!lists.outgoing.empty()) {
        section("online.friends.outgoing");
        for (const auto& f : lists.outgoing) friend_line(f, tr("online.friends.pending"), {});
    }
    section("online.friends.list");
    if (lists.friends.empty()) ImGui::TextWrapped("%s", tr("online.friends.none"));
    std::vector<nxo::Friend> sorted = lists.friends;  // online first, then by name
    std::stable_sort(sorted.begin(), sorted.end(), [](const nxo::Friend& a, const nxo::Friend& b) {
        if ((a.status != 0) != (b.status != 0)) return a.status != 0;
        return a.name < b.name;
    });
    for (const auto& f : sorted) friend_line(f, friend_state(f), {});
}

bool g_fix_link_view = false;  // the Online page shows the "Fix Save Linked Account" page instead of its rows

// B and the Back guide leave a view of the Online page first; false while they did.
bool back_closes() {
    if (g_page != kPageOnline || !(g_friends_view || g_fix_link_view)) return true;
    g_friends_view = g_fix_link_view = false;
    return false;
}

bool red_button(const char* text, float width) { return theme_button(text, ImVec2(width, 0), true); }

#if !defined(__ANDROID__)
// Everything the player should know before the fix, then the fix itself (save_unlink.h): the game restarts, the save
// is copied unaltered to backups/save-link-fix, and the online account link is cleared from every resident.
void page_fix_link() {
    row("online.friends.back", nullptr, [&](float w) {
        if (theme_button(tr("online.friends.back"), ImVec2(w, 0))) g_fix_link_view = false;
        page_nav_item();
    });
    section("online.fix_link");
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.42f, 0.42f, 1.0f));
    ImGui::TextWrapped("%s", tr("online.fix_link.experimental"));
    ImGui::PopStyleColor();
    ImGui::Spacing();
    ImGui::TextWrapped("%s", tr("online.fix_link.what"));
    section("online.fix_link.when_title");
    ImGui::TextWrapped("%s", tr("online.fix_link.when"));
    section("online.fix_link.warn_title");
    ImGui::TextWrapped("%s", tr("online.fix_link.warn"));
    section("online.fix_link.backup_title");
    ImGui::TextWrapped("%s", tr("online.fix_link.backup"));
    if (const std::string r = save_unlink::last_result(); !r.empty()) {
        section("online.fix_link.result_title");
        ImGui::TextWrapped("%s", r.c_str());
    }
    ImGui::Spacing();
    if (red_button(tr("online.fix_link.button"), ImGui::GetContentRegionAvail().x) && !save_unlink::request_restart())
        toast(tr("online.fix_link.fail"));  // request_restart returns only on failure
    page_nav_item();
}
#endif

// The live Rustendo server, or with "Custom server" on: the website (browser sign-in) and the game servers' address.
void rustendo_server_rows() {
    row("online.rustendo.custom", tr("online.rustendo.custom.desc"), [&](float w) {
        toggle("online.rustendo.custom", false, w);
    });
    if (config_get("online.rustendo.custom", "0") != "1") return;
    row("online.rustendo.api", tr("online.rustendo.api.desc"), [&](float w) {
        static char api[160] = {};
        static bool loaded = false;
        if (!loaded) {
            loaded = true;
            std::snprintf(api, sizeof api, "%s", ::nx::rustendo::api().c_str());
        }
        ImGui::SetNextItemWidth(w);
        ImGui::InputText("##rustendo_api", api, sizeof api);
        page_nav_item();
        if (ImGui::IsItemDeactivatedAfterEdit()) store("online.rustendo_api", api);
    });
    row("online.rustendo.server", tr("online.rustendo.server.desc"), [&](float w) {
        static char ip[96] = {};
        static bool loaded = false;
        if (!loaded) {
            loaded = true;
            std::snprintf(ip, sizeof ip, "%s", config_get("online.rustendo.server", "").c_str());
        }
        ImGui::SetNextItemWidth(w);
        ImGui::InputText("##rustendo_server", ip, sizeof ip);
        page_nav_item();
        if (ImGui::IsItemDeactivatedAfterEdit()) store("online.rustendo.server", ip);
    });
    row("online.rustendo.nat", tr("online.rustendo.nat.desc"), [&](float w) {
        static char ip[96] = {};
        static bool loaded = false;
        if (!loaded) {
            loaded = true;
            std::snprintf(ip, sizeof ip, "%s", config_get("online.rustendo.nat", "").c_str());
        }
        ImGui::SetNextItemWidth(w);
        ImGui::InputText("##rustendo_nat", ip, sizeof ip);
        page_nav_item();
        if (ImGui::IsItemDeactivatedAfterEdit()) store("online.rustendo.nat", ip);
    });
}

// Network mode: Local Only (no online server), Nextendo, or Rustendo (account, friends, server status).
// Local Play peer visits (docs/LOCAL_PLAY.md) follow their own switch in all of them.
void page_online() {
    const std::string mode = config_get("online.mode", "rustendo");
    const bool rustendo = mode == "rustendo", nextendo = mode == "nextendo" || rustendo;  // nextendo: any online server
    const nxo::Account acc = nxo::account();
    if (g_friends_view && nextendo && acc.signed_in) return page_friends();
    g_friends_view = false;
#if !defined(__ANDROID__)
    if (g_fix_link_view) return page_fix_link();
#endif
    section("tab.online");
    row("online.mode", tr("online.mode.desc"), [&](float w) {
        [[maybe_unused]] const float x = ImGui::GetCursorPosX();  // the control column, on the right
        combo("online.mode", "rustendo",
              {{"rustendo", tr("online.mode.rustendo")}, {"nextendo", tr("online.mode.nextendo")}, {"local", tr("online.mode.local")}},
              w);
#if !defined(__ANDROID__)
        // A save linked on another network (Rustendo, Pretendo, a console) refuses to load here: the red button,
        // under the dropdown in any mode, opens the page that explains the fix and runs it (save_unlink.h).
        ImGui::SetCursorPosX(x);
        if (red_button(tr("online.fix_link"), w)) g_fix_link_view = true;
        page_nav_item();
#endif
    });
    if (nextendo) {
        section(rustendo ? "online.section.rustendo" : "online.section.nextendo");
        if (!nxo::version_ok_for_nextendo()) {
            ImGui::TextWrapped("%s", tr("online.nextendo.need_303"));
        } else if (acc.signed_in) {
            std::string desc = trf("online.nextendo.signed_in", acc.username);
            if (!acc.friend_code.empty()) desc += "\n" + trf("online.nextendo.friend_code", acc.friend_code);
            // the game's only sign is a generic error
            desc += std::string("\n") + tr(rustendo ? "online.rustendo.requirements" : "online.nextendo.requirements");
            if (!nxo::last_error().empty()) desc += "\n" + nxo::last_error();  // e.g. a refused game token
            if (rustendo && !::nx::rustendo::cloud_error().empty()) desc += "\n" + ::nx::rustendo::cloud_error();
            row(rustendo ? "online.rustendo.account" : "online.nextendo.account", desc.c_str(), [&](float w) {
                if (theme_button(tr("online.nextendo.sign_out"), ImVec2(w, 0))) nxo::sign_out();
                page_nav_item();
            });
            const nxo::FriendLists lists = nxo::friend_lists_cached();
            int online = 0;
            for (const auto& f : lists.friends) online += f.status != 0;
            std::string fdesc = trf("online.friends.desc", std::to_string(online));
            if (!lists.incoming.empty()) fdesc += "\n" + trf("online.friends.desc.requests", std::to_string(lists.incoming.size()));
            row("online.friends", fdesc.c_str(), [&](float w) {
                if (theme_button(tr("online.friends.open"), ImVec2(w, 0))) g_friends_view = true;
                page_nav_item();
            });
        } else {
            std::string desc = rustendo ? std::string(tr("online.rustendo.requirements"))
                                        : std::string(tr("online.nextendo.desc")) + "\n" + tr("online.nextendo.requirements");
            if (nxo::client_id().empty()) desc += std::string("\n") + tr("online.nextendo.need_client_id");
            if (!nxo::last_error().empty()) desc += "\n" + nxo::last_error();
            row(rustendo ? "online.rustendo.account" : "online.nextendo.account", desc.c_str(), [&](float w) {
                const bool busy = nxo::sign_in_busy();
                if (theme_button(tr(busy ? "online.nextendo.signing_in"
                                        : rustendo ? "online.rustendo.sign_in" : "online.nextendo.sign_in"),
                                 ImVec2(w, 0)) &&
                    !busy)
                    nxo::sign_in_start();
                page_nav_item();
            });
            if (rustendo) rustendo_server_rows();
        }
        if (const std::string code = online_last_error(); !code.empty()) {
            const OnlineProblem p = online_problem(code);
            ImGui::TextWrapped("%s", trf("online.error.last", code).c_str());
            ImGui::TextWrapped("%s", tr(p == OnlineProblem::Login  ? (rustendo ? "online.error.login.rustendo" : "online.error.login")
                                        : p == OnlineProblem::Peer ? "online.error.peer"
                                                                   : "online.error.other"));
        }
        const std::string sdesc = status_text();  // asks whichever server is chosen
        row("online.server", sdesc.c_str(), [&](float w) {
            if (theme_button(tr(g_status.running ? "online.server.checking_button" : "online.server.check"), ImVec2(w, 0)))
                status_check_start();
            page_nav_item();
        });
    }
    section("online.section.local");
    const bool busy = ldn_enabled();  // held until the session ends (hle_ldn.cpp): no switch to touch
    row("online.enabled", tr(busy ? "online.enabled.busy" : "online.enabled.desc"), [&](float w) {
        if (busy) ImGui::TextDisabled("%s", tr("common.on"));
        else toggle("online.enabled", false, w);
    });
    if (config_get("online.enabled", "0") != "1") return;
    static bool checked = false;
    static std::string address;
    if (!checked) {  // once per session, as soon as it is on
        checked = true;
        address = ip_text(local_address());
        address_check_start(config_get("online.join"));
    }
    const LinkStatus s = link_status();
    {
        static bool shown = false;
        row("online.address", tr("online.address.desc"), [&](float w) {
            ImGui::TextUnformatted(shown ? address.c_str() : "\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2");
            const float half = (w - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
            if (theme_button(tr(shown ? "online.hide" : "online.show"), ImVec2(half, 0))) shown = !shown;
            page_nav_item();
            ImGui::SameLine();
            if (theme_button(tr("online.copy"), ImVec2(half, 0))) {
                ImGui::SetClipboardText(address.c_str());
                toast(tr("online.copied"));
            }
            page_nav_item();
        });
    }
    const AddressResult a = address_check_result();
    std::string join_text = tr("online.join.desc");
    switch (a.check) {
    case AddressCheck::Running: join_text = tr("online.join.running"); break;
    case AddressCheck::Bad: join_text = tr("online.join.bad"); break;
    case AddressCheck::NoAnswer: join_text = tr("online.join.no_answer"); break;
    case AddressCheck::Found: join_text = trf("online.join.found", a.island); break;
    case AddressCheck::Idle: break;
    }
    row("online.join", join_text.c_str(), [&](float w) {
        static char join[128] = {};
        static bool loaded = false;
        if (!loaded) {
            loaded = true;
            std::snprintf(join, sizeof join, "%s", config_get("online.join").c_str());
        }
        ImGui::SetNextItemWidth(w);
        ImGuiContext& ctx = *ImGui::GetCurrentContext();
        if (ctx.NavActivateId == ImGui::GetID("##online_join") && ctx.NavInputSource == ImGuiInputSource_Gamepad)
            ctx.NavActivateFlags |= ImGuiActivateFlags_PreferInput;
        if (ImGui::InputText("##online_join", join, sizeof join)) store("online.join", join);
        page_nav_item();
        if (ImGui::IsItemDeactivatedAfterEdit()) address_check_start(join);
        if (join[0]) {
            if (theme_button(tr("online.join.test"), ImVec2(w, 0))) address_check_start(join);
            page_nav_item();
        }
    });
    if (s.players > 0) ImGui::TextUnformatted(trf("online.players", std::to_string(s.players)).c_str());
}

void page_video() {
    // Essential settings stay visible. The Advanced toggle (session-only) reveals fine-tuning rows below.
    section("video.section.screen");
#if !defined(__ANDROID__)  // a phone's game is always the whole screen
    row("video.display", nullptr, [&](float w) {
        combo("video.fullscreen", "0", {{"0", tr("video.display.windowed")}, {"1", tr("video.display.fullscreen")}}, w);
    });
    if (config_get("video.fullscreen", "0") != "1")
        row("video.window_size", nullptr, [&](float w) {
            combo("video.window", "auto",
                  {{"auto", tr("common.auto")}, {"1280x720", "1280 × 720"}, {"1600x900", "1600 × 900"},
                   {"1920x1080", "1920 × 1080"}, {"2560x1440", "2560 × 1440"}, {"3840x2160", "3840 × 2160"}},
                  w);
        });
#endif
    row("video.vsync", "video.vsync.desc", [&](float w) { toggle("video.vsync", true, w); });

    section("video.section.picture");
    // The screen's own first: the picture drawn at the window's rows and in its shape.
    Choices resolutions = {{"window", tr("video.resolution.window")}, {"native", console("video.resolution.native")}};
#if defined(__ANDROID__)
    resolutions.insert(resolutions.begin(), {"auto", tr("video.resolution.auto")});
#endif
    // Below 540 for weak phones and integrated GPUs: blurrier, but the 3D scene's cost falls with the rows.
    for (const char* r : {"360", "432", "480", "540", "720", "900", "1080", "1440"})
        resolutions.push_back({r, std::string(r) + "p"});
    resolutions.push_back({"2160", "2160p (4K)"});
    row("video.resolution", "video.resolution.desc", [&](float w) {
        combo("video.resolution", plat::kDefaultResolution, resolutions, w);
    });
    row("video.aspect", "video.aspect.desc", [&](float w) {
        combo("video.aspect", plat::kDefaultAspect,
              {{"auto", tr("video.aspect.screen")}, {"16:9", console("video.aspect.original")}, {"16:10", "16:10"},
               {"4:3", "4:3"}, {"21:9", "21:9"}, {"32:9", "32:9"}, {"20:9", trf("video.aspect.phone", "20:9")},
               {"19.5:9", trf("video.aspect.phone", "19.5:9")}},
              w);
    });
    {   // What the two above give now: the 3D picture's rows and shape.
        const float s = nvn::uw_resolution(), k = nvn::uw_factor();
        const int rows = int(std::lround(s * (config_is_handheld() ? 720.0f : 1080.0f) * std::max(1.0f, 1.0f / k)));
        char now[160];
        std::snprintf(now, sizeof now, tr("video.picture.now"), int(std::lround(rows * 16.0f / 9.0f * k)), rows,
                      double(16.0f / 9.0f * k));
        // And the size it is shown at: the screen's rows that hold the picture's shape (bars elsewhere).
        uint32_t sw = 0, sh = 0;
        plat::screen_size(sw, sh);
        char shown[200] = {};
        if (sw && sh) {
            const double aspect = 16.0 / 9.0 * k;
            const int out_h = int(std::min(double(sh), double(sw) / aspect) + 0.5), out_w = int(out_h * aspect + 0.5);
            if (std::abs(out_h - rows) <= 2)
                std::snprintf(shown, sizeof shown, tr("video.picture.screen_size"), out_w, out_h);
            else if (out_h < rows)
                std::snprintf(shown, sizeof shown, tr("video.picture.downscaled"), out_w, out_h);
            else {
                const bool fsr = config_get("video.upscaler", plat::kDefaultUpscaler) == "fsr";
                std::snprintf(shown, sizeof shown, tr("video.picture.upscaled"), out_w, out_h,
                              tr(fsr ? "video.upscaler.fsr" : "video.upscaler.linear"));
            }
        }
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.35f, 0.55f, 0.35f, 1));
        ImGui::TextWrapped("%s", now);
        if (shown[0]) ImGui::TextWrapped("%s", shown);
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0, 4 * g_scale));
    }
    row("video.mode", nullptr, [&](float w) {
        combo("video.mode", "docked", {{"docked", console("video.render.docked")}, {"handheld", tr("video.render.handheld")}}, w);
    });

    section("video.section.performance");
    row("video.preset", "video.preset.desc", [&](float w) {
        combo("video.preset", "custom",
              {{"custom", tr("video.preset.custom")}, {"quality", tr("video.preset.quality")},
               {"balanced", tr("video.preset.balanced")}, {"low", tr("video.preset.low")}},
              w);
    });
    row("video.framerate", "video.framerate.desc", [&](float w) {
        // No choice yet: 30, as config.cpp applies.
        combo("video.frame_rate", "30",
              {{"30", console("video.framerate.30")}, {"60", tr("video.framerate.60")}}, w);
    });
    // Anti-aliasing method stays essential; its quality knobs live under Advanced.
    const std::string temporal = config_get("video.temporal", "off"), aa = config_get("video.antialiasing", "off");
#if defined(_WIN32)
    const bool nvidia = nvn::gpu_is_nvidia();
    const std::string method = temporal != "off" ? temporal : aa == "fxaa" ? "fxaa" : "off";
#else
    const bool nvidia = false;
    const std::string method = aa == "fxaa" ? "fxaa" : "off";
#endif
    row("video.aa", "video.aa.desc", [&](float w) {
        Choices methods;
#if defined(_WIN32)
        if (nvidia || method == "dlaa") methods.push_back({"dlaa", tr("video.aa.dlss")});
        methods.push_back({"fsr", tr("video.aa.fsr")});
#endif
        methods.push_back({"fxaa", tr("video.aa.fxaa")});
        methods.push_back({"off", console("video.aa.off")});
        // DLSS and FSR are read live; the restart note follows FXAA's video.antialiasing
        choice("video.antialiasing", method, methods, w, [&](const std::string& m) {
            const bool temporal_m = m == "dlaa" || m == "fsr";
            store("video.temporal", temporal_m ? m : "off");
            if (m == "fxaa") store("video.antialiasing", "fxaa");
            else if (aa == "fxaa") store("video.antialiasing", "off");  // supersampling kept otherwise
            if (!temporal_m && config_get("video.frame_gen", "off") == "fsr") store("video.frame_gen", "off");
        });
    });
    // Built-in (nvn_framegen.cpp) always; lsfg-vk when it is installed (or already chosen).
    bool lsfg = lsfg_available();
    const char* fg_default = "off";  // nvn_framegen.cpp
    std::string fg = config_get("video.frame_gen", fg_default);
    Choices fg_choices = {{"off", console("video.framegen.off")}, {"builtin", tr("video.framegen.builtin")}};
    if (lsfg || fg == "lsfg") fg_choices.push_back({"lsfg", tr("video.framegen.lsfg")});
#if defined(_WIN32)
    // AMD FSR 3 (nvn_temporal.cpp): needs DLSS or FSR anti-aliasing (their depth and motion vectors).
    const bool temporal_on = config_get("video.temporal", "off") != "off";
    if (temporal_on || fg == "fsr") fg_choices.push_back({"fsr", tr("video.framegen.fsr")});
    const bool fsr3 = true;
#else
    const bool temporal_on = false, fsr3 = false;  // builtin.only offers FSR 3: not here
#endif
    const char* fg_desc = fg == "lsfg"  ? (lsfg ? "video.framegen.desc" : "video.framegen.missing")
                          : fg == "fsr" ? (temporal_on ? "video.framegen.fsr.desc" : "video.framegen.fsr.needs")
                                        : temporal_on || !fsr3 ? "video.framegen.builtin.desc" : "video.framegen.builtin.only";
    row("video.framegen", fg_desc, [&](float w) { combo("video.frame_gen", fg_default, fg_choices, w); });

    section("video.section.advanced");
    static bool show_advanced = false;
    row("video.advanced", "video.advanced.desc", [&](float w) { draw_toggle_pill(show_advanced, w); });
    if (!show_advanced) return;

    // Upscaling quality, supersampling, HDR, filtering, legacy FSR 1, GPU / shaders — tweak only if needed.
    section("video.section.aa");
    if (method != "fxaa")
        row("video.supersample", "video.supersample.desc", [&](float w) {
            combo("video.antialiasing", "off",
                  {{"off", tr("video.supersample.native")}, {"ssaa15", tr("video.supersample.15")}, {"ssaa2", tr("video.supersample.2")}}, w);
        });
    if (method == "dlaa" || method == "fsr") {
        row("video.upscale", "video.upscale.desc", [&](float w) {
            combo("video.upscale", "native",
                  {{"native", tr(method == "dlaa" ? "video.upscale.dlaa" : "video.upscale.native")},
                   {"quality", tr("video.upscale.quality")}, {"balanced", tr("video.upscale.balanced")},
                   {"performance", tr("video.upscale.performance")}, {"ultra", tr("video.upscale.ultra")}},
                  w);
        });
        if (method == "dlaa")  // nvn_temporal_dlss.cpp
            row("video.dlss_model", "video.dlss_model.desc", [&](float w) {
                combo("video.dlss_model", "4.5", {{"4.5", tr("video.dlss_model.45")}, {"4", tr("video.dlss_model.4")}}, w);
            });
        if (method == "fsr")
            row("video.fsr_version", nullptr, [&](float w) {
                combo("video.fsr_version", "auto", {{"auto", tr("video.fsr_version.auto")}, {"3", tr("video.fsr_version.3")}}, w);
            });
        // FSR's own RCAS, or ours after DLSS (nvn_temporal.cpp)
        row("video.sharpness", nullptr, [&](float w) { slider("video.temporal_sharpness_pct", 0, 100, 60, "%d%%", w); });
    }
    row("video.hdr", "video.hdr.desc", [&](float w) {
        combo("video.hdr", "off", {{"off", tr("video.hdr.off")}, {"scrgb", "scRGB"}, {"hdr10", "HDR10"}}, w);
    });
    if (config_get("video.hdr", "off") != "off") {  // read live by the present pass (nvn_present.cpp)
        row("video.hdr_tonemap", "video.hdr_tonemap.desc", [&](float w) {
            combo("video.hdr_tonemap", "hdr", {{"hdr", tr("video.hdr_tonemap.hdr")}, {"renodrt", tr("video.hdr_tonemap.renodrt")}, {"vanilla", tr("video.hdr_tonemap.vanilla")}}, w);
        });
        row("video.hdr_peak", "video.hdr_peak.desc", [&](float w) { slider("video.hdr_peak_nits", 400, 4000, 1000, "%d nits", w); });
        row("video.hdr_game", "video.hdr_game.desc", [&](float w) { slider("video.hdr_game_nits", 80, 500, 203, "%d nits", w); });
        row("video.hdr_ui", "video.hdr_ui.desc", [&](float w) { slider("video.hdr_ui_nits", 80, 500, 203, "%d nits", w); });
        row("video.hdr_gamma", "video.hdr_gamma.desc", [&](float w) {
            combo("video.hdr_gamma", "2.2", {{"2.2", "2.2"}, {"srgb", "sRGB"}}, w);
        });
    }
    row("video.aniso", "video.aniso.desc", [&](float w) {
        combo("video.anisotropy", "game",
              {{"game", console("video.aniso.game")}, {"2", "2x"}, {"4", "4x"}, {"8", "8x"}, {"16", "16x"}}, w);
    });
    // Read live: low draws the shadow maps at half size (nvn_ultrawide.cpp), off skips them (nvn_draw.cpp).
    row("video.shadows", "video.shadows.desc", [&](float w) {
        combo("video.shadows", "on",
              {{"on", console("common.on")}, {"low", tr("video.shadows.low")}, {"off", tr("common.off")}}, w);
    });

    // FSR 1: a spatial upscale of the finished picture to a window larger than it (what DLSS and FSR do better).
    section("video.section.legacy");
    row("video.upscaler", "video.upscaler.desc", [&](float w) {
        combo("video.upscaler", plat::kDefaultUpscaler, {{"linear", tr("video.upscaler.linear")}, {"fsr", tr("video.upscaler.fsr")}}, w);
    });
    if (config_get("video.upscaler", plat::kDefaultUpscaler) == "fsr")
        row("video.fsr1_sharpness", nullptr, [&](float w) { slider("video.fsr_sharpness_pct", 0, 100, 80, "%d%%", w); });

#if !defined(__ANDROID__)  // one GPU in a phone
    row("video.gpu", nullptr, [&](float w) {
        combo("video.gpu", "auto",
              {{"auto", tr("common.auto")}, {"discrete", tr("video.gpu.discrete")}, {"integrated", tr("video.gpu.integrated")}}, w);
    });
#endif
    row("video.shaders", "video.shaders.desc", [&](float w) { toggle("video.shader_prepare", true, w); });
#if defined(__ANDROID__)
    row("video.async_shaders", "video.async_shaders.desc", [&](float w) { toggle("video.async_shaders", true, w); });
#else
    row("video.async_shaders", "video.async_shaders.desc", [&](float w) { toggle("video.async_shaders", false, w); });
#endif
#if defined(__ANDROID__)
    // Read live (thermal.cpp): no restart.
    row("video.thermal", "video.thermal.desc", [&](float w) {
        combo("video.thermal", "balanced",
              {{"performance", tr("video.thermal.performance")}, {"balanced", tr("video.thermal.balanced")},
               {"cool", tr("video.thermal.cool")}},
              w);
    });
    row("video.root_clocks", "video.root_clocks.desc", [&](float w) { toggle("video.root_clocks", false, w); });
    // Read when Vulkan is loaded (platform_android.cpp load_vulkan): a restart.
    row("video.gpu_driver", "video.gpu_driver.desc", [&](float w) {
        combo("video.gpu_driver", "auto",
              {{"auto", tr("common.auto")}, {"turnip", tr("video.gpu_driver.turnip")},
               {"system", tr("video.gpu_driver.system")}, {"custom", tr("video.gpu_driver.custom")}},
              w);
    });
    // A custom driver without moving files by hand: picked here, copied into drivers/ and chosen.
    static uint32_t s_driver_pick = 0;  // the request (plat::pick_result)
    row("video.gpu_driver.import", "video.gpu_driver.import.desc", [&](float w) {
        ImGui::BeginDisabled(s_driver_pick != 0);
        if (theme_button(tr("video.gpu_driver.import.button"), ImVec2(w, 0))) s_driver_pick = plat::import_gpu_driver();
        ImGui::EndDisabled();
        page_nav_item();
    });
    if (std::string answer; s_driver_pick && plat::pick_result(s_driver_pick, answer)) {
        s_driver_pick = 0;
        if (answer.rfind("ok:", 0) == 0) {
            store("video.gpu_driver", "custom");  // saved by store()
            toast(trf("video.gpu_driver.import.ok", answer.substr(3)));
        } else if (answer.rfind("error:", 0) == 0) {
            toast(trf("video.gpu_driver.import.failed", answer.substr(6)));
        }
    }
#endif
}

void page_audio() {
    row("audio.volume", nullptr, [&](float w) { slider("audio.volume", 0, 100, 100, "%d%%", w); });
    row("audio.reverb", "audio.reverb.desc", [&](float w) { toggle("audio.reverb", true, w); });
#if !defined(__ANDROID__)
    row("audio.surround", "audio.surround.desc", [&](float w) { toggle("audio.surround", false, w); });
#endif
    row("audio.background", nullptr, [&](float w) { toggle("audio.mute_background", false, w); });
}

// Keyboard bindings: the action, its config key and its default key (SDL scancode name).
struct Binding {
    const char* action;  // i18n key
    const char* key;     // input.key.<key>
    const char* def;
};
const Binding kBindings[] = {
    {"action.move", "move_up", "W"},      {"action.move", "move_down", "S"},   {"action.move", "move_left", "A"},
    {"action.move", "move_right", "D"},   {"action.camera", "cam_up", "I"},    {"action.camera", "cam_down", "K"},
    {"action.camera", "cam_left", "J"},   {"action.camera", "cam_right", "L"}, {"action.a", "a", "Space"},
    {"action.b", "b", "Left Shift"},      {"action.x", "x", "X"},              {"action.y", "y", "F"},
    {"action.l", "l", "Q"},               {"action.r", "r", "E"},              {"action.zl", "zl", "Z"},
    {"action.zr", "zr", "C"},             {"action.plus", "plus", "Return"},   {"action.minus", "minus", "Escape"},
    {"action.dpad", "dpad_up", "Up"},     {"action.dpad", "dpad_down", "Down"}, {"action.dpad", "dpad_left", "Left"},
    {"action.dpad", "dpad_right", "Right"},
    {"action.screenshot", "screenshot", "F12"},  // not a game button: ui.cpp (an HDR PNG with HDR on, nvn_screenshot.cpp)
};
int g_capturing = -1;
bool g_capturing_alt = false;  // the capture is for the action's second key (input.key2.<key>)
constexpr int kAltKeys = 22;   // the game buttons: the screenshot key has one only

// The direction a binding's key points, in quarter turns clockwise from up (kIconArrow's); -1 for none.
int arrow_turns(const char* key) {
    if (std::strstr(key, "_up")) return 0;
    if (std::strstr(key, "_right")) return 1;
    if (std::strstr(key, "_down")) return 2;
    if (std::strstr(key, "_left")) return 3;
    return -1;
}

void page_controls() {
    std::string name = plat::controller_name();
    row("controls.device", nullptr, [&](float w) {
        // A value: right-aligned on the row, with all the room the row's name leaves (nothing else is in it), "…" if
        // longer still.
        ImFont* f = g_fonts.large ? g_fonts.large : ImGui::GetFont();
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float left = ImGui::GetCurrentWindow()->ContentRegionRect.Min.x +
                           f->CalcTextSizeA(f->FontSize, FLT_MAX, 0, tr("controls.device")).x + 24.0f * g_scale;
        const float room = std::max(w, p.x + w - left - 22.0f * g_scale);  // hz_value keeps a chevron's room beside it
        const std::string full = name.empty() ? tr("controls.none") : name;
        const std::string shown = fit_value(full, room);
        const float h = ImGui::GetFrameHeight();
        value_text(ImVec2(p.x + w - room, p.y), room, h, shown, kHzText, false);
        ImGui::Dummy(ImVec2(w, h));
        if (shown != full && ImGui::IsItemHovered()) page_tooltip(full.c_str());
    });
    row("controls.layout", nullptr, [&](float w) {
        combo("input.layout", "console",
              {{"console", tr("controls.layout.console")}, {"xbox", tr("controls.layout.xbox")}}, w);
    });
    row("controls.glyphs", nullptr, [&](float w) {
        combo("controls.glyphs", "auto",
              {{"auto", tr("controls.glyphs.auto")}, {"switch", tr("controls.glyphs.switch")},
               {"xbox", tr("controls.glyphs.xbox")}, {"playstation", tr("controls.glyphs.playstation")}},
              w);
    });
    row("controls.rumble", nullptr, [&](float w) { toggle("input.rumble", true, w); });
#if defined(NX_RENHDRUM)
    row("controls.hd_rumble", "controls.hd_rumble.desc", [&](float w) { toggle("input.hd_rumble", true, w); });
#endif
#if !defined(__ANDROID__)
    row("controls.background", "controls.background.desc", [&](float w) { toggle("input.background", false, w); });
#endif
    row("controls.deadzone", nullptr, [&](float w) { slider("input.deadzone", 5, 50, 24, "%d%%", w); });
#if defined(__ANDROID__)
    // A controller whose X and Y arrive swapped (platform_android_input.cpp: swap_xy).
    row("controls.swap_xy", "controls.swap_xy.desc", [&](float w) { toggle("input.swap_xy", false, w); });
    // Phones: the on-screen controls instead of keyboard keys.
    row("controls.touch", "controls.touch.desc", [&](float w) { toggle("input.touch_controls", true, w); });
    row("controls.touch_opacity", nullptr, [&](float w) { slider("input.touch_opacity", 10, 100, 60, "%d%%", w); });
    row("controls.touch_size", nullptr, [&](float w) { slider("input.touch_size", 50, 150, 100, "%d%%", w); });
    row("controls.touch_run", "controls.touch_run.desc", [&](float w) { toggle("input.touch_run", true, w); });
    row("controls.touch_stick_hide", "controls.touch_stick_hide.desc",
        [&](float w) { toggle("input.touch_stick_hide", false, w); });
    if (plat::touch_group(0)) {
        row("controls.touch_rstick", "controls.touch_rstick.desc", [&](float w) {
            const ImVec2 d = ImGui::GetIO().DisplaySize;
            toggle("input.touch_rstick", plat::touch_right_stick_default(d.y > 0 ? d.x / d.y : 16.0f / 9.0f), w);
        });
        row("controls.touch_screen", "controls.touch_screen.desc", [&](float w) { toggle("input.touch_screen", true, w); });
        if (plat::touch_screen_enabled())
            row("controls.touch_stick_small", "controls.touch_stick_small.desc",
                [&](float w) { toggle("input.touch_stick_small", false, w); });
        row("controls.touch_layout", "controls.touch_layout.desc", [&](float w) {
            if (button(tr(g_touch_edit ? "controls.touch_layout.done" : "controls.touch_layout.edit"), w))
                g_touch_edit = !g_touch_edit;
        });
        if (g_touch_edit) touch_layout_editor();
    }
#else
    section("controls.keyboard");
    // A capture in progress: the next key pressed (ui.cpp) becomes the binding; Escape cancels.
    if (g_capturing >= 0) {
        int sc = ui_take_captured_key();
        const std::string prefix = g_capturing_alt ? "input.key2." : "input.key.";
        if (sc == SDL_SCANCODE_ESCAPE) {
            g_capturing = -1;
        } else if (sc == SDL_SCANCODE_BACKSPACE && g_capturing_alt) {  // no second key
            store(prefix + kBindings[g_capturing].key, "");
            g_capturing = -1;
        } else if (sc > 0) {
            store(prefix + kBindings[g_capturing].key, SDL_GetScancodeName(SDL_Scancode(sc)));
            g_capturing = -1;
        }
    }
    ImGui::TextDisabled("%s", tr("controls.alt_key.desc"));
    if (ImGui::BeginTable("keys", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        for (int k = 0; k < int(sizeof(kBindings) / sizeof(kBindings[0])); k++) {
            const Binding& b = kBindings[k];
            ImGui::PushID(k);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();  // centred on the key buttons beside it
            ImGui::TextUnformatted(tr(b.action));
            const float text_top = ImGui::GetItemRectMin().y;  // under the frame padding, not the row's top
            if (const int turns = arrow_turns(b.key); turns >= 0) {
                // A space after the name; as tall as the text's capitals and centred on them (Nunito: 0.517 and 0.483
                // of the line from its top). The picture is 222 x 174 of its 256 px (turned, 174 x 222).
                const float fs = ImGui::GetFontSize(), square = fs * 0.517f * 256.0f / 222.0f;
                const float w = square * (turns % 2 ? 222.0f : 174.0f) / 256.0f;
                ImGui::SameLine(0, ImGui::CalcTextSize(" ").x);
                const ImVec2 p = ImGui::GetCursorScreenPos();
                ImGui::Dummy(ImVec2(w, fs));
                hz_icon(ImGui::GetWindowDrawList(), kIconArrow, ImVec2(p.x + w * 0.5f, text_top + fs * 0.483f), square,
                        ImGui::GetColorU32(ImGuiCol_Text), turns);
            }
            for (int alt = 0; alt < 2; alt++) {
                ImGui::TableNextColumn();
                if (alt && k >= kAltKeys) continue;
                ImGui::PushID(alt);
                std::string cur = alt ? config_get(std::string("input.key2.") + b.key, "")
                                      : config_get(std::string("input.key.") + b.key, b.def);
                cur = cur.empty() ? "-" : ui_key_label(cur);  // the key as the keyboard's layout names it
                const bool capturing = g_capturing == k && g_capturing_alt == bool(alt);
                std::string text = capturing ? std::string(tr(alt ? "controls.press_key_alt" : "controls.press_key")) : cur;
                if (theme_button(text.c_str(), ImVec2(-1, 0))) {
                    g_capturing = k;
                    g_capturing_alt = alt;
                    ui_begin_key_capture();
                }
                page_nav_item();
                ImGui::PopID();
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (button(tr("controls.reset_keys"))) {
        for (const Binding& b : kBindings) set_config(std::string("input.key.") + b.key, b.def);
        for (int k = 0; k < kAltKeys; k++) set_config(std::string("input.key2.") + kBindings[k].key, "");
        save_settings();
        toast(tr("common.saved"));
    }
#endif
}

// Saves: what is there, backups, import/export (saves.h). Folder answers come from the platform's picker.
enum class Pick { None, Import, Export };
Pick g_pick = Pick::None;
uint32_t g_pick_id = 0;  // its request (plat::pick_result)
std::string g_confirm_import;  // a path waiting for the player's yes
std::string g_confirm_restore;

// After an import or a restore the running game must not save again (it would write the old island over the new
// one): the screen then only offers to quit. Also set by the game's own Island Backup restore (hle_olsc.cpp).
std::atomic<bool> g_must_quit{false};
// An import or a restore is changing the save files now: closing the window must not back up the new island.
std::atomic<bool> g_swapping{false};
struct Swapping {
    Swapping() { g_swapping = true; }
    ~Swapping() { g_swapping = false; }
};

void do_import(const std::string& from) {
    std::string err;
    bool changed = false;
    Swapping swapping;  // until g_must_quit is set
    const bool ok = saves::import_save(from, &err, &changed);
    if (changed) g_must_quit = true;  // also when it failed half way
    if (!ok) toast(trf("saves.import.fail", err));
}

double g_backups_listed = -100;  // when the Saves page last read the save and the backups (-100: at once)

// What the Saves page shows, read on threads of their own: the render thread draws it under the GPU lock, and these
// wait for the saves' lock (a backup being copied, 10-40 MB, holds it) or walk every drive (a drive waking up takes
// seconds). Never destroyed: a detached read may outlive exit.
struct SavesPageData {
    std::mutex lock;
    bool read = false, has = false;  // under lock, as the rest: a first read done; the save there
    std::string modified;
    std::vector<std::string> backups;
    bool scanned = false;  // a first scan done
    std::vector<saves::Found> found;
    std::atomic<bool> reading{false}, scanning{false};
};
SavesPageData& g_saves_page = *new SavesPageData;

// A list's line as the rows show one: its text at the left (a dimmed note after it), a button at the right with the
// text centred on it. Returns whether the button was pressed.
bool list_line(const char* text, const char* note, const char* action) {
    const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text);
    if (note) ImGui::SameLine(), ImGui::TextDisabled("%s", note);
    if (!action) return false;
    ImGui::SameLine(right - (ImGui::CalcTextSize(action).x + ImGui::GetStyle().FramePadding.x * 2));
    const bool pressed = theme_button(action);
    page_nav_item();
    return pressed;
}

// The island's players: the Switch users (users.cpp), one resident each. The game takes its user before its window
// opens (svc_account.cpp, preselected_user_storage), so a pick counts from the next start, as on the console.
void players_section(float bw) {
    static UserInfo next = user_boot();
    const UserInfo now = user_last_opened();
    auto pick = [&](const UserInfo& u) {
        user_set_next(u.lo, u.hi);
        next = u;
        if (u.lo != now.lo || u.hi != now.hi) toast(trf("saves.players.picked", u.nickname));
    };
    hz_subheading(tr("saves.players"), g_scale);
    ImGui::TextWrapped("%s", tr("saves.players.desc"));
    const auto all = users_all();
    for (const UserInfo& u : all) {
        const bool is_now = u.lo == now.lo && u.hi == now.hi, is_next = u.lo == next.lo && u.hi == next.hi;
        ImGui::PushID(int(u.lo));
        if (list_line(u.nickname.c_str(), is_now || is_next ? tr(is_now ? "saves.players.now" : "saves.players.next") : nullptr,
                      is_next ? nullptr : tr("saves.players.pick")))
            pick(u);
        ImGui::PopID();
    }
    ImGui::BeginDisabled(all.size() >= kMaxUsers);
    if (button(tr("saves.players.add"), bw))
        if (UserInfo u = user_create(); u.valid()) pick(u);
    ImGui::EndDisabled();
}

void page_saves() {
    SavesPageData& d = g_saves_page;
    if (!d.reading && ImGui::GetTime() - g_backups_listed > 2) {
        d.reading = true, g_backups_listed = ImGui::GetTime();
        std::thread([&d] {
            const bool has = saves::has_save();
            std::string modified = has ? saves::last_modified() : std::string();
            std::vector<std::string> backups = saves::list_backups();
            std::lock_guard lk(d.lock);
            d.read = true, d.has = has, d.modified = std::move(modified), d.backups = std::move(backups);
            d.reading = false;
        }).detach();
    }
    static double scanned = -100;
    if (!d.scanning && ImGui::GetTime() - scanned > 5) {
        d.scanning = true, scanned = ImGui::GetTime();
        std::thread([&d] {
            std::vector<saves::Found> found = saves::detect_emulator_saves();
            std::lock_guard lk(d.lock);
            d.scanned = true, d.found = std::move(found);
            d.scanning = false;
        }).detach();
    }
    bool read, has, scanned_once;
    std::string modified;
    std::vector<std::string> backups;
    std::vector<saves::Found> found;
    {
        std::lock_guard lk(d.lock);
        read = d.read, has = d.has, modified = d.modified, backups = d.backups;
        scanned_once = d.scanned, found = d.found;
    }
    row("saves.current", nullptr, [&](float w) {
        // row() centres a frame's height: the text's own height centred where that frame would be
        const std::string text = !read ? tr("saves.detected.scanning")
                                 : has ? trf("saves.last_modified", modified)
                                       : tr("saves.none");
        const float h = ImGui::CalcTextSize(text.c_str(), nullptr, false, w).y;
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + std::round((ImGui::GetFrameHeight() - h) * 0.5f));
        ImGui::TextWrapped("%s", text.c_str());
    });
    float bw = std::min(ImGui::GetContentRegionAvail().x, 300.0f * g_scale);
    if (button(tr("saves.open_folder"), bw)) {
        std::error_code ec;
        fs::create_directories(fs::u8path(saves::save_dir()), ec);
        plat::open_path(saves::save_dir());
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!has);
    if (button(tr("saves.backup"), bw)) {
        std::string err, name = saves::backup_now(&err);
        toast(name.empty() ? err : trf("saves.backup.ok", name));
        g_backups_listed = -100;  // the new one in the list now, not up to 2 s later
    }
    ImGui::EndDisabled();
    players_section(bw);
    ImGui::Dummy(ImVec2(0, 4 * g_scale));
    ImGui::TextWrapped("%s", tr("saves.import.desc"));
    ImGui::PushStyleColor(ImGuiCol_Text, kHzDanger);
    ImGui::TextWrapped("%s", tr("saves.import.warning"));
    ImGui::PopStyleColor();
    if (button(tr("saves.import"), bw)) {
        g_pick = Pick::Import;
        g_pick_id = plat::pick_path(false, tr("saves.pick_folder"));
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!has);
    if (button(tr("saves.export"), bw)) {
        g_pick = Pick::Export;
        g_pick_id = plat::pick_path(false, tr("saves.pick_folder"));
    }
    ImGui::EndDisabled();
    std::string picked;
    if (g_pick != Pick::None && plat::pick_result(g_pick_id, picked)) {
        Pick what = g_pick;
        g_pick = Pick::None;
        if (!picked.empty()) {
            if (what == Pick::Import) {
                std::string why;
                if (saves::looks_like_acnh_save(picked, &why))
                    g_confirm_import = picked;
                else
                    toast(trf("saves.import.fail", why));
            } else {
                std::string written, err;
                toast(saves::export_save(picked, &written, &err) ? trf("saves.export.ok", written)
                                                                 : trf("saves.export.fail", err));
            }
        }
    }
    hz_subheading(tr("saves.detected"), g_scale);
    if (found.empty()) ImGui::TextDisabled("%s", tr(scanned_once ? "saves.detected.none" : "saves.detected.scanning"));
    for (size_t k = 0; k < found.size(); k++) {
        ImGui::PushID(int(k));
        if (list_line(found[k].label.c_str(), nullptr, tr("saves.import"))) g_confirm_import = found[k].path;
        ImGui::PopID();
    }
    hz_subheading(tr("saves.backups"), g_scale);
    std::string island;  // list_backups gives "<island folder>/<backup>", grouped by island
    for (const std::string& b : backups) {
        const size_t slash = b.find('/');
        if (b.compare(0, slash, island) != 0) {
            island = b.substr(0, slash);
            ImGui::TextDisabled("%s", island.c_str());
        }
        ImGui::PushID(b.c_str());
        if (list_line(b.c_str() + slash + 1, nullptr, tr("saves.restore"))) g_confirm_restore = b;
        ImGui::PopID();
    }
    // Confirmations.
    if (!g_confirm_import.empty()) ImGui::OpenPopup("confirm_import");
    if (ImGui::BeginPopupModal("confirm_import", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        page_font_scale();
        ImGui::TextWrapped("%s", tr("saves.import.warning"));
        ImGui::TextDisabled("%s", g_confirm_import.c_str());
        if (button(tr("common.yes"))) {
            do_import(g_confirm_import);
            g_confirm_import.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        bool cancel = button(tr("common.cancel"));
        ImGui::SetItemDefaultFocus();
        if (cancel || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            g_confirm_import.clear(), ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (!g_confirm_restore.empty()) ImGui::OpenPopup("confirm_restore");
    if (ImGui::BeginPopupModal("confirm_restore", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        page_font_scale();
        ImGui::TextWrapped("%s", tr("saves.restore.confirm"));
        if (button(tr("common.yes"))) {
            std::string err;
            bool changed = false;
            Swapping swapping;
            const bool ok = saves::restore_backup(g_confirm_restore, &err, &changed);
            if (changed) g_must_quit = true;  // also when it failed half way
            if (!ok) toast(err);
            g_confirm_restore.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        bool cancel = button(tr("common.cancel"));
        ImGui::SetItemDefaultFocus();
        if (cancel || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            g_confirm_restore.clear(), ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

// A problem report (bug_report.h), written on a thread: zipping a long log takes a moment.
std::atomic<int> g_report{0};  // 0 none, 1 writing, 2 written, 3 failed
std::mutex g_report_lock;
std::string g_report_path;  // the .zip (or folder) written, or the error

void report_section() {
    static const bool failed_before = previous_session_failed();
    ImGui::Dummy(ImVec2(0, 10 * g_scale));
    dashes();
    ImGui::Dummy(ImVec2(0, 4 * g_scale));
    hz_subheading(tr("report.title"), g_scale);
    if (failed_before) ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kHzDanger), "%s", tr("report.prev_failed"));
    ImGui::TextWrapped("%s", tr("report.desc"));
    int state = g_report.load();
    if (state == 1) {
        ImGui::TextUnformatted(tr("report.working"));
        return;
    }
    if (button(tr("report.make"))) {
        g_report = 1;
        std::thread([] {
            std::string error, path = write_bug_report(error);
            std::lock_guard lk(g_report_lock);
            g_report_path = path.empty() ? error : path;
            g_report = path.empty() ? 3 : 2;
        }).detach();
    }
    std::string path;
    {
        std::lock_guard lk(g_report_lock);
        path = g_report_path;
    }
    if (state == 3) ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kHzDanger), "%s", trf("report.failed", path).c_str());
    if (state != 2) return;
    ImGui::TextWrapped("%s", trf("report.done", path).c_str());
    if (button(tr("report.show"))) {
        auto dir = fs::u8path(path).parent_path().u8string();
        plat::open_path(std::string(dir.begin(), dir.end()));
    }
    ImGui::SameLine();
#if !defined(__ANDROID__)
    if (button(tr("report.github"))) SDL_OpenURL("https://github.com/ProjectHorizons/Horizons/issues/new");
#endif
}

// The project's Discord server (also launcher/pages.cpp)
const char* const kDiscordUrl = "https://discord.gg/BfkxwynZBM";

// The end of the Online page. Rich Presence talks to the Discord desktop app (discord_presence.cpp): phones have none.
void presence_section() {
#if !defined(__ANDROID__)
    if (g_friends_view || g_fix_link_view) return;  // page_online showed a view of its own
    section("tab.discord");
    row("discord.presence", "discord.presence.desc", [&](float w) { toggle("discord.enabled", true, w); });
#endif
}

void page_about() {
    // The emblem, the name in the title font and the tagline under it.
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImFont* f = g_fonts.title ? g_fonts.title : ImGui::GetFont();
        const float fs = f->FontSize;
        const float logo = 64 * g_scale;
        const ImVec2 ns = f->CalcTextSizeA(fs, FLT_MAX, 0, NX_PRODUCT_NAME), ts = ImGui::CalcTextSize(NX_PRODUCT_TAGLINE);
        const float text_h = ns.y + ts.y, x = p.x + logo + 14 * g_scale;
        const float y = p.y + std::max(0.0f, (logo - text_h) * 0.5f);
        theme_emblem(dl, ImVec2(p.x + logo * 0.5f, p.y + logo * 0.5f), logo);
        dl->AddText(f, fs, ImVec2(x, y), kHzText, NX_PRODUCT_NAME);
        dl->AddText(ImVec2(x, y + ns.y), kHzSubtext, NX_PRODUCT_TAGLINE);
        ImGui::Dummy(ImVec2(ImGui::GetContentRegionAvail().x, std::max(logo, text_h)));
        ImGui::Dummy(ImVec2(0, 8 * g_scale));
    }
    ImGui::TextWrapped("%s", trf("about.version", NX_VERSION_STRING).c_str());
    ImGui::Dummy(ImVec2(0, 6 * g_scale));
    ImGui::TextWrapped("%s", tr("about.desc"));
    ImGui::Dummy(ImVec2(0, 6 * g_scale));
#if !defined(__ANDROID__)
    if (button(tr("discord.server"))) SDL_OpenURL(kDiscordUrl);
#else  // in the Discord app when it is installed
    if (button(tr("discord.server"))) plat::open_url_in_app(kDiscordUrl, "com.discord");
#endif
    ImGui::Dummy(ImVec2(0, 6 * g_scale));
    ImGui::TextWrapped("%s", tr("about.credits"));
    ImGui::TextWrapped("%s", tr("about.license"));
    report_section();
}

// The settings of the running Luau mods (modkit's game.settings): they apply as they change
void page_mods() {
    const size_t count = mods_setting_count();
    std::string mod;
    bool shown = true;
    for (size_t k = 0; k < count; k++) {
        const mk_setting s = mods_setting(k);
        if (mod != s.mod) {  // a mod's rows fold under its name
            mod = s.mod;
            shown = fold_section(s.mod);
        }
        if (!shown) continue;
        if (s.kind == MK_HEADING) {
            section(s.name);
            continue;
        }
        ImGui::PushID(int(k));
        row(s.name, s.info, [&](float w) {
            if (s.kind == MK_TOGGLE) {
                bool on = s.value != 0;
                if (draw_toggle_pill(on, w)) mods_set_setting(k, on), save_settings();
            } else if (s.kind == MK_NUMBER) {
                // Counts steps, and shows the value they make
                int v = int(std::lround((s.value - s.min) / s.step));
                char text[32];
                std::snprintf(text, sizeof text, "%.6g", s.value);
                if (slider_control(v, 0, int(std::lround((s.max - s.min) / s.step)), text, w)) mods_set_setting(k, s.min + v * s.step);
                if (ImGui::IsItemDeactivatedAfterEdit()) save_settings();
            } else {
                Choices choices;
                for (size_t o = 0; o < s.option_count; o++) choices.emplace_back(std::to_string(o), s.options[o]);
                combo_control(std::to_string(int(s.value)), choices, w, [&](const std::string& v) {
                    mods_set_setting(k, std::atoi(v.c_str()));
                    save_settings();
                });
            }
        });
        ImGui::PopID();
    }
    mk_time times[32];
    std::string spent;
    for (size_t k = 0, n = std::min(std::size(times), mods_times(times, std::size(times))); k < n; k++) {
        char text[96];
        std::snprintf(text, sizeof text, "%s%s %.2f ms", k ? "  ·  " : "", times[k].mod, times[k].ms);
        spent += text;
    }
    ImGui::TextDisabled("%s", spent.c_str());
    section("mods.making");
    row("mods.reload", "mods.reload.desc", [&](float w) { toggle("mods.reload", false, w); });
    if (!button(tr("common.reset"))) return;
    for (size_t k = 0; k < count; k++) mods_set_setting(k, mods_setting(k).initial);
    save_settings();
}

// Android without a controller: the screen is used by touch, so no keyboard keys are shown (the footer's hints, the
// PgUp / PgDn page buttons, "(Esc)" on the resume button); with a controller its buttons are.
// A finger dragged over a list scrolls it, as on any phone (ImGui alone scrolls with a wheel or the bar, so on a touch
// screen the rows below the first screenful could not be reached). Past a few pixels the press is no longer a tap:
// the item under the finger lets go, so lifting it does not press a button or open a list. Phones only.
void drag_scroll(bool horizontal) {
#if defined(__ANDROID__)
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left) || g_slider_held) return;
    if (!ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) return;
    const ImVec2 d = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left, 12.0f * g_scale);
    if (horizontal ? d.x == 0 : d.y == 0) return;
    ImGuiIO& io = ImGui::GetIO();
    if (ImGui::GetActiveID() != 0) ImGui::ClearActiveID();
    if (horizontal) ImGui::SetScrollX(ImGui::GetScrollX() - io.MouseDelta.x);
    else ImGui::SetScrollY(ImGui::GetScrollY() - io.MouseDelta.y);
#else
    (void)horizontal;
#endif
}

bool touch_only() {
#if defined(__ANDROID__)
    return plat::controller_kind().empty();
#else
    return false;
#endif
}

// The button names the hints show (the footer, "Back to the game (B)"): the keyboard's keys with no controller, else
// the controller's (or the chosen icon style's): the bottom face button confirms and the right one cancels.
struct NavNames {
    std::string tabs, move, ok, back, quit;  // quit: the controller's minus (View, Share), none on the keyboard
};
NavNames nav_names() {
    std::string style = config_get("controls.glyphs", "auto"), kind = plat::controller_kind();
    if (kind.empty()) return {"PgUp / PgDn", tr("nav.arrows"), "Enter", "Esc", ""};
    std::string k = style == "auto" ? kind : style;
    if (k == "playstation") return {"L1 / R1", "D-Pad", "X", "O", "Share"};
    if (k == "xbox") return {"LB / RB", "D-Pad", "A", "B", "View"};
    return {"L / R", "D-Pad", "A", "B", "−"};
}

// What A does in this language: nav.hint's word after "A" ("A  Select" in English), else "OK".
std::string choose_label() {
    const std::string h = tr("nav.hint");
    const size_t at = h.find("    A  ");
    if (at == std::string::npos) return "OK";
    const size_t from = at + 7, to = h.find("    ", from);
    return h.substr(from, to == std::string::npos ? std::string::npos : to - from);
}

bool g_quit_confirm = false;

}  // namespace

void settings_nav_item() { page_nav_item(); }  // theme_button draws its own focus

void settings_show_online() { g_show_online = true; }
void settings_must_quit() { g_must_quit = true; }
bool settings_quit_pending() { return g_must_quit; }
bool settings_swapping() { return g_swapping; }

bool settings_draw(float scale, const ThemeFonts& fonts, float opening) {
    g_scale = scale, g_fonts = fonts;
    if (g_show_online.exchange(false)) g_page = kPageOnline;
    const std::vector<int> pages = visible_pages();
    if (std::find(pages.begin(), pages.end(), g_page) == pages.end()) g_page = kPageGame;  // Mods went away
    static const bool cycle = std::getenv("NX_UI_CYCLE") != nullptr;  // tests: every page in turn, 10 s each
    if (cycle) g_page = pages[size_t(double(plat::monotonic_ns()) / 1e10) % pages.size()];
    static const char* page = std::getenv("NX_UI_PAGE");  // tests: the tab at that place (0 game, 1 video, ...)
    static bool paged = false;
    if (page && !paged) g_page = pages[size_t(std::clamp(std::atoi(page), 0, int(pages.size()) - 1))], paged = true;
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 ds = io.DisplaySize;
    static int last_page = -1;
    // A popup open last frame counts too: B closes it before this runs (ImGui's nav cancel), and must not close the
    // screen as well.
    static bool popup_last = false;
    const bool popup = popup_last || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
    const bool cancel_capture = g_capturing >= 0 && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false);
    if (cancel_capture) {
        g_capturing = -1;
        ui_cancel_key_capture();
        ImGui::ClearActiveID();
    }
    // Controller navigation: up and down through the page's items in reading order, then Quit; left and right to an
    // item beside the focused one in the same row; L / R change the tab.
    g_dpad_moved = false;
    if (!popup && g_capturing < 0 && !cancel_capture) {
        if (opening == 0.0f) g_nav_target = 0, g_nav_index = 0;
        const int direction = (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown, true) ? 1 : 0) -
                              (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp, true) ? 1 : 0);
        const int horizontal = (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight, true) ? 1 : 0) -
                               (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft, true) ? 1 : 0);
        ImGuiContext& ctx = *ImGui::GetCurrentContext();
        const bool editing = ctx.ActiveId && ctx.ActiveId == ctx.NavId;
        if (direction && g_nav_index == kQuitFocus) {
            if (direction < 0 && g_nav_count > 0) g_nav_target = g_nav_count - 1;
        } else if (direction && g_nav_count > 0) {
            const int next = g_nav_index + direction;
            g_nav_target = next < 0 ? 0 : next >= g_nav_count ? kQuitFocus : next;
            ImGui::ClearActiveID();
        } else if (direction > 0) {
            g_nav_target = kQuitFocus;
        }
        if (horizontal && !editing && g_nav_index >= 0 && g_nav_index < int(g_nav_positions.size())) {
            const ImVec2 origin = g_nav_positions[size_t(g_nav_index)];
            int neighbour = -1;
            float best = 1e30f;
            for (int i = 0; i < int(g_nav_positions.size()); ++i) {
                const ImVec2 q = g_nav_positions[size_t(i)];
                const float dx = (q.x - origin.x) * float(horizontal);
                if (dx > 1.0f && std::abs(q.y - origin.y) < 20.0f * scale && dx < best) neighbour = i, best = dx;
            }
            if (neighbour >= 0) g_nav_target = neighbour;
            g_dpad_moved = neighbour >= 0;
        }
        if (ctx.NavInputSource == ImGuiInputSource_Gamepad && !(editing && horizontal)) ImGui::NavMoveRequestCancel();
    }
    if (g_capturing < 0 && !popup) {  // the shoulder buttons (and PgUp / PgDn) change the tab from anywhere
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadL2, false) ||
            ImGui::IsKeyPressed(ImGuiKey_PageUp, false))
            g_page = page_after(g_page, -1);
        else if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadR2, false) ||
                 ImGui::IsKeyPressed(ImGuiKey_PageDown, false))
            g_page = page_after(g_page, 1);
    }
    g_slider_held = false;  // set again by a slider still held (slider)
    // The game dimmed, the card over it sliding into place as the screen opens. On a wide screen the card keeps the
    // reference's 16:9.
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), ds, rgb(20, 40, 60, 140));
    const float margin = 12.0f * scale, remaining = 1.0f - opening;
    const float slide = 18.0f * scale * remaining * remaining * remaining;
    const float card_w = std::min(ds.x - margin * 2, (ds.y - margin * 2) * 16.0f / 9.0f);
    const ImVec2 a(std::floor((ds.x - card_w) * 0.5f), margin + slide), b(a.x + card_w, ds.y - margin + slide);
    ImGui::SetNextWindowPos(a, ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(b.x - a.x, b.y - a.y), ImGuiCond_Always);
    const ImU32 colors[][2] = {
        {ImGuiCol_Text, kHzText}, {ImGuiCol_TextDisabled, kHzDim}, {ImGuiCol_FrameBg, kHzStrip},
        {ImGuiCol_FrameBgHovered, theme_mix(kHzStrip, kHzBarB, 0.5f)}, {ImGuiCol_FrameBgActive, kHzBarB},
        {ImGuiCol_PopupBg, kHzPage}, {ImGuiCol_Border, kHzDash}, {ImGuiCol_Header, kHzBarB},
        {ImGuiCol_HeaderHovered, kHzBarA}, {ImGuiCol_HeaderActive, kHzBarA}, {ImGuiCol_SliderGrab, kHzTabSel},
        {ImGuiCol_SliderGrabActive, kHzHeader}, {ImGuiCol_CheckMark, kHzTabSel}, {ImGuiCol_ScrollbarGrab, kHzDash},
        {ImGuiCol_ScrollbarGrabHovered, kHzBarA}, {ImGuiCol_ScrollbarGrabActive, kHzBarA},
        {ImGuiCol_ScrollbarBg, 0}, {ImGuiCol_ChildBg, 0}, {ImGuiCol_Separator, kHzDash},
        {ImGuiCol_NavCursor, kHzTabSel}, {ImGuiCol_ModalWindowDimBg, rgb(20, 40, 60, 110)}};
    for (const auto& c : colors) ImGui::PushStyleColor(ImGuiCol(c[0]), c[1]);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    bool open = true;
    ImGui::Begin("##settings", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                     ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float header_h = 160.0f * scale;
    const HzRect in = hz_card(dl, a, b, header_h, scale);
    g_card_right = in.max.x - 26.67f * scale;
    // The header: the tabs at the left, the wordmark at the right when there is room for it.
    {
        std::string l = "L", r = "R";
        const std::string style = config_get("controls.glyphs", "auto"), kind = plat::controller_kind();
        const std::string k = style == "auto" ? kind : style;
        if (kind.empty()) l = "PgUp", r = "PgDn";  // no controller: the keys that change the tab
        else if (k == "playstation") l = "L1", r = "R1";
        else if (k == "xbox") l = "LB", r = "RB";
        std::vector<int> icons;
        int at = 0;
        for (size_t i = 0; i < pages.size(); i++) {
            icons.push_back(kPages[pages[i]].icon);
            if (pages[i] == g_page) at = int(i);
        }
        const ImVec2 left(in.min.x + 24.0f * scale, in.min.y + 73.3f * scale);
        const int picked = hz_tabs(left, int(pages.size()), at, icons.data(), tr(kPages[g_page].key), l.c_str(),
                                   r.c_str(), scale, fonts);
        if (picked >= 0) g_page = pages[size_t(picked)];
        const float tabs_right = left.x + hz_tabs_width(int(pages.size()), l.c_str(), r.c_str(), scale);
        const float mark_w = 300.0f * scale;  // "Horizons" at 64 px, slanted, with room around it
        if (in.max.x - 20.0f * scale - mark_w > tabs_right + 24.0f * scale)
            hz_wordmark(dl, fonts, ImVec2(in.max.x - 20.0f * scale, in.min.y + 66.7f * scale), "Horizons", scale);
    }
    // The footer: the focused row's explanation (or a notice) at the left, the key guides at the right.
    const float guide_y = in.max.y - 33.3f * scale, footer_top = guide_y - 33.0f * scale;
    static float footer_extra = 0;  // a long explanation's lines above the footer (last frame's): the page ends above
    // The page: its rows in a column as wide as the reference's (853 px), centred; the margins keep the hand.
    {
        const float top = in.min.y + header_h + 14.0f * scale, w = in.max.x - in.min.x;
        const float list_w = std::min(853.3f * scale, w - 2 * 80.0f * scale);
        const float pad = std::max(24.0f * scale, (w - list_w) * 0.5f) + kRowInset * scale;
        ImGui::SetCursorScreenPos(ImVec2(in.min.x, top));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, 0));
        ImGui::BeginChild("##page", ImVec2(w, footer_top - footer_extra - top), ImGuiChildFlags_AlwaysUseWindowPadding,
                          ImGuiWindowFlags_NavFlattened | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
        ImGui::PopStyleVar();
        // Text and buttons between rows (explanations, links) in the rows' face at 26 px: a 20 px line reads small
        // beside them. Controls take their frame height from it too.
        if (fonts.large) ImGui::PushFont(fonts.large), page_font_scale();
        ImGui::Dummy(ImVec2(0, 11.3f * scale));
        if (last_page != g_page) {
            g_nav_target = 0;
            g_nav_index = 0;
            ImGui::SetScrollY(0);
            last_page = g_page;
        }
        g_nav_count = 0;
        g_nav_positions.clear();
        g_page_navigation = true;
        g_footer.clear();
        switch (g_page) {
            case kPageGame:
                section("tab.game");
                page_game();
                section("tab.saves");
                page_saves();
                section("tab.amiibo");
                settings_page_amiibo(g_scale);
                break;
            case kPageVideo: page_video(); break;
            case kPageAudio: page_audio(); break;
            case kPageControls:
                section("tab.controls");
                page_controls();
                break;
            case kPageOnline:
                page_online();
                presence_section();
                break;
            case kPageMods: page_mods(); break;
            default:
                section("tab.about");
                page_about();
                break;
        }
        g_page_navigation = false;
        ImGui::Dummy(ImVec2(0, 12.0f * scale));
        // Tests: NX_UI_SCROLL=<0..1> scrolls the page that far down (headless dumps show the rows further down).
        if (static const char* sc = std::getenv("NX_UI_SCROLL"); sc && ImGui::GetScrollMaxY() > 0)
            ImGui::SetScrollY(float(std::atof(sc)) * ImGui::GetScrollMaxY());
        drag_scroll();
        if (fonts.large) ImGui::SetWindowFontScale(1.0f), ImGui::PopFont();
        ImGui::EndChild();
    }
    {
        // From the right: what A does, Back (B), Quit; a phone without a controller taps them, with no key marks.
        const NavNames n = nav_names();
        const bool touch = touch_only();
        float right = in.max.x - 26.67f * scale, w = 0;
        if (!touch) {
            hz_key_guide(n.ok.c_str(), choose_label().c_str(), ImVec2(right, guide_y), scale, fonts, &w);
            right -= w + 6.0f * scale;
        }
        if (hz_key_guide(touch ? "" : n.back.c_str(), tr("common.back"), ImVec2(right, guide_y), scale, fonts, &w) &&
            back_closes())
            open = false;
        right -= w + 6.0f * scale;
        // Minus asks when let go, unless plus joined it (the combo that closes the screen).
        static bool minus_alone = false;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadBack, false)) minus_alone = !popup && g_capturing < 0;
        if (ImGui::IsKeyDown(ImGuiKey_GamepadStart)) minus_alone = false;
        const bool minus = minus_alone && ImGui::IsKeyReleased(ImGuiKey_GamepadBack);
        if (hz_key_guide(touch ? "" : n.quit.c_str(), tr("common.quit_game"), ImVec2(right, guide_y), scale, fonts, &w, true) ||
            minus)
            g_quit_confirm = true;
        action_nav_item(kQuitFocus);
        right -= w + 6.0f * scale;
#if defined(__ANDROID__)
        // A phone app is not quit and started again by hand easily: the game starts again from here.
        if (g_restart_note && hz_key_guide("", tr("common.restart_now"), ImVec2(right, guide_y), scale, fonts, &w)) {
            game_clock_save();  // a faster or stopped clock's last seconds (saved every 10 s otherwise)
            save_settings();
            plat::restart_app();
        }
        if (g_restart_note) right -= w + 6.0f * scale;
#endif
        std::string msg = g_footer;
        footer_extra = 0;
        ImU32 col = kHzSubtext;
        if (ImGui::GetTime() < g_toast_until) msg = g_toast, col = kHzTabSel;
        if (!msg.empty()) {
            // Two lines fit the footer: a longer text gets smaller until it fits them, down to the body's 20 px; past
            // that it grows up, and the page ends above it from the next frame (footer_extra), never cut.
            ImFont* f = fonts.large ? fonts.large : ImGui::GetFont();
            const float x = in.min.x + 26.67f * scale, wrap = right - 18.0f * scale - x;
            const float normal = f->FontSize * 0.784f, room = normal * 2, least = 20.0f * scale;
            float fs = normal;
            ImVec2 ts = f->CalcTextSizeA(fs, FLT_MAX, wrap, msg.c_str());
            while (ts.y > room && fs > least) {
                fs = std::max(least, fs * 0.92f);
                ts = f->CalcTextSizeA(fs, FLT_MAX, wrap, msg.c_str());
            }
            const float y = ts.y > room ? in.max.y - 8.0f * scale - ts.y : std::round(guide_y - ts.y * 0.5f);
            footer_extra = std::max(0.0f, footer_top - (y - 8.0f * scale));
            dl->AddText(f, fs, ImVec2(x, std::round(y)), col, msg.c_str(), nullptr, wrap);
        }
    }
    if (g_quit_confirm) ImGui::OpenPopup("quit");
    if (g_quit_confirm) {
        const float width = std::max(1.0f, std::min(400.0f * scale, ds.x - 32.0f * scale));
        ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0), ImVec2(width, ds.y));
    }
    if (ImGui::BeginPopupModal("quit", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::TextWrapped("%s", tr("common.quit_confirm"));
        ImGui::Dummy(ImVec2(0, 8.0f * scale));
        const float yes_w = std::max(90.0f * scale, ImGui::CalcTextSize(tr("common.yes")).x + 24.0f * scale);
        const float no_w = std::max(90.0f * scale, ImGui::CalcTextSize(tr("common.no")).x + 24.0f * scale);
        const float gap = 12.0f * scale;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (ImGui::GetContentRegionAvail().x - yes_w - no_w - gap) * 0.5f));
        if (theme_button(tr("common.yes"), ImVec2(yes_w, 0), true)) {
            game_clock_save();
            save_settings();
            olsc_backup_on_exit();  // as when the window is closed
            plat::exit_process(0);
        }
        ImGui::SameLine(0, gap);
        bool cancel = theme_button(tr("common.no"), ImVec2(no_w, 0));
        ImGui::SetItemDefaultFocus();
        if (cancel || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            g_quit_confirm = false, ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (g_must_quit) ImGui::OpenPopup("must_quit");
    if (ImGui::BeginPopupModal("must_quit", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::TextWrapped("%s", tr("saves.import.ok"));
        if (theme_button(tr("common.quit_game"), ImVec2(0, 0), true)) game_clock_save(), plat::exit_process(0);
        ImGui::EndPopup();
    }
    // Cancel (B / Escape) closes the screen when nothing else wants it (never after an import: see g_must_quit).
    if (g_capturing < 0 && !cancel_capture && !popup && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) &&
        (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) &&
        back_closes())
        open = false;
    if (g_must_quit) open = true;
    popup_last = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
    ImGui::End();
    ImGui::PopStyleColor(int(std::size(colors)));
    return open;
}

void settings_hint(float scale, float t) {
    // A pill at the bottom centre (the game's own loading mark is at the bottom right): it rises into place and
    // fades in, stays a while, and leaves faster than it came.
    constexpr float kIn = 0.45f, kStay = 7.0f, kOut = 0.25f;
    if (t < 0 || t > kIn + kStay + kOut) return;
    auto out_quart = [](float x) { return 1 - std::pow(1 - std::clamp(x, 0.0f, 1.0f), 4.0f); };
    float a, dy;
    if (t < kIn + kStay) {
        float e = out_quart(t / kIn);
        a = e, dy = (1 - e) * 12.0f;
    } else {
        float e = out_quart((t - kIn - kStay) / kOut);
        a = 1 - e, dy = e * 6.0f;
    }
    auto fade = [a](int r, int g, int b, int alpha) { return rgb(r, g, b, int(float(alpha) * a)); };
    ImGuiIO& io = ImGui::GetIO();
    const char* text = tr("app.hint_open");
    ImVec2 ts = ImGui::CalcTextSize(text);
    const float h = ts.y + 20.0f * scale, ir = h * 0.5f - 5.0f * scale, gap = 10.0f * scale, pad = 18.0f * scale;
    const float w = 5.0f * scale + ir * 2 + gap + ts.x + pad;
    ImVec2 p(std::floor((io.DisplaySize.x - w) * 0.5f), io.DisplaySize.y - h - 28.0f * scale + dy * scale);
    ImVec2 q(p.x + w, p.y + h);
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    for (int k = 3; k >= 1; k--) {  // a soft shadow below, made of widening layers
        float s = float(k) * 2.0f * scale;
        dl->AddRectFilled(ImVec2(p.x - s * 0.5f, p.y + s), ImVec2(q.x + s * 0.5f, q.y + s * 1.2f), fade(40, 30, 20, 18),
                          h * 0.5f + s);
    }
    dl->AddRectFilled(p, q, fade(245, 247, 225, 248), h * 0.5f);  // kHzPage, its edge kHzDash
    dl->AddRect(p, q, fade(237, 195, 160, 255), h * 0.5f, 0, 1.5f * scale);
    ImVec2 c(p.x + 5.0f * scale + ir, p.y + h * 0.5f);
    dl->AddCircleFilled(c, ir, fade(21, 145, 209, 255));  // kHzHeader
    theme_icon(dl, kIconGear, c, ir * 0.62f, fade(255, 255, 255, 255));
    dl->AddText(ImVec2(c.x + ir + gap, p.y + (h - ts.y) * 0.5f), fade(21, 22, 24, 255), text);  // kHzText
}

void hdr_panel_draw(float scale) {
    // A small see-through window in the top left corner with the Picture page's HDR settings (read live by the
    // present pass and the tonemap), so the picture stays in view while they move. The game keeps its input.
    g_scale = scale;
    ImGui::SetNextWindowPos(ImVec2(16.0f * scale, 16.0f * scale), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.72f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoNav;
    if (!ImGui::Begin("##hdr_panel", nullptr, flags)) {
        ImGui::End();
        return;
    }
    const float label_w = 150.0f * scale, w = 220.0f * scale;
    auto line = [&](const char* id, const char* label, const std::function<void()>& control) {
        ImGui::PushID(id);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(label);
        ImGui::SameLine(label_w);
        control();
        ImGui::PopID();
    };
    ImGui::TextUnformatted("HDR (F2)");
    if (config_get("video.hdr", "off") == "off" && !std::getenv("NX_HDR")) {
        ImGui::TextUnformatted(tr("video.hdr.off"));
        ImGui::End();
        return;
    }
    line("tm", tr("video.hdr_tonemap"), [&] {
        combo("video.hdr_tonemap", "hdr", {{"hdr", tr("video.hdr_tonemap.hdr")}, {"renodrt", tr("video.hdr_tonemap.renodrt")}, {"vanilla", tr("video.hdr_tonemap.vanilla")}}, w);
    });
    line("peak", tr("video.hdr_peak"), [&] { slider("video.hdr_peak_nits", 400, 4000, 1000, "%d nits", w); });
    line("game", tr("video.hdr_game"), [&] { slider("video.hdr_game_nits", 80, 500, 203, "%d nits", w); });
    line("ui", tr("video.hdr_ui"), [&] { slider("video.hdr_ui_nits", 80, 500, 203, "%d nits", w); });
    line("gamma", tr("video.hdr_gamma"), [&] { combo("video.hdr_gamma", "2.2", {{"2.2", "2.2"}, {"srgb", "sRGB"}}, w); });
    line("exp", tr("video.hdr_exposure"), [&] {
        // In steps of 0.05 stops.
        int v = int(std::lround(std::clamp(config_get_float("video.hdr_exposure", 0), -2.0f, 2.0f) * 20));
        const bool changed = hz_slider("##e", v, -40, 40, [](int i) {
            char b[24];
            std::snprintf(b, sizeof b, "%+.2f stops", double(i) / 20);
            return std::string(b);
        }, w, !g_dpad_moved, g_scale);
        page_nav_item();
        if (changed) {
            char b[16];
            std::snprintf(b, sizeof b, "%.2f", double(v) / 20);
            set_config("video.hdr_exposure", b);
        }
        if (ImGui::IsItemDeactivatedAfterEdit() || (changed && !ImGui::IsItemActive())) save_settings();
    });
    dashes();
    line("hi", tr("video.hdr_highlights"), [&] { slider("video.hdr_highlights", 0, 100, 50, "%d", w); });
    line("sh", tr("video.hdr_shadows"), [&] { slider("video.hdr_shadows", 0, 100, 50, "%d", w); });
    line("co", tr("video.hdr_contrast"), [&] { slider("video.hdr_contrast", 0, 100, 50, "%d", w); });
    line("sa", tr("video.hdr_saturation"), [&] { slider("video.hdr_saturation", 0, 100, 50, "%d", w); });
    line("te", tr("video.hdr_temperature"), [&] { slider("video.hdr_temperature", -100, 100, 0, "%d", w); });
    line("ti", tr("video.hdr_tint"), [&] { slider("video.hdr_tint", -100, 100, 0, "%d", w); });
    dashes();
    // The defaults: the game's own picture (tonemap HDR, scene and UI at 203 nits, gamma 2.2, no grading). The
    // display's peak stays: it describes the display, not the look.
    if (theme_button(tr("video.hdr_reset"))) {
        static const std::pair<const char*, const char*> kDefaults[] = {
            {"video.hdr_tonemap", "hdr"},     {"video.hdr_game_nits", "203"},   {"video.hdr_ui_nits", "203"},
            {"video.hdr_gamma", "2.2"},       {"video.hdr_exposure", "0.00"},   {"video.hdr_highlights", "50"},
            {"video.hdr_shadows", "50"},      {"video.hdr_contrast", "50"},     {"video.hdr_saturation", "50"},
            {"video.hdr_temperature", "0"},   {"video.hdr_tint", "0"},
        };
        for (const auto& [key, value] : kDefaults) set_config(key, value);
        save_settings();
    }
    ImGui::End();
}

}  // namespace nx::ui
