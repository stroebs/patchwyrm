// patchwyrm-ui: a small window with the levels, the mixed-in input and meters.
// It does the work of `patchwyrm run`, so use one or the other.
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <imgui.h>
#include <imgui_impl_glfw.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>

#include "backend.hpp"
#include "patchwyrm/dsp.hpp"
#include "ui_render.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

constexpr float kMinDb = -60, kMaxDb = 12; // the slider's lowest position is silence
constexpr float kMeterFall = 30;           // dB per second

struct Channel {
    float db = 0;
    bool muted = false;
    float gain() const { return muted || db <= kMinDb ? 0.f : wyrm::db_to_gain(db); }
};

struct Settings {
    Channel app, mic;
    std::string input, input_name; // id and name; "" for none, "default" for the system default

    static fs::path file()
    {
        const auto env = [](const char* n) { const char* v = std::getenv(n); return std::string(v ? v : ""); };
#if defined(_WIN32)
        const wchar_t* base = _wgetenv(L"APPDATA");
        return base ? fs::path(base) / "Patchwyrm" / "ui.txt" : fs::path();
#elif defined(__APPLE__)
        return fs::path(env("HOME")) / "Library/Application Support/Patchwyrm/ui.txt";
#else
        const std::string x = env("XDG_CONFIG_HOME");
        return (x.empty() ? fs::path(env("HOME")) / ".config" : fs::path(x)) / "patchwyrm/ui.txt";
#endif
    }
    void load()
    {
        std::ifstream in(file());
        const auto level = [](const std::string& v) {
            const float db = std::strtof(v.c_str(), nullptr);
            return std::isfinite(db) ? std::clamp(db, kMinDb, kMaxDb) : 0.f;
        };
        for (std::string line; std::getline(in, line);) {
            const size_t eq = line.find('=');
            if (eq == line.npos) continue;
            const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
            if (k == "app-level") app.db = level(v);
            else if (k == "mic-level") mic.db = level(v);
            else if (k == "app-muted") app.muted = v == "1";
            else if (k == "mic-muted") mic.muted = v == "1";
            else if (k == "input") input = v;
            else if (k == "input-name") input_name = v;
        }
    }
    void save() const
    {
        std::error_code ignored; // losing the settings is no reason to stop the audio
        fs::create_directories(file().parent_path(), ignored);
        std::ofstream out(file(), std::ios::trunc);
        out << "app-level=" << app.db << "\nmic-level=" << mic.db << "\napp-muted=" << app.muted
            << "\nmic-muted=" << mic.muted << "\ninput=" << input << "\ninput-name=" << input_name << "\n";
    }
};

struct Meter {
    float db = -100;
    Clock::time_point clipped{};
    void update(std::atomic<float>& peak, float seconds)
    {
        const float now = wyrm::gain_to_db(peak.exchange(0.f));
        db = std::max(now, db - kMeterFall * seconds);
        if (now > -0.01f) clipped = Clock::now();
    }
    bool clipping() const { return Clock::now() - clipped < std::chrono::seconds(2); }
};

class App {
public:
    App() { settings_.load(); connect(); }
    ~App() { settings_.save(); }

    void frame()
    {
        const auto now = Clock::now();
        if (backend_ && now - checked_ > std::chrono::seconds(1)) {
            checked_ = now;
            if (!backend_->alive()) {
                backend_.reset();
                error_ = "The audio system or the driver stopped.";
            }
        }
        if (now - tried_ > std::chrono::seconds(2)) {
            if (!backend_) connect();
            else if (!input_error_.empty()) set_input();
        }
        if (dirty_ && now - changed_ > std::chrono::seconds(1)) {
            settings_.save();
            dirty_ = false;
        }

        const float seconds = ImGui::GetIO().DeltaTime;
        if (backend_) backend_->refresh_meters();
        app_meter_.update(shared_.peak_app, seconds);
        mic_meter_.update(shared_.peak_mic, seconds);
        out_meter_.update(shared_.peak_out, seconds);
        draw();
    }

private:
    void connect()
    {
        tried_ = Clock::now();
        backend_.reset();
        error_.clear();
        try {
            if (cable_exists())
                throw std::runtime_error("Patchwyrm is already running, perhaps as a service. Stop it to use this window.");
            apply_gains();
            auto b = make_backend(shared_);
            b->start("");
            b->levels_changed();
            backend_ = std::move(b);
        } catch (const std::exception& e) {
            error_ = e.what();
            return;
        }
        set_input();
    }
    void set_input()
    {
        tried_ = Clock::now();
        input_error_.clear();
        if (!backend_) return;
        const std::string& id = settings_.input;
        try {
            if (!id.empty() && id != "default") {
                const auto all = list_inputs();
                if (std::none_of(all.begin(), all.end(), [&](const InputDevice& d) { return d.id == id; })) {
                    backend_->start("");
                    throw std::runtime_error(settings_.input_name + " is not connected; waiting for it");
                }
            }
            backend_->start(id);
        } catch (const std::exception& e) {
            input_error_ = e.what();
        }
    }
    void apply_gains()
    {
        shared_.app_gain = settings_.app.gain();
        shared_.mic_gain = settings_.mic.gain();
    }
    void touch()
    {
        dirty_ = true;
        changed_ = Clock::now();
    }

    void draw()
    {
        const ImGuiViewport* v = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(v->WorkPos);
        ImGui::SetNextWindowSize(v->WorkSize);
        ImGui::Begin("Patchwyrm", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                               ImGuiWindowFlags_NoSavedSettings);
        const bool app_meter = !backend_ || backend_->has_app_meter();

        ImGui::TextUnformatted("Apps playing to Patchwyrm");
        channel("app", settings_.app, app_meter ? &app_meter_ : nullptr);
        ImGui::Spacing();
        ImGui::Spacing();

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Mixed-in input");
        ImGui::SameLine();
        picker();
        ImGui::BeginDisabled(settings_.input.empty());
        channel("mic", settings_.mic, &mic_meter_);
        ImGui::EndDisabled();
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        if (app_meter) {
            ImGui::TextUnformatted("What others hear");
            if (out_meter_.clipping()) {
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(1.f, .55f, .45f, 1.f), "Too loud: turn something down");
            }
            meter(out_meter_);
        }
        ImGui::Spacing();

        std::string status = !error_.empty() ? error_ : !input_error_.empty() ? input_error_ : shared_.problem();
        if (status.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::TextWrapped("%s", kReady);
        } else {
            status[0] = char(std::toupper(static_cast<unsigned char>(status[0])));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, .75f, .4f, 1.f));
            ImGui::TextWrapped("%s", status.c_str());
        }
        ImGui::PopStyleColor();
        ImGui::End();
    }

    void channel(const char* id, Channel& c, const Meter* m)
    {
        ImGui::PushID(id);
        const float mute = ImGui::CalcTextSize("Mute").x + ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x;
        ImGui::SetNextItemWidth(-mute - ImGui::GetStyle().ItemSpacing.x);
        bool changed = ImGui::SliderFloat("##level", &c.db, kMinDb, kMaxDb, c.db <= kMinDb ? "Silent" : std::fabs(c.db) < .05f ? "0 dB" : "%+.1f dB",
                                          ImGuiSliderFlags_AlwaysClamp);
        if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
            c.db = 0;
            changed = true;
        }
        ImGui::SetItemTooltip("Ctrl+click to type a level, right-click for 0 dB");
        ImGui::SameLine();
        changed |= ImGui::Checkbox("Mute", &c.muted);
        if (changed) {
            apply_gains();
            if (backend_) backend_->levels_changed();
            touch();
        }
        if (m) meter(*m);
        ImGui::PopID();
    }

    // -60 to 0 dB. The number beside it says the same without the colour.
    static void meter(const Meter& m)
    {
        const float number = ImGui::CalcTextSize("-00.0 dB").x + ImGui::GetStyle().ItemSpacing.x;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x - number, line = ImGui::GetTextLineHeight();
        const float height = std::floor(line * .5f), top = at.y + std::floor((line - height) / 2);
        const float part = std::clamp((m.db + 60) / 60, 0.f, 1.f);
        const ImU32 color = m.db > -1    ? IM_COL32(235, 95, 80, 255)
                            : m.db > -12 ? IM_COL32(230, 180, 70, 255)
                                         : IM_COL32(70, 190, 140, 255);
        auto* d = ImGui::GetWindowDrawList();
        d->AddRectFilled(ImVec2(at.x, top), ImVec2(at.x + width, top + height), ImGui::GetColorU32(ImGuiCol_FrameBg), 2);
        if (part > 0) d->AddRectFilled(ImVec2(at.x, top), ImVec2(at.x + width * part, top + height), color, 2);
        ImGui::Dummy(ImVec2(width, line));
        ImGui::SameLine();
        if (m.db > -60) ImGui::TextDisabled("%5.1f dB", m.db);
        else ImGui::TextDisabled("  quiet");
    }

    void picker()
    {
        const std::string current = settings_.input.empty()       ? "None"
                                    : settings_.input == "default" ? "System default"
                                                                   : settings_.input_name;
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (!ImGui::BeginCombo("##input", current.c_str())) return;
        if (ImGui::IsWindowAppearing()) {
            try {
                inputs_ = list_inputs();
            } catch (const std::exception&) {
                inputs_.clear(); // the status line already says what is wrong
            }
        }
        const auto choice = [&](const std::string& id, const std::string& name) {
            ImGui::PushID(id.c_str());
            if (ImGui::Selectable(name.c_str(), settings_.input == id)) {
                settings_.input = id;
                settings_.input_name = name;
                set_input();
                touch();
            }
            ImGui::PopID();
        };
        choice("", "None");
        choice("default", "System default");
        for (const auto& d : inputs_) choice(d.id, d.name);
        ImGui::EndCombo();
    }

#ifdef __linux__
    static constexpr const char* kReady = "Ready. Patchwyrm exists while this window is open.";
#else
    static constexpr const char* kReady = "Ready. Close this window to stop the mixed-in input; the levels stay.";
#endif

    Settings settings_;
    Shared shared_;
    std::unique_ptr<Backend> backend_;
    std::string error_, input_error_;
    std::vector<InputDevice> inputs_;
    Meter app_meter_, mic_meter_, out_meter_;
    bool dirty_ = false;
    Clock::time_point changed_{}, tried_{}, checked_{};
};

void load_font()
{
    // The system's own font, for device names in any language it covers.
    std::vector<std::string> fonts = {"/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
                                      "/usr/share/fonts/noto/NotoSans-Regular.ttf",
                                      "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                                      "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
                                      "/usr/share/fonts/TTF/DejaVuSans.ttf", "/System/Library/Fonts/SFNS.ttf"};
#ifdef _WIN32
    char windows[MAX_PATH] = {};
    if (GetWindowsDirectoryA(windows, MAX_PATH)) fonts = {std::string(windows) + "\\Fonts\\segoeui.ttf"};
#endif
    std::error_code e;
    for (const auto& f : fonts)
        if (fs::exists(f, e) && ImGui::GetIO().Fonts->AddFontFromFileTTF(f.c_str(), 16.f)) return;
    ImGui::GetIO().Fonts->AddFontDefault();
}

int fail(const char* text)
{
#ifdef _WIN32
    MessageBoxA(nullptr, text, "Patchwyrm", MB_ICONERROR);
#else
    std::fprintf(stderr, "patchwyrm-ui: %s\n", text);
#endif
    return 1;
}

} // namespace

int main()
{
    if (!glfwInit()) return fail("Cannot open a window: no display was found.");
    render_hints();
    glfwWindowHint(GLFW_SCALE_TO_MONITOR, GLFW_TRUE);
    glfwWindowHintString(GLFW_X11_CLASS_NAME, "patchwyrm");
    glfwWindowHintString(GLFW_X11_INSTANCE_NAME, "patchwyrm");
    glfwWindowHintString(GLFW_WAYLAND_APP_ID, "patchwyrm");
    GLFWwindow* window = glfwCreateWindow(440, 330, "Patchwyrm", nullptr, nullptr);
    if (!window) {
        glfwTerminate();
        return fail("Cannot open a window.");
    }
    glfwSetWindowSizeLimits(window, 340, 300, GLFW_DONT_CARE, GLFW_DONT_CARE);

    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ImGui::StyleColorsDark();
    auto& style = ImGui::GetStyle();
    float x = 1, y = 1;
    glfwGetWindowContentScale(window, &x, &y);
    style.WindowPadding = ImVec2(16, 14);
    style.FramePadding = ImVec2(8, 5);
    style.ItemSpacing = ImVec2(10, 7);
    style.FrameRounding = style.PopupRounding = style.GrabRounding = 4;
    style.WindowBorderSize = 0;
    style.GrabMinSize = 14;
    style.Colors[ImGuiCol_WindowBg] = ImVec4(.10f, .11f, .12f, 1.f);
    style.Colors[ImGuiCol_FrameBg] = ImVec4(.19f, .21f, .23f, 1.f);
    style.Colors[ImGuiCol_FrameBgHovered] = ImVec4(.24f, .27f, .29f, 1.f);
    style.Colors[ImGuiCol_FrameBgActive] = ImVec4(.27f, .31f, .33f, 1.f);
    style.Colors[ImGuiCol_SliderGrab] = style.Colors[ImGuiCol_CheckMark] = ImVec4(.27f, .75f, .55f, 1.f);
    style.Colors[ImGuiCol_SliderGrabActive] = ImVec4(.40f, .88f, .68f, 1.f);
    style.Colors[ImGuiCol_Header] = style.Colors[ImGuiCol_Button] = ImVec4(.20f, .42f, .34f, 1.f);
    style.Colors[ImGuiCol_HeaderHovered] = style.Colors[ImGuiCol_ButtonHovered] = ImVec4(.24f, .50f, .40f, 1.f);
    style.Colors[ImGuiCol_HeaderActive] = style.Colors[ImGuiCol_ButtonActive] = ImVec4(.28f, .58f, .46f, 1.f);
    style.Colors[ImGuiCol_TextDisabled] = ImVec4(.66f, .69f, .71f, 1.f);
    style.ScaleAllSizes(x);
    style.FontScaleDpi = x;
    load_font();
    if (!render_start(window)) return fail("Cannot draw in the window: the graphics system refused.");

    {
        App app;
        while (!glfwWindowShouldClose(window)) {
            // Hidden windows still need the checks, but not 30 frames a second.
            glfwWaitEventsTimeout(glfwGetWindowAttrib(window, GLFW_ICONIFIED) ? .5 : 1. / 30);
            render_new_frame();
            ImGui_ImplGlfw_NewFrame();
            ImGui::NewFrame();
            app.frame();
            ImGui::Render();
            render_present(window);
        }
    }
    render_stop();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();
    return 0;
}
