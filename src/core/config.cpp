#include "core/config.h"
#include "core/hle/hud.h"

#include <fstream>
#include <algorithm>
#include <map>

namespace core {

static std::string Trim(std::string s) {
    while (!s.empty() && std::isspace((unsigned char)s.back()))
        s.pop_back();
    size_t i = 0;
    while (i < s.size() && std::isspace((unsigned char)s[i]))
        i++;
    return s.substr(i);
}

bool Config::Load(const fs::path& ini) {
    std::ifstream f(ini);
    if (!f)
        return false;
    std::map<std::string, std::string> kv;
    std::string line, section;
    while (std::getline(f, line)) {
        if (!line.empty() && line[0] == '[') {
            section = Trim(line.substr(1, line.find(']') - 1));
            continue;
        }
        if (line.empty() || line[0] == ';' || line[0] == '#')
            continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        if (section == "keys") // [keys]: as they are (hle::keybinds reads them)
            keys[Trim(line.substr(0, eq))] = Trim(line.substr(eq + 1));
        else // keys are flat, except [mods] (mods.enabled) and [hud] (hud.minimap)
            kv[(section == "mods" ? "mods." : section == "hud" ? "hud." : "") + Trim(line.substr(0, eq))] = Trim(line.substr(eq + 1));
    }
    auto get_i = [&](const char* k, int& v) {
        if (kv.count(k))
            v = std::atoi(kv[k].c_str());
    };
    auto get_b = [&](const char* k, bool& v) {
        if (kv.count(k))
            v = kv[k] == "1" || kv[k] == "true";
    };
    auto get_p = [&](const char* k, fs::path& v) {
        if (kv.count(k) && !kv[k].empty())
            v = fs::u8path(kv[k]);
    };
    get_p("game_dir", game_dir);
    get_p("isos_dir", isos_dir);
    get_p("keys_dir", keys_dir);
    get_p("save_dir", save_dir);
    get_i("width", width);
    get_i("height", height);
    get_b("fullscreen", fullscreen);
    get_b("borderless", borderless);
    get_b("ultrawide", ultrawide);
    get_b("vsync", vsync);
    get_i("resolution_scale", resolution_scale);
    get_i("fps_limit", fps_limit);
    get_i("fps_target", fps_target);
    get_i("swap_interval", swap_interval);
    get_i("anti_aliasing", anti_aliasing);
    anti_aliasing = std::clamp(anti_aliasing, 0, 4);
    get_i("upscaler", upscaler);
    upscaler = std::clamp(upscaler, 0, 3);
    get_i("upscale_quality", upscale_quality);
    upscale_quality = std::clamp(upscale_quality, 0, 3);
    get_i("sharpness", sharpness);
    sharpness = std::clamp(sharpness, 0, 100);
    int sc = shader_compile;
    get_i("shader_compile", sc);
    shader_compile = u8(std::clamp(sc, 0, 2));
    int rn = renderer;
    get_i("renderer", rn);
    renderer = u8(std::clamp(rn, 0, 1));
    get_b("show_fps", show_fps);
    get_b("show_debug_overlay", show_debug_overlay);
    int a = int(audio), in = int(input);
    get_i("audio_backend", a);
    get_i("input_backend", in);
    get_i("camera_speed", camera_speed);
    get_i("button_layout", button_layout);
    button_layout = std::clamp(button_layout, 0, 1);
    get_i("left_deadzone", left_deadzone);
    left_deadzone = std::clamp(left_deadzone, 0, 50);
    get_i("right_deadzone", right_deadzone);
    right_deadzone = std::clamp(right_deadzone, 0, 50);
    get_i("mouse_camera", mouse_camera);
    mouse_camera = std::clamp(mouse_camera, 0, 2);
    get_i("mouse_sensitivity", mouse_sensitivity);
    mouse_sensitivity = std::clamp(mouse_sensitivity, 10, 500);
    get_b("keyboard_own_player", keyboard_own_player);
    camera_speed = std::clamp(camera_speed, 10, 200);
    audio = AudioBackend(std::clamp(a, 0, 2));
    input = InputBackend(std::clamp(in, 0, 1));
    get_i("volume", volume);
    volume = std::clamp(volume, 0, 100);
    get_b("mute", mute);
    get_b("docked", docked);
    get_i("language", language);
    get_i("log_level", log_level);
    get_b("bug_capture", bug_capture);
    get_b("stage_select", stage_select);
    if (kv.count("fxc_cs"))
        fxc_cs = kv["fxc_cs"];
    if (kv.count("skip_cs"))
        skip_cs = kv["skip_cs"];
    get_b("tex_updatesub", tex_updatesub);
    get_i("gmem_narrow", gmem_narrow);
    gmem_narrow = std::clamp(gmem_narrow, -1, 1);
    get_b("mods.enabled", mods_enabled);
    hud_off = 0;
    for (u32 p = 0; p < hle::hud::kPartCount; p++) {
        bool on = true;
        get_b(("hud." + std::string(hle::hud::kPartKeys[p])).c_str(), on);
        hud_off |= on ? 0 : 1u << p;
    }
    return true;
}

bool Config::Save(const fs::path& ini) const {
    std::ofstream f(ini);
    if (!f)
        return false;
    f << "[paths]\n"
      << "game_dir=" << game_dir.string() << "\n"
      << "isos_dir=" << isos_dir.string() << "\n"
      << "keys_dir=" << keys_dir.string() << "\n"
      << "save_dir=" << (user_save_dir.empty() ? save_dir : user_save_dir).string() << "\n"
      << "[video]\n"
      << "width=" << width << "\nheight=" << height << "\nfullscreen=" << fullscreen
      << "\nborderless=" << borderless << "\nultrawide=" << ultrawide << "\nvsync=" << vsync << "\nresolution_scale=" << resolution_scale
      << "\nfps_limit=" << fps_limit << "\nfps_target=" << fps_target << "\nswap_interval=" << swap_interval << "\nanti_aliasing=" << anti_aliasing
      << "\nupscaler=" << upscaler << "\nupscale_quality=" << upscale_quality << "\nsharpness=" << sharpness << "\nshader_compile=" << int(shader_compile) << "\nrenderer=" << int(renderer) << "\nshow_fps=" << show_fps << "\nshow_debug_overlay=" << show_debug_overlay
      << "\n[audio]\naudio_backend=" << int(audio) << "\nvolume=" << volume << "\nmute=" << mute << "\n[input]\ninput_backend="
      << int(input) << "\ncamera_speed=" << camera_speed << "\nbutton_layout=" << button_layout << "\nleft_deadzone=" << left_deadzone << "\nright_deadzone=" << right_deadzone << "\nmouse_camera=" << mouse_camera << "\nmouse_sensitivity=" << mouse_sensitivity << "\nkeyboard_own_player=" << keyboard_own_player << "\n[system]\ndocked=" << docked << "\nlanguage=" << language << "\nlog_level=" << log_level
      << "\n[mods]\nenabled=" << mods_enabled << "\n";
    f << "[hud]\n";
    for (u32 p = 0; p < hle::hud::kPartCount; p++)
        f << hle::hud::kPartKeys[p] << "=" << !(hud_off >> p & 1) << "\n";
    if (!keys.empty()) {
        f << "[keys]\n";
        for (const auto& [k, v] : keys)
            f << k << "=" << v << "\n";
    }
    if (bug_capture || stage_select || !fxc_cs.empty() || tex_updatesub || !skip_cs.empty() || gmem_narrow != -1) // (only written when on: release players never see the section)
        f << "[debug]\n" << (bug_capture ? "bug_capture=1\n" : "") << (stage_select ? "stage_select=1\n" : "")
          << (fxc_cs.empty() ? "" : "fxc_cs=" + fxc_cs + "\n") << (tex_updatesub ? "tex_updatesub=1\n" : "")
          << (skip_cs.empty() ? "" : "skip_cs=" + skip_cs + "\n")
          << (gmem_narrow == -1 ? "" : "gmem_narrow=" + std::to_string(gmem_narrow) + "\n");
    return bool(f);
}

} // namespace core
