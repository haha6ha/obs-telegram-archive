// 上传 recordings 里录完的视频和拼图到 Telegram，核对后删除本地文件
#include "app.h"

#include <windows.h>
#include <td/telegram/Client.h>
#include <td/telegram/td_api.h>
#include <td/telegram/td_api.hpp>

#include <algorithm>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>

namespace api = td::td_api;
using td::td_api::make_object;
using std::runtime_error;

struct Quit {};

static void set_status(const Text& text) {
    std::lock_guard lock(g.mutex);
    g.upload_status = text;
}

// 等待若干秒。退出程序或改了上传位置时不再等
static void wait(int seconds) {
    for (int i = 0; i < seconds * 10; i++) {
        if (g.quit) throw Quit();
        if (g.chat_changed) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

static std::map<std::string, std::string> load_config() {
    auto config = read_config();
    if (config["api_id"].empty() || config["api_hash"].empty())
        throw runtime_error(tr("请先在 config.ini 里填写 api_id 和 api_hash", "fill in api_id and api_hash in config.ini first"));
    return config;
}

static bool is_number(const std::string& s) {
    size_t start = !s.empty() && s[0] == '-';
    return s.size() > start && std::all_of(s.begin() + start, s.end(), [](unsigned char c) { return isdigit(c); });
}

class Telegram {
public:
    Telegram() : config(load_config()), client(manager.create_client_id()) { login(); }

    // 正常关闭，让 TDLib 保存好登录状态
    ~Telegram() {
        if (closed) return;
        manager.send(client, ++last_id, make_object<api::close>());
        for (int i = 0; i < 50 && !closed; i++) process(manager.receive(0.1));
    }

    void poll(double seconds) { process(manager.receive(seconds)); }

    void upload(const fs::path& path);

    void change_chat() {
        config = load_config();
        log(tr("上传位置已改为 ", "Now uploading to ") + find_chat());
    }

private:
    template <class T>
    typename T::ReturnType call(api::object_ptr<T> request) {
        uint64_t id = ++last_id;
        manager.send(client, id, std::move(request));
        while (!responses.count(id)) step();
        auto response = std::move(responses[id]);
        responses.erase(id);
        if (response->get_id() == api::error::ID) {
            auto error = api::move_object_as<api::error>(response);
            throw runtime_error(std::to_string(error->code_) + " " + error->message_);
        }
        return api::move_object_as<typename T::ReturnType::element_type>(response);
    }

    // 处理一条来自 Telegram 的消息
    void step() {
        process(manager.receive(0.2));
        if (g.quit) throw Quit();
        if (closed) throw runtime_error(tr("Telegram 连接已关闭", "Telegram connection closed"));
    }

    void process(td::ClientManager::Response response) {
        if (!response.object) return;
        if (response.request_id) {
            responses[response.request_id] = std::move(response.object);
            return;
        }
        api::downcast_call(*response.object, [this](auto& update) { on_update(update); });
    }

    template <class T>
    void on_update(T&) {}
    void on_update(api::updateAuthorizationState& update) {
        authorization = std::move(update.authorization_state_);
        closed = authorization->get_id() == api::authorizationStateClosed::ID;
    }
    void on_update(api::updateFile& update) {
        if (update.file_->id_ == uploading_file) g.upload_sent = update.file_->remote_->uploaded_size_;
    }
    void on_update(api::updateMessageSendSucceeded& update) { sent[update.old_message_id_] = std::move(update.message_); }
    void on_update(api::updateMessageSendFailed& update) {
        send_error = std::to_string(update.error_->code_) + " " + update.error_->message_;
    }

    // 发送中的消息被人删掉时不会再有成功或失败的通知
    void on_update(api::updateDeleteMessages& update) {
        for (int64_t id : update.message_ids_)
            if (sending.count(id) && !sent.count(id)) send_error = tr("发送中的消息被删除", "the message was deleted while sending");
    }

    void login();
    std::string ask(Login what);
    std::string find_chat();  // 返回名称

    std::map<std::string, std::string> config;
    td::ClientManager manager;
    td::ClientManager::ClientId client;
    uint64_t last_id = 0;
    std::map<uint64_t, api::object_ptr<api::Object>> responses;
    api::object_ptr<api::AuthorizationState> authorization;
    bool closed = false;

    int64_t chat = 0;
    int32_t topic = 0;
    int32_t uploading_file = 0;
    std::set<int64_t> sending;  // 临时消息编号
    std::map<int64_t, api::object_ptr<api::message>> sent;  // 临时消息编号 → 发送成功后的消息
    std::string send_error;
};

// 在窗口里显示输入框，等用户填写
std::string Telegram::ask(Login what) {
    {
        std::lock_guard lock(g.mutex);
        g.login_input.clear();
        g.login = what;
    }
    set_status({"需要登录 Telegram", "Telegram login needed"});
    while (true) {
        step();
        std::lock_guard lock(g.mutex);
        if (g.login_input.empty()) continue;
        g.login = Login::none;
        g.login_error.clear();
        return std::exchange(g.login_input, {});
    }
}

void Telegram::login() {
    set_status({"正在连接 Telegram", "Connecting to Telegram"});
    call(make_object<api::getOption>("version"));  // 第一个请求会启动客户端
    while (true) {
        while (!authorization) step();
        auto state = std::move(authorization);
        try {
            switch (state->get_id()) {
            case api::authorizationStateWaitTdlibParameters::ID:
                call(make_object<api::setTdlibParameters>(
                    false, utf8(root / "telegram"), utf8(root / "telegram"), "", false, false, false, false,
                    std::stoi(config["api_id"]), config["api_hash"], "zh", "Windows PC", "", "1.0"));
                // 初始化之后才能设置代理
                if (std::string proxy = config["proxy"]; !proxy.empty()) {
                    size_t colon = proxy.rfind(':');
                    call(make_object<api::addProxy>(
                        make_object<api::proxy>(proxy.substr(0, colon), std::stoi(proxy.substr(colon + 1)),
                                                make_object<api::proxyTypeSocks5>()),
                        true, ""));
                } else {
                    call(make_object<api::disableProxy>());
                }
                break;
            case api::authorizationStateWaitPhoneNumber::ID:
                call(make_object<api::setAuthenticationPhoneNumber>(ask(Login::phone), nullptr));
                break;
            case api::authorizationStateWaitCode::ID:
                call(make_object<api::checkAuthenticationCode>(ask(Login::code)));
                break;
            case api::authorizationStateWaitPassword::ID:
                call(make_object<api::checkAuthenticationPassword>(ask(Login::password)));
                break;
            case api::authorizationStateReady::ID:
                find_chat();
                log(tr("已登录 Telegram", "Logged in to Telegram"));
                return;
            case api::authorizationStateLoggingOut::ID:
            case api::authorizationStateClosing::ID:
                break;
            default:
                throw runtime_error(tr("Telegram 要求的登录方式不支持", "Telegram asked for a login method that is not supported"));
            }
        } catch (const runtime_error& e) {
            bool asking = state->get_id() == api::authorizationStateWaitPhoneNumber::ID ||
                          state->get_id() == api::authorizationStateWaitCode::ID ||
                          state->get_id() == api::authorizationStateWaitPassword::ID;
            if (!asking || closed) throw;
            // 输入有误：显示原因，再问一次
            {
                std::lock_guard lock(g.mutex);
                g.login_error = e.what();
            }
            if (!authorization) authorization = std::move(state);
        }
    }
}

std::string Telegram::find_chat() {
    auto me = call(make_object<api::getMe>());
    g.max_mb = me->is_premium_ ? 4000 : 2000;
    if (g.split_size >= g.max_mb * MB) {
        set_split_mb(g.max_mb - 50);
        log(tr("当前账号单个文件最大 ", "File size limit of this account: ") + std::to_string(g.max_mb) + tr(" MB，切分大小已改为 ", " MB. Split size changed to ") + std::to_string(g.max_mb - 50) + " MB");
    }
    const std::string& name = config["chat"];
    api::object_ptr<api::chat> found;
    if (name.empty() || name == "me") {
        found = call(make_object<api::createPrivateChat>(me->id_, false));
    } else if (is_number(name)) {
        // 先载入聊天列表，TDLib 才认识私人频道的编号
        try {
            while (true) call(make_object<api::loadChats>(make_object<api::chatListMain>(), 100));
        } catch (const runtime_error& e) {
            if (std::string(e.what()).rfind("404", 0) != 0) throw;  // 404 表示已全部载入
        }
        found = call(make_object<api::getChat>(std::stoll(name)));
    } else {
        found = call(make_object<api::searchPublicChat>(name.substr(name[0] == '@')));
    }
    chat = found->id_;
    // 链接最后的数字只在开了话题的群组里才是话题编号，在普通频道里是消息编号
    topic = 0;
    if (!config["topic"].empty() && found->type_->get_id() == api::chatTypeSupergroup::ID) {
        auto& type = static_cast<api::chatTypeSupergroup&>(*found->type_);
        if (call(make_object<api::getSupergroup>(type.supergroup_id_))->is_forum_) topic = std::stoi(config["topic"]);
    }
    return found->title_;
}

static std::string file_key(const fs::path& path) {
    return utf8(path.filename()) + "|" + std::to_string(fs::file_size(path));
}

static std::string gigabytes(int64_t size) {
    char text[32];
    snprintf(text, sizeof text, "%.2f GB", size / 1073741824.0);
    return text;
}

// 离开作用域时清掉上传状态
struct UploadScope {
    fs::path thumbnail = root / "telegram" / "thumb.jpg", sheet = root / "telegram" / "sheet.jpg";
    UploadScope(const std::string& name, int64_t size) {
        g.upload_sent = 0;
        g.upload_total = size;
        std::lock_guard lock(g.mutex);
        g.upload_name = name;
        g.upload_status = {"正在生成拼图", "Making the contact sheet"};
    }
    ~UploadScope() {
        std::error_code ignored;
        fs::remove(thumbnail, ignored);
        fs::remove(sheet, ignored);
        std::lock_guard lock(g.mutex);
        g.upload_name.clear();
    }
};

static api::object_ptr<api::InputFile> local_file(const fs::path& path) {
    return make_object<api::inputFileLocal>(utf8(path));
}

void Telegram::upload(const fs::path& path) {
    std::string name = utf8(path.filename()), key = file_key(path);
    int64_t size = fs::file_size(path);
    log(tr("开始上传 ", "Uploading ") + name + " (" + gigabytes(size) + ")");
    UploadScope scope(name, size);

    VideoInfo info = make_thumbnail(path, scope.thumbnail);
    bool has_sheet = true;
    try {
        make_sheet(path, scope.sheet, info);
    } catch (const std::exception& e) {
        has_sheet = false;
        log(name + tr(" 拼图失败，只上传视频：", ": contact sheet failed, uploading only the video: ") + e.what());
    }

    // 视频和拼图作为一组消息发出
    std::vector<api::object_ptr<api::InputMessageContent>> album;
    album.push_back(make_object<api::inputMessageVideo>(
        make_object<api::inputVideo>(
            local_file(path),
            make_object<api::inputThumbnail>(local_file(scope.thumbnail), info.thumb_width, info.thumb_height),
            nullptr, 0, std::vector<int32_t>(), info.duration, info.width, info.height, true),
        make_object<api::formattedText>(utf8(path.stem()), std::vector<api::object_ptr<api::textEntity>>()),
        false, nullptr, false));
    if (has_sheet)
        album.push_back(make_object<api::inputMessagePhoto>(
            make_object<api::inputPhoto>(local_file(scope.sheet), nullptr, nullptr, std::vector<int32_t>(),
                                         info.sheet_width, info.sheet_height),
            nullptr, false, nullptr, false));

    auto topic_id = [this]() -> api::object_ptr<api::MessageTopic> {
        if (!topic) return nullptr;
        return make_object<api::messageTopicForum>(topic);
    };
    sent.clear();
    send_error.clear();
    {
        std::lock_guard lock(g.mutex);
        g.upload_status = {"正在上传", "Uploading"};
        g.upload_start = now_seconds();
    }
    auto pending = call(make_object<api::sendMessageAlbum>(chat, topic_id(), nullptr, nullptr, std::move(album)));
    std::vector<int64_t> ids;
    for (auto& message : pending->messages_) {
        if (!message) throw runtime_error(tr("Telegram 没有接受这组消息", "Telegram did not accept the messages"));
        ids.push_back(message->id_);
    }
    if (ids.empty() || pending->messages_[0]->content_->get_id() != api::messageVideo::ID)
        throw runtime_error(tr("Telegram 没有把文件识别为视频", "Telegram did not recognise the file as a video"));
    sending = {ids.begin(), ids.end()};
    uploading_file = static_cast<api::messageVideo&>(*pending->messages_[0]->content_).video_->video_->id_;
    while (send_error.empty() && !std::all_of(ids.begin(), ids.end(), [this](int64_t id) { return sent.count(id); }))
        step();
    uploading_file = 0;
    sending.clear();
    if (!send_error.empty()) {
        call(make_object<api::deleteMessages>(chat, std::move(ids), true));  // 清掉没发出去的消息
        throw runtime_error(send_error);
    }
    std::ofstream(root / "uploaded.txt", std::ios::app) << key << "\n";

    // 重新从服务器读取视频那条消息，大小一致才删除本地文件
    int64_t id = sent[ids[0]]->id_, remote_size = -1;
    set_status({"正在核对", "Checking"});
    try {
        std::vector<api::object_ptr<api::message>> found;
        if (topic)
            found = std::move(call(make_object<api::getForumTopicHistory>(chat, topic, id, -5, 10))->messages_);
        else
            found.push_back(call(make_object<api::getMessage>(chat, id)));
        for (auto& message : found)
            if (message && message->id_ == id && message->content_->get_id() == api::messageVideo::ID)
                remote_size = static_cast<api::messageVideo&>(*message->content_).video_->video_->size_;
    } catch (const runtime_error& e) {
        log(tr("核对时出错：", "Error while checking: ") + std::string(e.what()));
    }
    if (remote_size != size) {
        log(name + tr(" 已上传，但核对不一致，保留本地文件，请手动检查", " was uploaded, but the size does not match. The local file was kept, please check it"));
        return;
    }
    std::error_code error;
    if (fs::remove(path, error))
        log(tr("上传完成，已删除本地文件 ", "Upload finished, local file deleted: ") + name);
    else
        log(name + tr(" 上传完成，但无法删除，请手动删除", " was uploaded but could not be deleted, please delete it yourself"));
}

// 录制程序打开着的文件不允许删除，借此判断是否仍在录制
static bool is_being_written(const fs::path& path) {
    HANDLE file = CreateFileW(path.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return true;
    CloseHandle(file);
    return false;
}

// 返回待上传的文件（旧的在前），跳过正在录制的那个
static std::vector<fs::path> pending_files() {
    static std::mutex mutex;  // 窗口和上传线程都会调用
    std::lock_guard lock(mutex);
    std::set<std::string> done;
    std::ifstream list(root / "uploaded.txt");
    for (std::string line; std::getline(list, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        done.insert(line);
    }
    static std::set<fs::path> too_big;
    std::vector<fs::path> files;
    for (auto& entry : fs::directory_iterator(recordings)) {
        const fs::path& path = entry.path();
        if (path.extension() != ".mp4" || is_being_written(path) || done.count(file_key(path))) continue;
        if (int64_t(fs::file_size(path)) > g.max_mb * MB) {
            if (too_big.insert(path).second) log(tr("跳过 ", "Skipped ") + utf8(path.filename()) + tr("：超过 ", ": larger than ") + std::to_string(g.max_mb) + " MB");
            continue;
        }
        files.push_back(path);
    }
    std::sort(files.begin(), files.end(),
              [](auto& a, auto& b) { return fs::last_write_time(a) < fs::last_write_time(b); });
    return files;
}

int pending_count() {
    try {
        return int(pending_files().size());
    } catch (const std::exception&) {  // 检查时文件刚好传完被删除
        return g.waiting;
    }
}

void upload_thread() {
    td::ClientManager::execute(make_object<api::setLogVerbosityLevel>(0));
    while (!g.quit) {
        try {
            try {
                g.chat_changed = false;
                Telegram telegram;
                while (!g.quit) {
                    if (g.chat_changed.exchange(false)) telegram.change_chat();
                    auto files = pending_files();
                    g.waiting = int(files.size());
                    if (files.empty()) {
                        set_status({"没有待上传的文件", "Nothing to upload"});
                        telegram.poll(1);
                        continue;
                    }
                    try {
                        telegram.upload(files[0]);
                    } catch (const std::exception& e) {
                        log(utf8(files[0].filename()) + tr(" 上传失败，稍后重试：", ": upload failed, trying again later: ") + e.what());
                        set_status({"上传失败，10 秒后重试", "Upload failed, trying again in 10 seconds"});
                        wait(10);
                    }
                }
            } catch (const std::exception& e) {
                log(std::string(tr("上传程序出错，1 分钟后重试：", "Upload error, trying again in 1 minute: ")) + e.what());
                set_status({std::string("出错：") + e.what(), std::string("Error: ") + e.what()});
                g.login = Login::none;
                wait(60);
            }
        } catch (Quit) {
        }
    }
}
