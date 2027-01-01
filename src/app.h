// 各部分共用的状态和函数
#pragma once
#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>

namespace fs = std::filesystem;

inline constexpr int64_t MB = 1024 * 1024;
inline constexpr int DEFAULT_SPLIT_MB = 3950;  // config.ini 没有填 split_mb 时使用
#ifdef TEST
inline constexpr int DEFAULT_PORT = 19351;
#else
inline constexpr int DEFAULT_PORT = 1935;
#endif
inline constexpr int SHOT_SECONDS = 60;                      // 拼图里每隔多久一张截图
inline constexpr int PHOTO_SIZE = 2560;                      // Telegram 图片的最长边，更大的会被压缩

// Telegram 登录进行到哪一步，决定窗口里显示哪个输入框
enum class Login { none, phone, code, password };

// 两种语言都存着，切换语言时能立刻换过来
struct Text {
    std::string zh, en;
};

struct State {
    std::atomic<bool> english{false};  // 界面语言
    std::atomic<bool> quit{false};

    // 推流累计值，用来算实际帧率和码率
    std::atomic<int64_t> frames{0}, video_bytes{0}, audio_bytes{0}, file_bytes{0};
    std::atomic<int64_t> upload_sent{0}, upload_total{0};
    std::atomic<int64_t> split_size{DEFAULT_SPLIT_MB * MB};  // 录到这么大就换下一个文件
    std::atomic<int> max_mb{4000};  // Telegram 单文件上限，登录后按账号确定
    std::atomic<bool> chat_changed{false};  // 窗口里改了上传位置
    std::atomic<int> rtmp_port{DEFAULT_PORT};
    std::atomic<bool> rtmp_changed{false};  // 窗口里改了端口或推流码
    std::atomic<int> waiting{0};
    std::atomic<Login> login{Login::none};

    std::mutex mutex;  // 保护下面的内容
    std::string stream_key = "obs";
    Text record_status{"启动中", "Starting"};
    std::string codec, resolution;  // 没有推流时为空
    Text upload_status{"启动中", "Starting"};
    std::string upload_name;  // 没有在上传时为空
    double upload_start = 0;
    std::string login_error;
    std::string login_input;  // 窗口里提交的手机号、验证码或密码
    std::deque<std::string> logs;
};

extern State g;
extern fs::path root, recordings;

// 按界面语言选择文字
inline const char* tr(const char* zh, const char* en) { return g.english ? en : zh; }
inline const std::string& tr(const Text& text) { return g.english ? text.en : text.zh; }

void log(const std::string& message);
double now_seconds();
std::string utf8(const fs::path& path);
std::map<std::string, std::string> read_config();
void set_split_mb(int mb);  // 限制在允许范围内，并存进 config.ini

void record_thread();
void upload_thread();
int pending_count();  // 立刻检查还有几个文件没上传（没登录时 g.waiting 不会更新）

struct VideoInfo {
    int duration = 0, width = 0, height = 0;
    int thumb_width = 0, thumb_height = 0;
    int sheet_width = 0, sheet_height = 0;
};
// 读取视频信息，生成缩略图和每分钟截图的拼图。出错时抛出 std::runtime_error
VideoInfo make_thumbnail(const fs::path& video, const fs::path& jpeg);
void make_sheet(const fs::path& video, const fs::path& jpeg, VideoInfo& info);
