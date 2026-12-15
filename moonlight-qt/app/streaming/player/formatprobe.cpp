// VipleStream 2.0 §VR-PLAYER-DETECT（2026-12-01）：見 formatprobe.h
#include "formatprobe.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include <libavutil/spherical.h>
#include <libavutil/stereo3d.h>
#include <libswscale/swscale.h>
}

namespace playerprobe {

namespace {

uint64_t nowMs()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

void applyStereo(const AVStereo3D* s3, playerfmt::Hints* out)
{
    out->haveStereo = true;
    out->stereo = s3->type == AV_STEREO3D_SIDEBYSIDE ? playerfmt::Stereo::LeftRight
                  : s3->type == AV_STEREO3D_TOPBOTTOM ? playerfmt::Stereo::TopBottom
                                                      : playerfmt::Stereo::Mono;
    // 其他排法（逐行、棋盤、frame sequence）我們畫不了：當成沒說
    if (s3->type != AV_STEREO3D_SIDEBYSIDE && s3->type != AV_STEREO3D_TOPBOTTOM && s3->type != AV_STEREO3D_2D) {
        out->haveStereo = false;
        out->stereo = playerfmt::Stereo::Mono;
    }
    // MV-HEVC（Apple 空間影片）：兩眼是兩個 view。FFmpeg 的 mov 給的是 UNSPEC；解碼器預設只輸出基本 view（左眼）→ 當 2D 播
    if (s3->type == AV_STEREO3D_UNSPEC) {
        out->multiView = true;
    }
    if (s3->horizontal_field_of_view.num > 0 && s3->horizontal_field_of_view.den > 0) {
        const double fov = av_q2d(s3->horizontal_field_of_view);
        if (fov >= 120.0 && fov <= 270.0) {
            out->fisheyeFovDeg = static_cast<int>(std::lround(fov));
        }
    }
}

}  // namespace

void readHints(const AVStream* st, playerfmt::Hints* out)
{
    const AVCodecParameters* vp = st->codecpar;
    if (const AVPacketSideData* sd = av_packet_side_data_get(vp->coded_side_data, vp->nb_coded_side_data, AV_PKT_DATA_SPHERICAL)) {
        // §REVIEW-1215 R055：不修——不拿編譯時的 sizeof 當 side data 的下限：side data 由執行期的 libavutil 配置，
        // 它比編譯用的標頭舊時結構較小，合法影片的中繼資料會整筆被忽略。只擋空指標。
        if (sd->data != nullptr) {
            const AVSphericalMapping* sm = reinterpret_cast<const AVSphericalMapping*>(sd->data);
            out->haveSpherical = true;
            switch (sm->projection) {
            case AV_SPHERICAL_EQUIRECTANGULAR:
            case AV_SPHERICAL_EQUIRECTANGULAR_TILE: {
                out->sphericalEquirect = true;
                // 180°：左右邊界各裁掉約四分之一（Google 的 VR180 寫 bound_left＝bound_right＝0x40000000）
                const double lr = (static_cast<double>(sm->bound_left) + static_cast<double>(sm->bound_right)) / 4294967296.0;
                out->spherical180 = lr > 0.4;
                break;
            }
            case AV_SPHERICAL_HALF_EQUIRECTANGULAR:
                out->sphericalEquirect = true;
                out->spherical180 = true;
                break;
            case AV_SPHERICAL_CUBEMAP:
                out->sphericalCube = true;
                break;
            case AV_SPHERICAL_FISHEYE:
                out->sphericalFisheye = true;
                break;
            default:
                // RECTILINEAR（Apple 的平面空間影片）、PARAMETRIC_IMMERSIVE：照平面
                out->haveSpherical = false;
                break;
            }
        }
    }
    if (const AVPacketSideData* sd = av_packet_side_data_get(vp->coded_side_data, vp->nb_coded_side_data, AV_PKT_DATA_STEREO3D)) {
        // §REVIEW-1215 R055：不修——同上，不比對 sizeof(AVStereo3D)，只擋空指標
        if (sd->data != nullptr) {
            applyStereo(reinterpret_cast<const AVStereo3D*>(sd->data), out);
        }
    }
}

bool probeStills(AVFormatContext* fmt, int videoStream, const Params& p, Result* out)
{
    const uint64_t t0 = nowMs();
    if (fmt == nullptr || videoStream < 0 || videoStream >= static_cast<int>(fmt->nb_streams)) {
        out->note = "no video stream";
        return false;
    }
    AVStream* vs = fmt->streams[videoStream];
    const AVCodec* dec = avcodec_find_decoder(vs->codecpar->codec_id);
    if (dec == nullptr) {
        out->note = "no software decoder";
        return false;
    }
    AVCodecContext* ctx = avcodec_alloc_context3(dec);
    if (ctx == nullptr || avcodec_parameters_to_context(ctx, vs->codecpar) < 0) {
        avcodec_free_context(&ctx);
        out->note = "decoder setup failed";
        return false;
    }
    ctx->thread_count = 2;
    // 只解關鍵幀：seek 之後第一張就是，不用把整個 GOP 解完
    ctx->skip_frame = AVDISCARD_NONKEY;
    // §REVIEW-1205 U038#1：解碼器的影格大小上限（預設是 INT_MAX 個像素）。16384×16384 比任何實際的 VR 片都大
    ctx->max_pixels = 16384LL * 16384LL;
    if (avcodec_open2(ctx, dec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        out->note = "decoder open failed";
        return false;
    }
    const AVRational sar = vs->codecpar->sample_aspect_ratio.num > 0 ? vs->codecpar->sample_aspect_ratio : AVRational{1, 1};
    const double dur = fmt->duration > 0 ? static_cast<double>(fmt->duration) / AV_TIME_BASE : 0.0;
    // §REVIEW-1205 U038#2：time_base 不合法（壞檔）就算不出 seek 的時間戳，改走「從頭解」
    const bool seekable = dur > 4.0 && vs->time_base.num > 0 && vs->time_base.den > 0 &&
                          (fmt->pb == nullptr || (fmt->pb->seekable & AVIO_SEEKABLE_NORMAL) != 0);
    // 時間點：分散在 8%～85%（片頭片尾常是黑的或字卡）。不能 seek 的從頭一路解，每隔幾張關鍵幀取一張
    std::vector<double> at;
    if (seekable) {
        const int n = std::max(1, p.stills);
        for (int i = 0; i < n; i++) {
            at.push_back(dur * (0.08 + 0.77 * (n == 1 ? 0.5 : static_cast<double>(i) / (n - 1))));
        }
    }
    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    SwsContext* sws = nullptr;
    int keyframesSeen = 0;
    size_t nextAt = 0;
    bool ok = true;
    auto timeUp = [&]() {
        return (p.abort != nullptr && p.abort->load(std::memory_order_acquire)) ||
               nowMs() - t0 > static_cast<uint64_t>(std::max(500, p.budgetMs));
    };
    auto takeFrame = [&](AVFrame* f) {
        if (const AVFrameSideData* sd = av_frame_get_side_data(f, AV_FRAME_DATA_STEREO3D)) {
            // §REVIEW-1215 R055：不修——同上，不比對 sizeof(AVStereo3D)，只擋空指標
            if (sd->data != nullptr) {
                playerfmt::Hints h;
                applyStereo(reinterpret_cast<const AVStereo3D*>(sd->data), &h);
                if (h.haveStereo && h.stereo != playerfmt::Stereo::Mono) {
                    out->frameHints.haveStereo = true;
                    out->frameHints.stereo = h.stereo;
                    out->frameHints.fromSei = true;
                }
            }
        }
        const AVRational fsar = f->sample_aspect_ratio.num > 0 ? f->sample_aspect_ratio : sar;
        // §REVIEW-1205 U038#1：尺寸交給 stillSize()（擋掉 0 寬高與極端的 SAR；見 formatprobe.h）
        StillSize size;
        if (!stillSize(f->width, f->height, fsar.num, fsar.den, p.maxWidth, &size)) {
            return;
        }
        out->frameAspect = static_cast<float>(size.aspect);
        const int dw = size.w;
        const int dh = size.h;
        sws = sws_getCachedContext(sws, f->width, f->height, static_cast<AVPixelFormat>(f->format), dw, dh, AV_PIX_FMT_GRAY8, SWS_AREA,
                                   nullptr, nullptr, nullptr);
        if (sws == nullptr) {
            return;
        }
        playerdetect::Image img;
        img.w = dw;
        img.h = dh;
        img.px.resize(static_cast<size_t>(dw) * dh);
        uint8_t* dst[4] = {img.px.data(), nullptr, nullptr, nullptr};
        int dstStride[4] = {dw, 0, 0, 0};
        if (sws_scale(sws, f->data, f->linesize, 0, f->height, dst, dstStride) > 0) {
            out->images.push_back(std::move(img));
        }
    };
    auto decodeOne = [&]() -> bool {
        // 讀到解出一張為止
        while (!timeUp()) {
            const int r = av_read_frame(fmt, pkt);
            if (r < 0) {
                avcodec_send_packet(ctx, nullptr);
                const bool got = avcodec_receive_frame(ctx, frame) >= 0;
                if (got) {
                    takeFrame(frame);
                    av_frame_unref(frame);
                }
                return got;
            }
            if (pkt->stream_index != videoStream) {
                av_packet_unref(pkt);
                continue;
            }
            const bool key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
            if (!seekable && key) {
                keyframesSeen++;
            }
            const int s = avcodec_send_packet(ctx, pkt);
            av_packet_unref(pkt);
            if (s < 0 && s != AVERROR(EAGAIN)) {
                continue;
            }
            while (avcodec_receive_frame(ctx, frame) >= 0) {
                takeFrame(frame);
                av_frame_unref(frame);
                return true;
            }
        }
        return false;
    };
    if (seekable) {
        for (; nextAt < at.size() && !timeUp(); nextAt++) {
            int64_t ts = 0;
            if (!seekTimestamp(at[nextAt], vs->time_base.num, vs->time_base.den, &ts)) {
                continue;
            }
            if (av_seek_frame(fmt, videoStream, ts, AVSEEK_FLAG_BACKWARD) < 0) {
                continue;
            }
            avcodec_flush_buffers(ctx);
            decodeOne();
        }
    }
    else {
        // 從頭解：每一張關鍵幀都試，最多 p.stills 張
        while (static_cast<int>(out->images.size()) < p.stills && !timeUp()) {
            if (!decodeOne()) {
                break;
            }
        }
    }
    sws_freeContext(sws);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    out->decodedMs = static_cast<int>(nowMs() - t0);
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%d stills in %d ms (%s)", static_cast<int>(out->images.size()), out->decodedMs,
                  seekable ? "seek" : "from start");
    out->note = buf;
    ok = !out->images.empty();
    return ok;
}

bool probeFile(const std::string& path, const Params& p, playerfmt::Hints* hints, Result* out, std::string* error)
{
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0) {
        *error = "cannot open";
        return false;
    }
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        *error = "no stream info";
        return false;
    }
    const int vs = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vs < 0) {
        avformat_close_input(&fmt);
        *error = "no video";
        return false;
    }
    readHints(fmt->streams[vs], hints);
    const bool ok = probeStills(fmt, vs, p, out);
    avformat_close_input(&fmt);
    if (!ok) {
        *error = out->note;
    }
    return ok;
}

}  // namespace playerprobe
