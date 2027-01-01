// 接收 OBS 推流，不重新编码，按大小切分存成 mp4
#include "app.h"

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

static void set_status(const std::string& text) {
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
            log("无法写入 " + utf8(path.filename()) + "：" + error_text(result));
            avio_closep(&context->pb);
            avformat_free_context(context);
            context = nullptr;
            return false;
        }
        log("正在录制 " + utf8(path.filename()));
        set_status("正在录制 " + utf8(path.filename()));
        return true;
    }

    void close() {
        if (!context) return;
        int result = av_write_trailer(context);
        if (result < 0) log("文件收尾失败：" + error_text(result));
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
        log("推流里没有视频");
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
            log("写入失败：" + error_text(write));
            if (write == AVERROR(ENOSPC)) break;
        }
    }
    av_packet_free(&packet);
    output.close();
    // OBS 停止推流时连接断开，属于正常结束
    if (result < 0 && result != AVERROR_EOF && result != AVERROR(EIO) && result != AVERROR_EXIT)
        log("推流中断：" + error_text(result));
}

void record_thread() {
    av_log_set_level(AV_LOG_QUIET);
    while (!g.quit) {
        set_status("等待 OBS 推流");
        AVFormatContext* input = avformat_alloc_context();
        input->interrupt_callback.callback = [](void*) -> int { return g.quit; };
        AVDictionary* options = nullptr;
        av_dict_set(&options, "listen", "1", 0);
        int result = avformat_open_input(&input, rtmp_url.c_str(), av_find_input_format("flv"), &options);
        av_dict_free(&options);
        if (result >= 0) {
            if ((result = avformat_find_stream_info(input, nullptr)) >= 0) {
                record(input);
                log("推流结束");
            }
            avformat_close_input(&input);
        }
        {
            std::lock_guard lock(g.mutex);
            g.codec.clear();
            g.resolution.clear();
        }
        if (result < 0 && !g.quit) {
            log("无法接收推流：" + error_text(result));
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    }
}
