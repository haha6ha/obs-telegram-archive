// 缩略图和每分钟截图的拼图
#include "app.h"

#include <windows.h>
#include <objidl.h>
#include <algorithm>
#include <cmath>
#include <memory>
#include <stdexcept>
#include <vector>
using std::max;
using std::min;
#include <gdiplus.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

static void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

class Video {
public:
    explicit Video(const fs::path& path) {
        check(avformat_open_input(&format, utf8(path).c_str(), nullptr, nullptr) >= 0, tr("无法打开视频", "cannot open the video"));
        check(avformat_find_stream_info(format, nullptr) >= 0, tr("无法读取视频信息", "cannot read the video information"));
        const AVCodec* codec = nullptr;
        index = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
        check(index >= 0 && codec, tr("没有可解码的视频", "no video that can be decoded"));
        decoder = avcodec_alloc_context3(codec);
        avcodec_parameters_to_context(decoder, format->streams[index]->codecpar);
        decoder->thread_count = 2;
        check(avcodec_open2(decoder, codec, nullptr) >= 0, tr("无法打开解码器", "cannot open the decoder"));
        scaler->flags = SWS_LANCZOS;
    }
    ~Video() {
        av_packet_free(&packet);
        av_frame_free(&frame);
        sws_free_context(&scaler);
        avcodec_free_context(&decoder);
        avformat_close_input(&format);
    }

    int duration() const { return int(max<int64_t>(format->duration, 0) / AV_TIME_BASE); }
    double seconds() const { return max<int64_t>(format->duration, 0) / double(AV_TIME_BASE); }
    int width() const { return decoder->width; }
    int height() const { return decoder->height; }

    // 把 seconds 处（之前最近的关键帧）的画面缩放后写进 32 位图像
    void draw(int seconds, uint8_t* pixels, int stride, int w, int h) {
        check(av_seek_frame(format, -1, seconds * int64_t(AV_TIME_BASE), AVSEEK_FLAG_BACKWARD) >= 0, tr("无法定位画面", "cannot seek in the video"));
        avcodec_flush_buffers(decoder);
        read_frame();
        AVFrame* target = av_frame_alloc();
        target->format = AV_PIX_FMT_BGRA;
        target->width = w;
        target->height = h;
        bool ok = av_frame_get_buffer(target, 0) >= 0 && sws_scale_frame(scaler, target, frame) >= 0;
        for (int y = 0; ok && y < h; y++) memcpy(pixels + y * stride, target->data[0] + y * target->linesize[0], w * 4);
        av_frame_free(&target);
        av_frame_unref(frame);
        check(ok, tr("无法缩放画面", "cannot scale the picture"));
    }

private:
    void read_frame() {
        while (true) {
            int result = avcodec_receive_frame(decoder, frame);
            if (result >= 0) return;
            check(result == AVERROR(EAGAIN), tr("无法解码画面", "cannot decode the picture"));
            result = av_read_frame(format, packet);
            if (result < 0) {
                avcodec_send_packet(decoder, nullptr);
                continue;
            }
            if (packet->stream_index == index) avcodec_send_packet(decoder, packet);
            av_packet_unref(packet);
        }
    }

    AVFormatContext* format = nullptr;
    AVCodecContext* decoder = nullptr;
    SwsContext* scaler = sws_alloc_context();
    AVFrame* frame = av_frame_alloc();
    AVPacket* packet = av_packet_alloc();
    int index = -1;
};

static void save_jpeg(Gdiplus::Bitmap& image, const fs::path& path) {
    static const CLSID jpeg = {0x557cf401, 0x1a04, 0x11d3, {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};
    ULONG quality = 95;
    Gdiplus::EncoderParameters parameters{};
    parameters.Count = 1;
    parameters.Parameter[0] = {Gdiplus::EncoderQuality, 1, Gdiplus::EncoderParameterValueTypeLong, &quality};
    check(image.Save(path.c_str(), &jpeg, &parameters) == Gdiplus::Ok, tr("无法保存图片", "cannot save the picture"));
}

VideoInfo make_thumbnail(const fs::path& path, const fs::path& jpeg) {
    Video video(path);
    VideoInfo info;
    info.duration = video.duration();
    info.width = video.width();
    info.height = video.height();
    double scale = 320.0 / max(info.width, info.height);
    info.thumb_width = max(1, int(info.width * scale));
    info.thumb_height = max(1, int(info.height * scale));
    std::vector<uint8_t> pixels(size_t(info.thumb_width) * info.thumb_height * 4);
    video.draw(0, pixels.data(), info.thumb_width * 4, info.thumb_width, info.thumb_height);
    Gdiplus::Bitmap image(info.thumb_width, info.thumb_height, info.thumb_width * 4, PixelFormat32bppRGB, pixels.data());
    save_jpeg(image, jpeg);
    return info;
}

// 每分钟截一张图，标上时间，拼成一张大图
void make_sheet(const fs::path& path, const fs::path& jpeg, VideoInfo& info) {
    Video video(path);
    int count = max(1, int(std::ceil(video.seconds() / SHOT_SECONDS)));
    int columns = int(std::ceil(std::sqrt(count)));
    int rows = (count + columns - 1) / columns;
    int w = PHOTO_SIZE / columns;
    int h = int(std::lround(double(w) * video.height() / video.width()));
    info.sheet_width = w * columns;
    info.sheet_height = h * rows;
    int stride = info.sheet_width * 4;
    std::vector<uint8_t> pixels(size_t(stride) * info.sheet_height);
    for (int i = 0; i < count; i++)
        video.draw(i * SHOT_SECONDS, pixels.data() + size_t(i / columns * h) * stride + i % columns * w * 4, stride, w, h);

    Gdiplus::Bitmap image(info.sheet_width, info.sheet_height, stride, PixelFormat32bppRGB, pixels.data());
    Gdiplus::Graphics graphics(&image);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    Gdiplus::FontFamily family(L"Segoe UI");
    Gdiplus::Pen outline(Gdiplus::Color(0, 0, 0), 4);
    outline.SetLineJoin(Gdiplus::LineJoinRound);
    Gdiplus::SolidBrush fill(Gdiplus::Color(255, 255, 255));
    for (int i = 0; i < count; i++) {
        int t = i * SHOT_SECONDS;
        wchar_t text[32];
        swprintf(text, 32, L"%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60);
        Gdiplus::GraphicsPath label;
        label.AddString(text, -1, &family, Gdiplus::FontStyleBold, max(h / 12.0f, 14.0f),
                        Gdiplus::PointF(i % columns * w + 6.0f, i / columns * h + 4.0f), nullptr);
        graphics.DrawPath(&outline, &label);
        graphics.FillPath(&fill, &label);
    }
    save_jpeg(image, jpeg);
}
