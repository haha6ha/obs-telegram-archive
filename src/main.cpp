// 程序入口：托盘图标和监控窗口
#include "app.h"

#include <windows.h>
#include <d3d11.h>
#include <objidl.h>
#include <shellapi.h>
#include <algorithm>
#include <ctime>
#include <fstream>
#include <thread>
#include <vector>
using std::max;
using std::min;
#include <gdiplus.h>

#include "imgui/imgui.h"
#include "imgui/imgui_impl_dx11.h"
#include "imgui/imgui_impl_win32.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

State g;
fs::path root, recordings;
#ifdef TEST
static const wchar_t* APP_ID = L"local_obs_stream_test";
#else
static const wchar_t* APP_ID = L"local_obs_stream";
#endif

static constexpr UINT WM_TRAY = WM_APP + 1, WM_SHOW = WM_APP + 2;
static constexpr size_t MAX_LOGS = 200;

static HWND window;
static HICON icon;
static std::thread recorder, uploader;

// ---------- 共用函数 ----------

std::string utf8(const fs::path& path) {
    auto text = path.u8string();
    return std::string(text.begin(), text.end());
}

double now_seconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void log(const std::string& message) {
    char time_text[32];
    time_t now = time(nullptr);
    tm local{};
    localtime_s(&local, &now);
    strftime(time_text, sizeof time_text, "[%Y-%m-%d %H:%M:%S] ", &local);
    std::lock_guard lock(g.mutex);
    std::ofstream(root / "log.txt", std::ios::app) << time_text << message << "\n";
    g.logs.push_back(time_text + message);
    if (g.logs.size() > MAX_LOGS) g.logs.pop_front();
}

static std::mutex config_mutex;  // 读和写不能同时进行

// 读取 config.ini 里所有“名称 = 值”
std::map<std::string, std::string> read_config() {
    std::lock_guard lock(config_mutex);
    std::map<std::string, std::string> config;
    std::ifstream file(root / "config.ini");
    auto trim = [](std::string s) {
        size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
        return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    };
    for (std::string line; std::getline(file, line);) {
        line = trim(line);
        size_t equals = line.find('=');
        if (line.empty() || line[0] == '#' || line[0] == ';' || equals == std::string::npos) continue;
        config[trim(line.substr(0, equals))] = trim(line.substr(equals + 1));
    }
    return config;
}

static const wchar_t* window_title() { return g.english ? L"OBS Archive" : L"OBS 存档"; }

static bool valid_port(int port) { return port >= 1 && port <= 65535; }

// 只允许不需要转义的字符，否则 OBS 和这里对推流码的理解可能不同
static bool valid_key(const std::string& key) {
    return !key.empty() && std::all_of(key.begin(), key.end(), [](unsigned char c) { return c < 128 && (isalnum(c) || c == '_' || c == '-'); });
}

static void load_settings() {
    auto config = read_config();
    // 没有选过语言时跟随系统
    const std::string& language = config["language"];
    g.english = language.empty() ? PRIMARYLANGID(GetUserDefaultUILanguage()) != LANG_CHINESE : language == "en";
    int mb = atoi(config["split_mb"].c_str());
    if (mb) g.split_size = std::clamp(mb, 1, 3999) * MB;
    int port = atoi(config["rtmp_port"].c_str());
    if (valid_port(port)) g.rtmp_port = port;
    if (valid_key(config["stream_key"])) g.stream_key = config["stream_key"];
}

// 修改 config.ini 里的一项，其他内容保持原样
static void write_config(const std::string& name, const std::string& value) {
    std::lock_guard lock(config_mutex);
    std::string text, entry = name + " = " + value;
    bool found = false;
    {
        std::ifstream file(root / "config.ini");
        for (std::string line; std::getline(file, line);) {
            size_t end = line.find_first_of(" \t=");
            if (end != std::string::npos && line.substr(0, end) == name) {
                line = entry;
                found = true;
            }
            text += line + "\n";
        }
    }
    if (!found) text += "\n" + entry + "\n";
    fs::path temporary = root / "config.ini.tmp";
    std::ofstream(temporary) << text;
    std::error_code ignored;
    fs::rename(temporary, root / "config.ini", ignored);
}

void set_split_mb(int mb) {
    mb = std::clamp(mb, 1, g.max_mb - 1);
    g.split_size = mb * MB;
    write_config("split_mb", std::to_string(mb));
}

// 上传位置的链接，发到收藏夹时为 me
static std::string chat_link() {
    auto config = read_config();
    std::string chat = config["chat"], topic = config["topic"];
    if (chat.empty() || chat == "me") return "me";
    if (chat.rfind("-100", 0) == 0)  // 私人频道的链接必须带一个编号
        return "https://t.me/c/" + chat.substr(4) + "/" + (topic.empty() ? "1" : topic);
    return "https://t.me/" + chat.substr(chat[0] == '@') + (topic.empty() ? "" : "/" + topic);
}

// 把链接、@用户名 或 me 存成上传位置。看不懂时返回 false
static bool set_chat(std::string text) {
    std::erase_if(text, [](unsigned char c) { return isspace(c); });
    text = text.substr(0, text.find('?'));
    for (const char* prefix : {"https://", "http://", "t.me/"})
        if (text.rfind(prefix, 0) == 0) text.erase(0, strlen(prefix));

    std::vector<std::string> parts;
    for (size_t start = 0; start <= text.size();) {
        size_t end = min(text.find('/', start), text.size());
        if (end > start) parts.push_back(text.substr(start, end - start));
        start = end + 1;
    }
    auto is_number = [](const std::string& s) { return !s.empty() && s.find_first_not_of("0123456789") == s.npos; };
    std::string chat, topic;
    size_t next = 1;
    if (parts.size() >= 2 && parts[0] == "c" && is_number(parts[1])) {
        chat = "-100" + parts[1];
        next = 2;
    } else if (!parts.empty() && parts[0] == "me") {
        chat = "me";
    } else if (!parts.empty() && parts[0].rfind("-100", 0) == 0 && is_number(parts[0].substr(1))) {
        chat = parts[0];
    } else if (!parts.empty()) {
        std::string name = parts[0].substr(parts[0][0] == '@');
        bool valid = name.size() >= 4 && std::all_of(name.begin(), name.end(), [](unsigned char c) { return isalnum(c) || c == '_'; });
        if (!valid) return false;
        chat = "@" + name;
    }
    if (chat.empty()) return false;
    if (parts.size() > next) {
        if (!is_number(parts[next]) || parts[next].size() > 9) return false;
        topic = parts[next];
    }
    write_config("chat", chat);
    write_config("topic", topic);
    g.chat_changed = true;
    return true;
}

static std::string format(const char* pattern, auto... values) {
    char text[256];
    snprintf(text, sizeof text, pattern, values...);
    return text;
}

static std::wstring wide(const std::string& text) {
    return fs::path(std::u8string(text.begin(), text.end())).wstring();
}

// ---------- 实时帧率和码率 ----------

struct Sample {
    double time;
    int64_t frames, video, audio;
};
static std::deque<Sample> samples;
static double fps, video_kbps, audio_kbps;

// 每秒调用一次，取最近 3 秒的平均值
static void measure() {
    samples.push_back({now_seconds(), g.frames, g.video_bytes, g.audio_bytes});
    if (samples.size() > 4) samples.pop_front();
    const Sample &a = samples.front(), &b = samples.back();
    double seconds = b.time - a.time;
    if (seconds <= 0) return;
    fps = (b.frames - a.frames) / seconds;
    video_kbps = (b.video - a.video) * 8 / 1000.0 / seconds;
    audio_kbps = (b.audio - a.audio) * 8 / 1000.0 / seconds;
}

// 上传速度和剩余时间
static std::string upload_detail() {
    double gb = 1073741824.0, sent = double(g.upload_sent), total = double(g.upload_total);
    double speed = sent / max(now_seconds() - g.upload_start, 0.001);
    std::string text = format("%.2f / %.2f GB    %.1f MB/s", sent / gb, total / gb, speed / 1048576);
    if (speed > 0) {
        int left = int((total - sent) / speed);
        text += format("    %s %d:%02d", tr("剩余", "left"), left / 60, left % 60);
    }
    return text;
}

// ---------- 托盘图标 ----------

static HICON make_icon() {
    Gdiplus::Bitmap image(64, 64, PixelFormat32bppARGB);
    Gdiplus::Graphics graphics(&image);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    Gdiplus::SolidBrush red(Gdiplus::Color(220, 50, 60));
    Gdiplus::Pen white(Gdiplus::Color(255, 255, 255), 5);
    graphics.FillEllipse(&red, 6, 6, 52, 52);
    graphics.DrawEllipse(&white, 6, 6, 52, 52);
    HICON result = nullptr;
    image.GetHICON(&result);
    return result;
}

static void tray(DWORD action) {
    NOTIFYICONDATAW data{sizeof data};
    data.hWnd = window;
    data.uID = 1;
    data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    data.uCallbackMessage = WM_TRAY;
    data.hIcon = icon;
    std::string text;
    {
        std::lock_guard lock(g.mutex);
        text = tr("录制：", "Recording: ") + tr(g.record_status);
        if (!g.codec.empty()) text += format("\n%s  %.0f fps  %.0f kbps", g.resolution.c_str(), fps, video_kbps);
        text += tr("\n上传：", "\nUpload: ") + tr(g.upload_status);
        if (!g.upload_name.empty() && g.upload_total)
            text += format(" %.0f%%", 100.0 * g.upload_sent / g.upload_total);
    }
    wcsncpy_s(data.szTip, wide(text).c_str(), _TRUNCATE);
    Shell_NotifyIconW(action, &data);
}

static void open(const fs::path& path) { ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL); }

// 打开 config.ini 所在的文件夹，并选中它
static void show_config() {
    fs::path config = root / "config.ini";
    if (!fs::exists(config)) return open(root);
    ShellExecuteW(nullptr, L"open", L"explorer.exe", (L"/select,\"" + config.wstring() + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
}

// 退出程序。还在串流或有文件没传完时先询问
static void request_exit() {
    static bool asking = false;
    if (asking) return;
    bool streaming;
    {
        std::lock_guard lock(g.mutex);
        streaming = !g.codec.empty();
    }
    int files = pending_count();
    if (streaming || files) {
        std::string text;
        if (streaming) text += tr("串流还没停止，退出后会停止录制。\n", "The stream is still running. Exiting stops the recording.\n");
        if (files)
            text += format(tr("还有 %d 个文件没上传完，下次启动会从头再传。\n", "%d file(s) not uploaded yet. They will be uploaded from the beginning next time.\n"), files);
        text += tr("\n确定要退出吗？", "\nExit anyway?");
        asking = true;
        int answer = MessageBoxW(window, wide(text).c_str(), window_title(), MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_SETFOREGROUND);
        asking = false;
        if (answer != IDYES) return;
    }
    PostQuitMessage(0);
}

static void show_menu() {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, 1, wide(tr("打开监控窗口", "Open window")).c_str());
    AppendMenuW(menu, MF_STRING, 2, wide(tr("打开日志", "Open log")).c_str());
    AppendMenuW(menu, MF_STRING, 3, wide(tr("打开录像文件夹", "Open recordings")).c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 4, wide(tr("退出", "Exit")).c_str());
    SetMenuDefaultItem(menu, 1, FALSE);
    POINT point;
    GetCursorPos(&point);
    SetForegroundWindow(window);  // 否则点别处时菜单不会消失
    int choice = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, point.x, point.y, 0, window, nullptr);
    DestroyMenu(menu);
    if (choice == 1) PostMessageW(window, WM_SHOW, 0, 0);
    if (choice == 2) open(root / "log.txt");
    if (choice == 3) open(recordings);
    if (choice == 4) request_exit();
}

// ---------- 画面。只在窗口显示时占用显卡 ----------

static ID3D11Device* device;
static ID3D11DeviceContext* context;
static IDXGISwapChain* swap_chain;
static ID3D11RenderTargetView* target;

static void release_target() {
    if (target) target->Release();
    target = nullptr;
}

static void create_target() {
    ID3D11Texture2D* buffer = nullptr;
    if (FAILED(swap_chain->GetBuffer(0, IID_PPV_ARGS(&buffer)))) return;
    device->CreateRenderTargetView(buffer, nullptr, &target);
    buffer->Release();
}

static void stop_drawing() {
    if (!device) return;
    ImGui_ImplDX11_Shutdown();
    release_target();
    swap_chain->Release();
    context->Release();
    device->Release();
    swap_chain = nullptr;
    context = nullptr;
    device = nullptr;
}

static bool start_drawing() {
    if (device) return true;
    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferCount = 2;
    desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.OutputWindow = window;
    desc.SampleDesc.Count = 1;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    for (auto type : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
        if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, type, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &desc,
                                                 &swap_chain, &device, nullptr, &context)))
            continue;
        create_target();
        ImGui_ImplDX11_Init(device, context);
        return true;
    }
    return false;
}

static const ImVec4 PURPLE{0xA7 / 255.0f, 0x1A / 255.0f, 1, 1}, MAGENTA{1, 0, 1, 1};
static const ImVec4 GRAY{0.66f, 0.62f, 0.72f, 1}, RED{1, 0.38f, 0.42f, 1};  // 说明文字、出错提示

static void apply_style(UINT dpi) {
    ImGuiStyle style;
    ImGui::StyleColorsDark(&style);
    float scale = dpi / 96.0f;
    style.WindowPadding = {18, 16};
    style.ItemSpacing = {10, 8};
    style.FramePadding = {10, 5};
    style.CellPadding = {6, 4};
    style.FrameRounding = 4;
    style.ChildRounding = 4;
    style.ScaleAllSizes(scale);
    style.FontScaleDpi = scale;
    style.FontSizeBase = 17;
    auto set = [&style](std::initializer_list<ImGuiCol> items, ImVec4 color) {
        for (ImGuiCol item : items) style.Colors[item] = color;
    };
    auto fade = [](ImVec4 color, float alpha) { return ImVec4(color.x, color.y, color.z, alpha); };
    set({ImGuiCol_WindowBg}, {0.075f, 0.055f, 0.100f, 1});
    set({ImGuiCol_ChildBg}, {0.045f, 0.030f, 0.065f, 1});
    set({ImGuiCol_Button, ImGuiCol_PlotHistogram}, PURPLE);
    set({ImGuiCol_ButtonHovered, ImGuiCol_ButtonActive, ImGuiCol_InputTextCursor, ImGuiCol_NavCursor}, MAGENTA);
    set({ImGuiCol_Separator, ImGuiCol_ScrollbarGrab}, fade(PURPLE, 0.7f));
    set({ImGuiCol_ScrollbarGrabHovered, ImGuiCol_ScrollbarGrabActive}, MAGENTA);
    set({ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive}, fade(PURPLE, 0.22f));
    set({ImGuiCol_TextSelectedBg}, fade(MAGENTA, 0.4f));
    ImGui::GetStyle() = style;
}

static void row(const char* name, const std::string& value) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextColored(GRAY, "%s", name);
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(value.empty() ? "—" : value.c_str());
}

static void port_row() {
    static int port = 0;
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(GRAY, tr("推流端口", "Stream port"));
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 4.5f);
    ImGui::InputInt("##port", &port, 0);
    if (ImGui::IsItemDeactivatedAfterEdit() && valid_port(port) && port != g.rtmp_port) {
        g.rtmp_port = port;
        g.rtmp_changed = true;
        write_config("rtmp_port", std::to_string(port));
    }
    if (!ImGui::IsItemActive()) port = g.rtmp_port;
    ImGui::SameLine();
    // OBS 里要填的服务器地址，可以选中复制，也可以点按钮
    static double copied = -10;
    std::string address = format("rtmp://127.0.0.1:%d/live", g.rtmp_port.load());
    ImGui::SetNextItemWidth(ImGui::CalcTextSize("rtmp://127.0.0.1:00000/live").x + ImGui::GetStyle().FramePadding.x * 2);
    ImGui::InputText("##address", address.data(), address.size() + 1, ImGuiInputTextFlags_ReadOnly | ImGuiInputTextFlags_AutoSelectAll);
    ImGui::SameLine();
    if (ImGui::Button(now_seconds() - copied < 2 ? tr("已复制###copy", "Copied###copy") : tr("复制地址###copy", "Copy###copy"))) {
        ImGui::SetClipboardText(address.c_str());
        copied = now_seconds();
    }
}

// 调用时已经锁住 g.mutex
static void key_row() {
    static char key[65];
    static bool invalid = false;
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(GRAY, tr("推流码", "Stream key"));
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12);
    ImGui::InputText("##key", key, sizeof key);
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        invalid = !valid_key(key);
        if (!invalid && key != g.stream_key) {
            g.stream_key = key;
            g.rtmp_changed = true;
            write_config("stream_key", key);
        }
    }
    if (!ImGui::IsItemActive()) strcpy_s(key, g.stream_key.substr(0, sizeof key - 1).c_str());
    if (invalid) {
        ImGui::SameLine();
        ImGui::TextColored(RED, tr("只能用字母、数字、- 和 _", "Only letters, digits, - and _"));
    }
}

static void split_size_row() {
    static int mb = 0;
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(GRAY, tr("切分大小", "Split size"));
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5);
    ImGui::InputInt("MB", &mb, 0);
    if (ImGui::IsItemDeactivatedAfterEdit()) set_split_mb(mb);
    if (!ImGui::IsItemActive()) mb = int(g.split_size / MB);
    ImGui::SameLine();
    ImGui::TextColored(GRAY, tr("建议 Premium 3950，非 Premium 1950", "Suggested: 3950 (Premium), 1950 (others)"));
}

static void chat_row() {
    static std::string link = chat_link();
    static char input[256];
    static bool invalid = false;
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(GRAY, tr("发布到", "Upload to"));
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 18);
    ImGui::InputTextWithHint("##chat", tr("频道或话题的链接", "Channel or topic link"), input, sizeof input);
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        invalid = !set_chat(input);
        link = chat_link();
    }
    if (!ImGui::IsItemActive()) strcpy_s(input, link.c_str());
    ImGui::SameLine();
    if (link != "me" && ImGui::Button(tr("打开", "Open"))) open(link);
    if (invalid) ImGui::TextColored(RED, tr("链接格式不对，没有修改", "Link not recognised, nothing changed"));
}

static bool begin_rows(const char* id) {
    if (!ImGui::BeginTable(id, 2)) return false;
    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 6);
    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch);
    return true;
}

static void draw_login(Login login) {
    static char input[128];
    static Login last = Login::none;
    if (login != last) {
        SecureZeroMemory(input, sizeof input);
        last = login;
    }
    const char* label = login == Login::phone  ? tr("手机号（带国家区号，例如 +8613800000000）", "Phone number with country code, for example +8613800000000")
                        : login == Login::code ? tr("Telegram 发给你的验证码", "Code sent to you by Telegram")
                                               : tr("两步验证密码", "Two-step verification password");
    ImGui::SeparatorText(tr("登录 Telegram", "Log in to Telegram"));
    ImGui::TextUnformatted(label);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16);
    bool enter = ImGui::InputText("##login", input, sizeof input,
                                  ImGuiInputTextFlags_EnterReturnsTrue |
                                      (login == Login::password ? ImGuiInputTextFlags_Password : 0));
    ImGui::SameLine();
    if ((ImGui::Button(tr("确定", "OK")) || enter) && input[0]) {
        g.login_input = input;
        SecureZeroMemory(input, sizeof input);
    }
    if (!g.login_error.empty()) ImGui::TextColored(RED, "%s", g.login_error.c_str());
}

static void draw_monitor() {
    std::lock_guard lock(g.mutex);
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);
    ImGui::Begin("monitor", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);

    if (Login login = g.login; login != Login::none) draw_login(login);

    bool live = !g.codec.empty();
    ImGui::SeparatorText(tr("录制", "Recording"));
    ImGui::TextColored(live ? MAGENTA : GRAY, "%s", tr(g.record_status).c_str());
    if (begin_rows("record")) {
        row(tr("编码格式", "Codec"), g.codec);
        row(tr("分辨率", "Resolution"), g.resolution);
        row(tr("帧率", "Frame rate"), live ? format("%.1f fps", fps) : "");
        row(tr("码率", "Bitrate"), live ? format(tr("视频 %.0f kbps    音频 %.0f kbps", "video %.0f kbps    audio %.0f kbps"), video_kbps, audio_kbps) : "");
        row(tr("当前文件", "Current file"), live ? format("%.2f / %.2f GB", g.file_bytes / 1073741824.0, g.split_size / 1073741824.0) : "");
        split_size_row();
        port_row();
        key_row();
        ImGui::EndTable();
    }

    bool uploading = !g.upload_name.empty();
    ImGui::SeparatorText(tr("上传", "Upload"));
    ImGui::TextColored(uploading ? MAGENTA : GRAY, "%s", tr(g.upload_status).c_str());
    float progress = uploading && g.upload_total ? float(double(g.upload_sent) / g.upload_total) : 0;
    ImGui::ProgressBar(progress, {-1, 0}, uploading ? format("%.1f%%", progress * 100).c_str() : "");
    if (begin_rows("upload")) {
        chat_row();
        row(tr("文件", "File"), g.upload_name);
        row(tr("进度", "Progress"), uploading ? upload_detail() : "");
        row(tr("排队", "Waiting"), format(tr("%d 个文件", "%d file(s)"), max(g.waiting - (uploading ? 1 : 0), 0)));
        ImGui::EndTable();
    }

    ImGui::SeparatorText(tr("日志", "Log"));
    float buttons = ImGui::GetFrameHeightWithSpacing() + ImGui::GetTextLineHeightWithSpacing();
    if (ImGui::BeginChild("logs", {0, -buttons}, ImGuiChildFlags_AlwaysUseWindowPadding)) {
        ImGui::PushTextWrapPos(0);
        for (const std::string& line : g.logs) ImGui::TextUnformatted(line.c_str());
        ImGui::PopTextWrapPos();
        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) ImGui::SetScrollHereY(1);
    }
    ImGui::EndChild();
    if (ImGui::Button(tr("打开录像文件夹", "Open recordings"))) open(recordings);
    ImGui::SameLine();
    if (ImGui::Button(tr("打开日志", "Open log"))) open(root / "log.txt");
    ImGui::SameLine();
    if (ImGui::Button(tr("打开 config.ini 位置", "Show config.ini"))) show_config();
    ImGui::SameLine();
    if (ImGui::Button("GitHub")) open("https://github.com/haha6ha/obs-telegram-archive");
    const char* other = tr("English", "中文");
    ImGui::SameLine(ImGui::GetContentRegionMax().x - ImGui::CalcTextSize(other).x - ImGui::GetStyle().FramePadding.x * 2);
    if (ImGui::Button(other)) {
        g.english = !g.english;
        write_config("language", g.english ? "en" : "zh");
        SetWindowTextW(window, window_title());
    }
    ImGui::TextColored(GRAY, "%s", tr("关闭窗口会退出程序，想在后台运行请最小化", "Closing this window exits the program. Minimize it to keep it running"));
    ImGui::End();
}

static void draw() {
    if (!start_drawing()) return;
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    draw_monitor();
    ImGui::Render();
    context->OMSetRenderTargets(1, &target, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    // 显卡被重置（例如更新驱动）时丢掉旧设备，下一帧重新创建
    HRESULT result = swap_chain->Present(1, 0);
    if (result == DXGI_ERROR_DEVICE_REMOVED || result == DXGI_ERROR_DEVICE_RESET) stop_drawing();
}

// ---------- 窗口 ----------

// 停止录制并给文件收尾，关闭 Telegram 连接
static void shut_down() {
    g.quit = true;
    if (recorder.joinable()) recorder.join();
    if (uploader.joinable()) uploader.join();
    log(tr("已退出", "Exited"));
}

static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM w, LPARAM l) {
    static const UINT taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    if (ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(hwnd, message, w, l)) return 1;
    switch (message) {
    case WM_TIMER:
        measure();
        tray(NIM_MODIFY);
        return 0;
    case WM_TRAY:
        if (l == WM_LBUTTONUP) PostMessageW(hwnd, WM_SHOW, 0, 0);
        if (l == WM_RBUTTONUP) show_menu();
        return 0;
    case WM_SHOW:
        ShowWindow(hwnd, IsIconic(hwnd) ? SW_RESTORE : SW_SHOW);
        SetForegroundWindow(hwnd);
        return 0;
    case WM_CLOSE:
        request_exit();
        return 0;
    case WM_SIZE:
        if (device && w != SIZE_MINIMIZED) {
            release_target();
            swap_chain->ResizeBuffers(0, LOWORD(l), HIWORD(l), DXGI_FORMAT_UNKNOWN, 0);
            create_target();
        }
        return 0;
    case WM_DPICHANGED: {
        apply_style(HIWORD(w));
        const RECT* r = reinterpret_cast<RECT*>(l);
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_ENDSESSION:  // 关机或注销
        if (w) shut_down();
        return 0;
    }
    if (message == taskbar_created) tray(NIM_ADD);  // 资源管理器重启后图标会消失
    return DefWindowProcW(hwnd, message, w, l);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    root = fs::path(exe).parent_path();
    load_settings();
    CreateMutexW(nullptr, FALSE, APP_ID);
    if (GetLastError() == ERROR_ALREADY_EXISTS) {  // 已经有一个在运行，直接打开它的窗口
        HWND other = FindWindowW(APP_ID, nullptr);
        // 运行中的是另一个文件夹里的程序时要说明，否则会以为打开的是这一个
        DWORD process_id = 0, length = MAX_PATH;
        wchar_t running[MAX_PATH]{};
        GetWindowThreadProcessId(other, &process_id);
        if (HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id)) {
            QueryFullProcessImageNameW(process, 0, running, &length);
            CloseHandle(process);
        }
        if (running[0] && _wcsicmp(running, exe) != 0)
            MessageBoxW(nullptr,
                        (wide(tr("另一个文件夹里的程序正在运行，接下来打开的是它的窗口：\n\n",
                                 "A copy in another folder is already running. Its window will open now:\n\n")) + running +
                         wide(tr("\n\n要用这一个，请先退出正在运行的（右键任务栏右下角的红点图标 → 退出），再重新打开。",
                                 "\n\nTo use this copy, exit the running one first (right-click the red dot icon at the right end of the taskbar → Exit), then start this one again.")))
                            .c_str(),
                        window_title(), MB_ICONINFORMATION);
        AllowSetForegroundWindow(ASFW_ANY);
        if (!other || !PostMessageW(other, WM_SHOW, 0, 0))
            MessageBoxW(nullptr, wide(tr("已经在后台运行了，图标在任务栏右下角。", "Already running. Its icon is at the right end of the taskbar.")).c_str(), window_title(), MB_ICONINFORMATION);
        return 1;
    }
    recordings = root / "recordings";
    fs::create_directories(recordings);
    fs::create_directories(root / "telegram");

    ULONG_PTR gdiplus;
    Gdiplus::GdiplusStartupInput gdiplus_input;
    Gdiplus::GdiplusStartup(&gdiplus, &gdiplus_input, nullptr);
    icon = make_icon();

    ImGui_ImplWin32_EnableDpiAwareness();
    WNDCLASSEXW window_class{sizeof window_class};
    window_class.lpfnWndProc = window_proc;
    window_class.hInstance = instance;
    window_class.hIcon = icon;
    window_class.hCursor = LoadCursor(nullptr, IDC_ARROW);
    window_class.lpszClassName = APP_ID;
    RegisterClassExW(&window_class);
    UINT dpi = GetDpiForSystem();
    window = CreateWindowExW(0, APP_ID, window_title(), WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                             MulDiv(640, dpi, 96), MulDiv(800, dpi, 96), nullptr, nullptr, instance, nullptr);

    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    apply_style(GetDpiForWindow(window));
    wchar_t windows[MAX_PATH];
    GetWindowsDirectoryW(windows, MAX_PATH);
    ImGui::GetIO().Fonts->AddFontFromFileTTF(utf8(fs::path(windows) / "Fonts" / "msyh.ttc").c_str());
    ImGui_ImplWin32_Init(window);

    log(tr("已在后台启动", "Started"));
    recorder = std::thread(record_thread);
    uploader = std::thread(upload_thread);
    tray(NIM_ADD);
    SetTimer(window, 1, 1000, nullptr);
#ifdef TEST
    ShowWindow(window, SW_SHOWNOACTIVATE);
#else
    ShowWindow(window, SW_SHOW);
#endif

    MSG message{};
    while (message.message != WM_QUIT) {
        // 有操作时立刻重画，没有操作时每秒 5 次，隐藏时不画
        bool visible = IsWindowVisible(window) && !IsIconic(window);
        MsgWaitForMultipleObjects(0, nullptr, FALSE, visible ? 200 : INFINITE, QS_ALLINPUT);
        while (message.message != WM_QUIT && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (message.message != WM_QUIT && IsWindowVisible(window) && !IsIconic(window)) draw();
    }

    NOTIFYICONDATAW data{sizeof data};
    data.hWnd = window;
    data.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &data);
    ShowWindow(window, SW_HIDE);
    shut_down();
    return 0;
}
