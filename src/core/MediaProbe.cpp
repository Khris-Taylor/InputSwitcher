#include "core/MediaProbe.hpp"
#include "core/Validation.hpp"

#include <QDateTime>
#include <QFileInfo>
#include <QHash>
#include <QSet>

#if defined(HAS_FFMPEG_AVFORMAT)
extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/dict.h>
#include <libavutil/mathematics.h>
#if defined(HAS_FFMPEG_VIDEO_DECODE)
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#endif
}
#endif

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <vector>

namespace obs_inputswitcher::media {

namespace {

constexpr int64_t kMaxMediaDurationMs = 365LL * 24LL * 3600LL * 1000LL;

QString canonicalMediaPath(const QFileInfo &fi)
{
    QString canonical = fi.canonicalFilePath();
    if (canonical.isEmpty()) {
        canonical = fi.absoluteFilePath();
    }
    return canonical;
}

} // namespace

FileMediaKind classifyFileMediaKind(const QString &filePath)
{
    const QString ext = QFileInfo(filePath).suffix().toLower();

    static const QSet<QString> kImageExts = {
        QStringLiteral("png"), QStringLiteral("jpg"), QStringLiteral("jpeg"),
        QStringLiteral("bmp"), QStringLiteral("tga"), QStringLiteral("gif"),
        QStringLiteral("webp"), QStringLiteral("tif"), QStringLiteral("tiff"),
        QStringLiteral("svg")
    };
    if (kImageExts.contains(ext)) {
        return FileMediaKind::Image;
    }

    static const QSet<QString> kAudioExts = {
        QStringLiteral("mp3"), QStringLiteral("wav"), QStringLiteral("flac"),
        QStringLiteral("aac"), QStringLiteral("m4a"), QStringLiteral("ogg"),
        QStringLiteral("oga"), QStringLiteral("opus"), QStringLiteral("wma"),
        QStringLiteral("aiff"), QStringLiteral("aif"), QStringLiteral("mka"),
        QStringLiteral("ac3")
    };
    if (kAudioExts.contains(ext)) {
        return FileMediaKind::Audio;
    }

    return FileMediaKind::Video;
}

qint64 probeFileDurationMs(const QString &filePath)
{
    if (!obs_inputswitcher::isSafeRegularMediaFile(filePath)) {
        return 0;
    }

    const QFileInfo fi(filePath);
    const QString canonical = canonicalMediaPath(fi);
    if (canonical.isEmpty()) {
        return 0;
    }

    const qint64 fileSize = fi.size();
    const qint64 modifiedMs = fi.lastModified().toMSecsSinceEpoch();

    struct CachedMediaDuration {
        qint64 size = -1;
        qint64 modifiedMs = 0;
        qint64 durationMs = 0;
    };
    static std::mutex sCacheMutex;
    static QHash<QString, CachedMediaDuration> sDurationCache;

    {
        std::lock_guard<std::mutex> lock(sCacheMutex);
        auto it = sDurationCache.constFind(canonical);
        if (it != sDurationCache.cend() &&
            it->size == fileSize &&
            it->modifiedMs == modifiedMs) {
            return it->durationMs;
        }
    }

    qint64 durationMs = 0;
#if defined(HAS_FFMPEG_AVFORMAT)
    AVFormatContext *fmtCtx = nullptr;
    AVDictionary *opts = nullptr;
    av_dict_set(&opts, "protocol_whitelist", "file", 0);
    const QByteArray pathUtf8 = canonical.toUtf8();
    const int openRet = avformat_open_input(&fmtCtx, pathUtf8.constData(), nullptr, &opts);
    av_dict_free(&opts);

    if (openRet == 0 && fmtCtx) {
        if (avformat_find_stream_info(fmtCtx, nullptr) >= 0) {
            if (fmtCtx->duration != AV_NOPTS_VALUE && fmtCtx->duration > 0) {
                durationMs = av_rescale(fmtCtx->duration, 1000, AV_TIME_BASE);
            } else {
                for (unsigned int i = 0; i < fmtCtx->nb_streams; ++i) {
                    const AVStream *st = fmtCtx->streams[i];
                    if (st && st->duration != AV_NOPTS_VALUE && st->duration > 0 && st->time_base.den > 0) {
                        const qint64 streamMs = av_rescale_q(
                            st->duration, st->time_base, AVRational{1, 1000});
                        if (streamMs > durationMs) {
                            durationMs = streamMs;
                        }
                    }
                }
            }
        }
        avformat_close_input(&fmtCtx);
    }
#endif

    durationMs = std::clamp<qint64>(durationMs, 0, kMaxMediaDurationMs);

    {
        std::lock_guard<std::mutex> lock(sCacheMutex);
        if (sDurationCache.size() >= obs_inputswitcher::kMaxCollectionItems) {
            sDurationCache.clear();
        }
        sDurationCache.insert(canonical, CachedMediaDuration{fileSize, modifiedMs, durationMs});
    }

    return durationMs;
}

bool cueFirstVideoFrame(obs_source_t *asyncVideoSource, const QString &filePath)
{
    if (!asyncVideoSource || !obs_inputswitcher::isSafeRegularMediaFile(filePath)) {
        return false;
    }

    const QFileInfo fi(filePath);
    const QString canonical = canonicalMediaPath(fi);
    if (canonical.isEmpty()) {
        return false;
    }

    const qint64 fileSize = fi.size();
    const qint64 modifiedMs = fi.lastModified().toMSecsSinceEpoch();

    struct CachedFirstFrame {
        QString canonicalPath;
        qint64 size = -1;
        qint64 modifiedMs = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t stride = 0;
        std::vector<uint8_t> pixels;
    };

    constexpr size_t kMaxFirstFrameCache = 8;
    static std::mutex sFrameMutex;
    static std::vector<CachedFirstFrame> sFrameCache;

    CachedFirstFrame matched;
    bool foundCached = false;
    {
        std::lock_guard<std::mutex> lock(sFrameMutex);
        for (size_t i = 0; i < sFrameCache.size(); ++i) {
            if (sFrameCache[i].canonicalPath == canonical &&
                sFrameCache[i].size == fileSize &&
                sFrameCache[i].modifiedMs == modifiedMs &&
                !sFrameCache[i].pixels.empty()) {
                matched = sFrameCache[i];
                if (i + 1 < sFrameCache.size()) {
                    CachedFirstFrame recent = std::move(sFrameCache[i]);
                    sFrameCache.erase(sFrameCache.begin() + static_cast<ptrdiff_t>(i));
                    sFrameCache.push_back(std::move(recent));
                }
                foundCached = true;
                break;
            }
        }
    }

#if defined(HAS_FFMPEG_AVFORMAT) && defined(HAS_FFMPEG_VIDEO_DECODE)
    if (!foundCached) {
        AVFormatContext *fmtCtx = nullptr;
        AVDictionary *opts = nullptr;
        av_dict_set(&opts, "protocol_whitelist", "file", 0);
        const QByteArray pathUtf8 = canonical.toUtf8();
        const int openRet = avformat_open_input(&fmtCtx, pathUtf8.constData(), nullptr, &opts);
        av_dict_free(&opts);

        if (openRet == 0 && fmtCtx) {
            const AVCodec *codec = nullptr;
            if (avformat_find_stream_info(fmtCtx, nullptr) >= 0) {
                const int streamIdx = av_find_best_stream(
                    fmtCtx, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
                if (streamIdx >= 0 && codec) {
                    AVCodecContext *decCtx = avcodec_alloc_context3(codec);
                    if (decCtx) {
                        const AVStream *st = fmtCtx->streams[streamIdx];
                        if (st && st->codecpar &&
                            avcodec_parameters_to_context(decCtx, st->codecpar) >= 0) {
                            decCtx->thread_count = 1;
                            if (avcodec_open2(decCtx, codec, nullptr) >= 0) {
                                AVPacket *pkt = av_packet_alloc();
                                AVFrame *frm = av_frame_alloc();
                                if (pkt && frm) {
                                    bool gotFrame = false;
                                    int packetsRead = 0;
                                    while (packetsRead < 256 && !gotFrame) {
                                        const int rr = av_read_frame(fmtCtx, pkt);
                                        if (rr < 0) {
                                            break;
                                        }
                                        if (pkt->stream_index == streamIdx) {
                                            ++packetsRead;
                                            if (avcodec_send_packet(decCtx, pkt) >= 0) {
                                                const int rf = avcodec_receive_frame(decCtx, frm);
                                                if (rf == 0 && frm->width > 0 && frm->height > 0) {
                                                    gotFrame = true;
                                                }
                                            }
                                        }
                                        av_packet_unref(pkt);
                                    }
                                    if (!gotFrame && avcodec_send_packet(decCtx, nullptr) >= 0) {
                                        while (avcodec_receive_frame(decCtx, frm) == 0) {
                                            if (frm->width > 0 && frm->height > 0) {
                                                gotFrame = true;
                                                break;
                                            }
                                        }
                                    }

                                    if (gotFrame) {
                                        int dstW = frm->width;
                                        int dstH = frm->height;
                                        if (dstW > 1920 || dstH > 1080) {
                                            const double scale = std::min(
                                                1920.0 / static_cast<double>(dstW),
                                                1080.0 / static_cast<double>(dstH));
                                            dstW = std::max(8, static_cast<int>(dstW * scale) & ~7);
                                            dstH = std::max(2, static_cast<int>(dstH * scale) & ~1);
                                        } else {
                                            dstW = std::max(8, dstW & ~7);
                                            dstH = std::max(2, dstH & ~1);
                                        }

                                        SwsContext *sws = sws_getContext(
                                            frm->width,
                                            frm->height,
                                            static_cast<AVPixelFormat>(frm->format),
                                            dstW,
                                            dstH,
                                            AV_PIX_FMT_BGRA,
                                            SWS_BILINEAR,
                                            nullptr,
                                            nullptr,
                                            nullptr);
                                        if (sws) {
                                            const uint32_t stride = static_cast<uint32_t>(dstW * 4);
                                            std::vector<uint8_t> bgra(
                                                static_cast<size_t>(stride) * static_cast<size_t>(dstH));
                                            uint8_t *dstData[4] = { bgra.data(), nullptr, nullptr, nullptr };
                                            int dstLinesize[4] = { static_cast<int>(stride), 0, 0, 0 };
                                            sws_scale(sws,
                                                      frm->data,
                                                      frm->linesize,
                                                      0,
                                                      frm->height,
                                                      dstData,
                                                      dstLinesize);
                                            sws_freeContext(sws);

                                            matched.canonicalPath = canonical;
                                            matched.size = fileSize;
                                            matched.modifiedMs = modifiedMs;
                                            matched.width = static_cast<uint32_t>(dstW);
                                            matched.height = static_cast<uint32_t>(dstH);
                                            matched.stride = stride;
                                            matched.pixels = std::move(bgra);
                                            foundCached = true;

                                            std::lock_guard<std::mutex> lock(sFrameMutex);
                                            if (sFrameCache.size() >= kMaxFirstFrameCache) {
                                                sFrameCache.erase(sFrameCache.begin());
                                            }
                                            sFrameCache.push_back(matched);
                                        }
                                    }
                                }
                                av_frame_free(&frm);
                                av_packet_free(&pkt);
                            }
                        }
                        avcodec_free_context(&decCtx);
                    }
                }
            }
            avformat_close_input(&fmtCtx);
        }
    }
#endif

    if (!foundCached || matched.width == 0 || matched.height == 0 || matched.pixels.empty()) {
        return false;
    }

    struct obs_source_frame obsFrame = {};
    obsFrame.data[0] = matched.pixels.data();
    obsFrame.linesize[0] = matched.stride;
    obsFrame.width = matched.width;
    obsFrame.height = matched.height;
    obsFrame.timestamp = 0;
    obsFrame.format = VIDEO_FORMAT_BGRA;
    obsFrame.full_range = true;
    obs_source_preload_video(asyncVideoSource, &obsFrame);
    obs_source_show_preloaded_video(asyncVideoSource);
    return true;
}

} // namespace obs_inputswitcher::media
