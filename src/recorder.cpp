// 接收 OBS 推流，不重新编码，按大小切分存成 mp4
#include "app.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstring>
#include <ctime>
#include <thread>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

// mp4 里每帧的索引大约占这么多字节，切分时要算进去，否则低码率的长录像会超过上限
static constexpr int INDEX_BYTES = 48;

static std::string error_text(int code) {
    char text[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(code, text, sizeof text);
    return text;
}

static void set_status(const Text& text) {
    std::lock_guard lock(g.mutex);
    g.record_status = text;
}

struct Output {
    AVFormatContext* context = nullptr;

    bool open(AVFormatContext* input) {
        char name[64];
        time_t now = time(nullptr);
        strftime(name, sizeof name, "%Y-%m-%d %H-%M-%S", localtime(&now));
        fs::path path = recordings / (std::string(name) + ".mp4");
        for (int n = 2; fs::exists(path); n++)
            path = recordings / (std::string(name) + "_" + std::to_string(n) + ".mp4");

        avformat_alloc_output_context2(&context, nullptr, "mp4", utf8(path).c_str());
        for (unsigned i = 0; i < input->nb_streams; i++) {
            AVStream* stream = avformat_new_stream(context, nullptr);
            avcodec_parameters_copy(stream->codecpar, input->streams[i]->codecpar);
            stream->codecpar->codec_tag = 0;
            stream->time_base = input->streams[i]->time_base;
            stream->avg_frame_rate = input->streams[i]->avg_frame_rate;
        }
        // hybrid_fragmented：录制中途崩溃也能播放，正常结束后是普通 mp4
        AVDictionary* options = nullptr;
        av_dict_set(&options, "movflags", "hybrid_fragmented+frag_keyframe", 0);
        int result = avio_open(&context->pb, utf8(path).c_str(), AVIO_FLAG_WRITE);
        if (result >= 0) result = avformat_write_header(context, &options);
        av_dict_free(&options);
        if (result < 0) {
            log(tr("无法写入 ", "Cannot write ") + utf8(path.filename()) + ": " + error_text(result));
            avio_closep(&context->pb);
            avformat_free_context(context);
            context = nullptr;
            return false;
        }
        log(tr("正在录制 ", "Recording ") + utf8(path.filename()));
        set_status({"正在录制 " + utf8(path.filename()), "Recording " + utf8(path.filename())});
        return true;
    }

    void close() {
        if (!context) return;
        int result = av_write_trailer(context);
        if (result < 0) log(tr("文件收尾失败：", "Could not finish the file: ") + error_text(result));
        avio_closep(&context->pb);
        avformat_free_context(context);
        context = nullptr;
    }
};

static void describe(AVFormatContext* input, int video, int audio) {
    AVCodecParameters* v = input->streams[video]->codecpar;
    std::string codec = v->codec_id == AV_CODEC_ID_H264   ? "H.264"
                        : v->codec_id == AV_CODEC_ID_HEVC ? "HEVC (H.265)"
                        : v->codec_id == AV_CODEC_ID_AV1  ? "AV1"
                                                          : avcodec_get_name(v->codec_id);
    if (const char* profile = avcodec_profile_name(v->codec_id, v->profile)) codec += std::string(" ") + profile;
    if (audio >= 0) {
        std::string name = avcodec_get_name(input->streams[audio]->codecpar->codec_id);
        for (char& c : name) c = (char)toupper(c);
        codec += " + " + name;
    }
    std::lock_guard lock(g.mutex);
    g.codec = codec;
    g.resolution = std::to_string(v->width) + " × " + std::to_string(v->height);
}

// 录制一次推流，直到 OBS 停止
static void record(AVFormatContext* input) {
    int video = av_find_best_stream(input, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    int audio = av_find_best_stream(input, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (video < 0) {
        log(tr("推流里没有视频", "The stream has no video"));
        return;
    }
    describe(input, video, audio);

    Output output;
    int64_t written = 0, start = 0;  // start 以视频流的时间单位计
    AVPacket* packet = av_packet_alloc();
    int result = 0;
    while (!g.quit && (result = av_read_frame(input, packet)) >= 0) {
        int index = packet->stream_index;
        AVStream* in = input->streams[index];
        bool is_video = index == video;
        if (packet->dts == AV_NOPTS_VALUE || (!is_video && index != audio)) {
            av_packet_unref(packet);
            continue;
        }
        // 只在视频关键帧处开始新文件，保证每个文件都能独立播放
        if (is_video && (packet->flags & AV_PKT_FLAG_KEY) && (!output.context || written >= g.split_size)) {
            output.close();
            if (!output.open(input)) break;
            written = 0;
            start = packet->dts;
        }
        if (!output.context) {
            av_packet_unref(packet);
            continue;
        }
        (is_video ? g.video_bytes : g.audio_bytes) += packet->size;
        if (is_video) g.frames++;
        written += packet->size + INDEX_BYTES;
        g.file_bytes = written;

        int64_t offset = av_rescale_q(start, input->streams[video]->time_base, in->time_base);
        packet->dts -= offset;
        if (packet->pts != AV_NOPTS_VALUE) packet->pts -= offset;
        av_packet_rescale_ts(packet, in->time_base, output.context->streams[index]->time_base);
        packet->pos = -1;
        int write = av_interleaved_write_frame(output.context, packet);  // 会释放 packet 的内容
        if (write < 0) {
            log(tr("写入失败：", "Write failed: ") + error_text(write));
            if (write == AVERROR(ENOSPC)) break;
        }
    }
    av_packet_free(&packet);
    output.close();
    // OBS 停止推流时连接断开，属于正常结束
    if (result < 0 && result != AVERROR_EOF && result != AVERROR(EIO) && result != AVERROR_EXIT)
        log(tr("推流中断：", "Stream interrupted: ") + error_text(result));
}

// FFmpeg 监听时会和其他程序共用端口而不报错，所以先自己检查
static bool port_free(int port) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons((u_short)port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bool ok = bind(s, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0;
    closesocket(s);
    return ok;
}

static std::atomic<bool> listening{false}, wrong_key{false};

void record_thread() {
    // 推流码不对时 FFmpeg 只发出警告，仍会接收，所以在这里记下来
    av_log_set_callback([](void*, int, const char* format, va_list) {
        if (strstr(format, "Unexpected stream")) wrong_key = true;
    });
    avformat_network_init();
    std::string last_error;  // 同样的错误不重复记录
    auto fail = [&](const std::string& error) {
        if (error != last_error) log(error);
        last_error = error;
        for (int i = 0; i < 10 && !g.quit && !g.rtmp_changed; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    };
    while (!g.quit) {
        g.rtmp_changed = false;
        int port = g.rtmp_port;
        std::string url = "rtmp://127.0.0.1:" + std::to_string(port) + "/live/";
        {
            std::lock_guard lock(g.mutex);
            url += g.stream_key;
        }
        if (!port_free(port)) {
            Text error{"端口 " + std::to_string(port) + " 不能用，可能被其他程序占用，请换一个",
                       "Port " + std::to_string(port) + " is not available. Another program may be using it, choose another port"};
            set_status(error);
            fail(tr(error));
            continue;
        }
        set_status({"等待 OBS 推流", "Waiting for OBS"});
        wrong_key = false;
        listening = true;
        AVFormatContext* input = avformat_alloc_context();
        input->interrupt_callback.callback = [](void*) -> int { return g.quit || (listening && g.rtmp_changed); };
        AVDictionary* options = nullptr;
        av_dict_set(&options, "listen", "1", 0);
        int result = avformat_open_input(&input, url.c_str(), av_find_input_format("flv"), &options);
        av_dict_free(&options);
        listening = false;
        if (result >= 0) {
            if (wrong_key) {
                avformat_close_input(&input);
                fail(tr("推流码不对，已拒绝这次推流", "Wrong stream key, stream rejected"));
                continue;
            }
            if ((result = avformat_find_stream_info(input, nullptr)) >= 0) {
                last_error.clear();
                record(input);
                log(tr("推流结束", "Stream ended"));
            }
            avformat_close_input(&input);
        }
        {
            std::lock_guard lock(g.mutex);
            g.codec.clear();
            g.resolution.clear();
        }
        if (result < 0 && !g.quit && !g.rtmp_changed) fail(tr("无法接收推流：", "Cannot receive the stream: ") + error_text(result));
    }
}
