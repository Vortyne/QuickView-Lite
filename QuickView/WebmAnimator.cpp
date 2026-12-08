// WebM playback for QuickView Lite: a silent, looping video shown through the
// same animation pipeline as GIF/WebP.
//
//   container  libwebm (mkvparser), reading straight from the memory-mapped file
//   VP8 / VP9  libvpx (8-bit and 10/12-bit profiles)
//   AV1        dav1d (already linked for AVIF)
//   YUV->BGRA  libyuv
//
// Everything is decoded in software with bundled libraries, so playback does
// not depend on the Store "VP9 Video Extensions". Audio tracks are ignored.

#include "AnimationDecoder.h"
#include "MappedFile.h"

#include <webm/mkvparser/mkvparser.h>
#include <vpx/vpx_decoder.h>
#include <vpx/vp8dx.h>
#include <dav1d/dav1d.h>
#include <libyuv.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace QuickView {

namespace {

// mkvparser reader over the mapped file: no copies, no extra file handles.
class MappedMkvReader final : public mkvparser::IMkvReader {
public:
    explicit MappedMkvReader(std::shared_ptr<MappedFile> file) : m_file(std::move(file)) {}

    int Read(long long pos, long len, unsigned char* buf) override {
        if (pos < 0 || len < 0) return -1;
        const auto size = static_cast<long long>(m_file->size());
        if (pos > size || len > size - pos) return -1;
        if (len > 0) std::memcpy(buf, m_file->data() + pos, static_cast<size_t>(len));
        return 0;
    }

    int Length(long long* total, long long* available) override {
        const auto size = static_cast<long long>(m_file->size());
        if (total) *total = size;
        if (available) *available = size;
        return 0;
    }

private:
    std::shared_ptr<MappedFile> m_file;
};

enum class VideoCodec { None, VP8, VP9, AV1 };

struct FrameEntry {
    long long pos = 0;      // byte offset of the compressed frame in the file
    long len = 0;
    long long timeNs = 0;
    bool key = false;
};

constexpr uint32_t kDefaultDelayMs = 33;

class WebmAnimator final : public IAnimationDecoder {
public:
    ~WebmAnimator() override { CloseDecoder(); }

    bool Initialize(std::shared_ptr<MappedFile> file, PixelFormat /*preferredFormat*/) override {
        if (!file || !file->IsValid()) return false;
        m_file = std::move(file);
        m_reader = std::make_unique<MappedMkvReader>(m_file);

        long long pos = 0;
        mkvparser::EBMLHeader ebml;
        if (ebml.Parse(m_reader.get(), pos) < 0) return false;

        mkvparser::Segment* rawSegment = nullptr;
        if (mkvparser::Segment::CreateInstance(m_reader.get(), pos, rawSegment) != 0 || !rawSegment) return false;
        m_segment.reset(rawSegment);
        if (m_segment->Load() < 0) return false;

        const mkvparser::Tracks* tracks = m_segment->GetTracks();
        if (!tracks) return false;
        const mkvparser::VideoTrack* video = nullptr;
        for (unsigned long i = 0; i < tracks->GetTracksCount(); ++i) {
            const mkvparser::Track* track = tracks->GetTrackByIndex(i);
            if (!track) continue;
            if (track->GetType() == mkvparser::Track::kAudio) m_hasAudio = true;
            else if (!video && track->GetType() == mkvparser::Track::kVideo) video = static_cast<const mkvparser::VideoTrack*>(track);
        }
        if (!video || !video->GetCodecId()) return false;

        const std::string_view codecId = video->GetCodecId();
        if (codecId == "V_VP8") m_codec = VideoCodec::VP8;
        else if (codecId == "V_VP9") m_codec = VideoCodec::VP9;
        else if (codecId == "V_AV1") m_codec = VideoCodec::AV1;
        else return false;

        IndexFrames(video->GetNumber());
        if (m_frames.empty()) return false;
        if (!m_frames.front().key) m_frames.front().key = true; // always decodable from the start

        return OpenDecoder();
    }

    std::shared_ptr<RawImageFrame> GetNextFrame() override {
        // At the end the player loops via SeekToFrame(0). Hidden frames (no
        // picture out) are decoded and skipped.
        while (m_next < m_frames.size()) {
            const uint32_t index = static_cast<uint32_t>(m_next++);
            if (!DecodeEntry(index, false)) return nullptr;
            if (m_haveImage) return EmitFrame(index);
        }
        return nullptr;
    }

    std::shared_ptr<RawImageFrame> SeekToFrame(uint32_t targetIndex) override {
        if (m_frames.empty()) return nullptr;
        if (targetIndex >= m_frames.size()) targetIndex = static_cast<uint32_t>(m_frames.size() - 1);
        if (targetIndex == m_next) return GetNextFrame();

        // Restart from the closest keyframe unless the target is just ahead.
        size_t start = targetIndex;
        while (start > 0 && !m_frames[start].key) --start;
        if (!(m_next <= targetIndex && m_next > start)) {
            if (!ResetDecoder()) return nullptr;
            m_next = start;
        }
        while (m_next < targetIndex) {
            if (!DecodeEntry(static_cast<uint32_t>(m_next), false)) return nullptr;
            ++m_next;
        }
        return GetNextFrame();
    }

    uint32_t GetTotalFrames() const override { return static_cast<uint32_t>(m_frames.size()); }

    // Always played through the animation path, even a one-frame clip.
    bool IsAnimated() const override { return !m_frames.empty(); }
    bool HasAudio() const override { return m_hasAudio; }

private:
    void IndexFrames(long long trackNumber) {
        const mkvparser::Cluster* cluster = m_segment->GetFirst();
        while (cluster && !cluster->EOS()) {
            const mkvparser::BlockEntry* entry = nullptr;
            if (cluster->GetFirst(entry) < 0) break;
            while (entry && !entry->EOS()) {
                const mkvparser::Block* block = entry->GetBlock();
                if (block && block->GetTrackNumber() == trackNumber) {
                    const long long timeNs = block->GetTime(cluster);
                    for (int f = 0; f < block->GetFrameCount(); ++f) {
                        const mkvparser::Block::Frame& frame = block->GetFrame(f);
                        if (frame.len <= 0) continue;
                        m_frames.push_back({ frame.pos, frame.len, timeNs, block->IsKey() && f == 0 });
                    }
                }
                if (cluster->GetNext(entry, entry) < 0) break;
            }
            cluster = m_segment->GetNext(cluster);
        }
        std::stable_sort(m_frames.begin(), m_frames.end(),
                         [](const FrameEntry& a, const FrameEntry& b) { return a.timeNs < b.timeNs; });
    }

    uint32_t DelayMsFor(size_t index) const {
        long long deltaNs = 0;
        if (index + 1 < m_frames.size()) {
            deltaNs = m_frames[index + 1].timeNs - m_frames[index].timeNs;
        } else if (index > 0) {
            deltaNs = m_frames[index].timeNs - m_frames[index - 1].timeNs;
        }
        if (deltaNs <= 0) return kDefaultDelayMs;
        return static_cast<uint32_t>((std::max)(1LL, (deltaNs + 500'000) / 1'000'000));
    }

    // ---- decoder lifetime ---------------------------------------------------

    bool OpenDecoder() {
        if (m_codec == VideoCodec::AV1) {
            Dav1dSettings settings;
            dav1d_default_settings(&settings);
            settings.n_threads = 0;          // auto
            settings.max_frame_delay = 1;    // one frame in, one frame out
            return dav1d_open(&m_dav1d, &settings) == 0;
        }
        vpx_codec_dec_cfg_t cfg{};
        cfg.threads = 4;
        vpx_codec_iface_t* iface = (m_codec == VideoCodec::VP8) ? vpx_codec_vp8_dx() : vpx_codec_vp9_dx();
        if (vpx_codec_dec_init(&m_vpx, iface, &cfg, 0) != VPX_CODEC_OK) return false;
        m_vpxOpen = true;
        return true;
    }

    void CloseDecoder() {
        if (m_vpxOpen) {
            vpx_codec_destroy(&m_vpx);
            m_vpxOpen = false;
        }
        if (m_dav1d) {
            dav1d_picture_unref(&m_av1Pic);
            dav1d_close(&m_dav1d);
        }
        m_haveImage = false;
    }

    bool ResetDecoder() {
        if (m_codec == VideoCodec::AV1 && m_dav1d) {
            dav1d_flush(m_dav1d);
            dav1d_picture_unref(&m_av1Pic);
            m_haveImage = false;
            return true;
        }
        CloseDecoder();
        return OpenDecoder();
    }

    // Decodes one compressed frame. The picture stays in the decoder (VP8/VP9)
    // or in m_av1Pic (AV1) until the next call, so EmitFrame can convert it.
    bool DecodeEntry(uint32_t index, bool wantPicture) {
        const FrameEntry& e = m_frames[index];
        if (e.pos < 0 || e.len <= 0 || static_cast<size_t>(e.pos) + static_cast<size_t>(e.len) > m_file->size()) return false;
        const uint8_t* data = m_file->data() + e.pos;

        if (m_codec == VideoCodec::AV1) {
            Dav1dData in{};
            uint8_t* buf = dav1d_data_create(&in, static_cast<size_t>(e.len));
            if (!buf) return false;
            std::memcpy(buf, data, static_cast<size_t>(e.len));
            dav1d_picture_unref(&m_av1Pic);
            m_haveImage = false;
            for (int guard = 0; guard < 64; ++guard) {
                int res = in.sz ? dav1d_send_data(m_dav1d, &in) : 0;
                if (res < 0 && res != DAV1D_ERR(EAGAIN)) { dav1d_data_unref(&in); return false; }
                res = dav1d_get_picture(m_dav1d, &m_av1Pic);
                if (res == 0) { m_haveImage = true; break; }
                if (res != DAV1D_ERR(EAGAIN)) { dav1d_data_unref(&in); return false; }
                if (!in.sz) break;
            }
            if (in.sz) dav1d_data_unref(&in);
            return m_haveImage || !wantPicture;
        }

        if (vpx_codec_decode(&m_vpx, data, static_cast<unsigned int>(e.len), nullptr, 0) != VPX_CODEC_OK) return false;
        vpx_codec_iter_t iter = nullptr;
        m_vpxImage = vpx_codec_get_frame(&m_vpx, &iter);
        m_haveImage = (m_vpxImage != nullptr);
        return m_haveImage || !wantPicture;
    }

    // ---- YUV -> BGRA ----------------------------------------------------------

    std::shared_ptr<RawImageFrame> EmitFrame(uint32_t index) {
        if (!m_haveImage) return nullptr;

        int w = 0, h = 0;
        if (m_codec == VideoCodec::AV1) {
            w = m_av1Pic.p.w;
            h = m_av1Pic.p.h;
        } else {
            w = static_cast<int>(m_vpxImage->d_w);
            h = static_cast<int>(m_vpxImage->d_h);
        }
        if (w <= 0 || h <= 0) return nullptr;

        auto frame = std::make_shared<RawImageFrame>();
        const int stride = w * 4;
        frame->pixels = static_cast<uint8_t*>(_aligned_malloc(static_cast<size_t>(stride) * h, 64));
        if (!frame->pixels) return nullptr;
        frame->memoryDeleter = MemoryDeleter::FromAlignedFree();

        const bool ok = (m_codec == VideoCodec::AV1) ? ConvertAv1(frame->pixels, stride, w, h)
                                                     : ConvertVpx(frame->pixels, stride, w, h);
        if (!ok) return nullptr;

        frame->width = w;
        frame->height = h;
        frame->stride = stride;
        frame->format = PixelFormat::BGRA8888;
        frame->quality = DecodeQuality::Full;
        frame->frameMeta.index = index;
        frame->frameMeta.delayMs = DelayMsFor(index);
        frame->frameMeta.totalFrames = static_cast<uint32_t>(m_frames.size());
        frame->frameMeta.disposal = FrameDisposalMode::Keep;
        frame->frameMeta.isDelta = false;
        return frame;
    }

    // libyuv "ARGB" is B,G,R,A in memory, i.e. our BGRA8888.
    bool ConvertVpx(uint8_t* dst, int dstStride, int w, int h) const {
        const vpx_image_t* img = m_vpxImage;
        const bool bt709 = (img->cs == VPX_CS_BT_709);
        const bool fullRange = (img->range == VPX_CR_FULL_RANGE);
        const libyuv::YuvConstants* k = fullRange ? (bt709 ? &libyuv::kYuvF709Constants : &libyuv::kYuvJPEGConstants)
                                                  : (bt709 ? &libyuv::kYuvH709Constants : &libyuv::kYuvI601Constants);
        const uint8_t* y = img->planes[VPX_PLANE_Y];
        const uint8_t* u = img->planes[VPX_PLANE_U];
        const uint8_t* v = img->planes[VPX_PLANE_V];
        const int sy = img->stride[VPX_PLANE_Y], su = img->stride[VPX_PLANE_U], sv = img->stride[VPX_PLANE_V];

        switch (img->fmt) {
            case VPX_IMG_FMT_I420:
            case VPX_IMG_FMT_YV12:
                return libyuv::I420ToARGBMatrix(y, sy, u, su, v, sv, dst, dstStride, k, w, h) == 0;
            case VPX_IMG_FMT_I422:
                return libyuv::I422ToARGBMatrix(y, sy, u, su, v, sv, dst, dstStride, k, w, h) == 0;
            case VPX_IMG_FMT_I444:
                return libyuv::I444ToARGBMatrix(y, sy, u, su, v, sv, dst, dstStride, k, w, h) == 0;
            case VPX_IMG_FMT_I42016:
                return Convert16(img->bit_depth, VPX_IMG_FMT_I42016, y, sy, u, su, v, sv, dst, dstStride, k, w, h);
            case VPX_IMG_FMT_I42216:
                return Convert16(img->bit_depth, VPX_IMG_FMT_I42216, y, sy, u, su, v, sv, dst, dstStride, k, w, h);
            case VPX_IMG_FMT_I44416:
                return Convert16(img->bit_depth, VPX_IMG_FMT_I44416, y, sy, u, su, v, sv, dst, dstStride, k, w, h);
            default:
                return false;
        }
    }

    bool ConvertAv1(uint8_t* dst, int dstStride, int w, int h) const {
        const Dav1dPicture& pic = m_av1Pic;
        const bool bt709 = (pic.seq_hdr && pic.seq_hdr->mtrx == DAV1D_MC_BT709);
        const bool fullRange = (pic.seq_hdr && pic.seq_hdr->color_range);
        const libyuv::YuvConstants* k = fullRange ? (bt709 ? &libyuv::kYuvF709Constants : &libyuv::kYuvJPEGConstants)
                                                  : (bt709 ? &libyuv::kYuvH709Constants : &libyuv::kYuvI601Constants);
        const auto* y = static_cast<const uint8_t*>(pic.data[0]);
        const auto* u = static_cast<const uint8_t*>(pic.data[1]);
        const auto* v = static_cast<const uint8_t*>(pic.data[2]);
        const int sy = static_cast<int>(pic.stride[0]);
        const int suv = static_cast<int>(pic.stride[1]);

        if (pic.p.layout == DAV1D_PIXEL_LAYOUT_I400) {
            return pic.p.bpc == 8 && libyuv::I400ToARGBMatrix(y, sy, dst, dstStride, k, w, h) == 0;
        }
        if (pic.p.bpc == 8) {
            switch (pic.p.layout) {
                case DAV1D_PIXEL_LAYOUT_I420: return libyuv::I420ToARGBMatrix(y, sy, u, suv, v, suv, dst, dstStride, k, w, h) == 0;
                case DAV1D_PIXEL_LAYOUT_I422: return libyuv::I422ToARGBMatrix(y, sy, u, suv, v, suv, dst, dstStride, k, w, h) == 0;
                case DAV1D_PIXEL_LAYOUT_I444: return libyuv::I444ToARGBMatrix(y, sy, u, suv, v, suv, dst, dstStride, k, w, h) == 0;
                default: return false;
            }
        }
        const vpx_img_fmt_t layout = (pic.p.layout == DAV1D_PIXEL_LAYOUT_I444) ? VPX_IMG_FMT_I44416
                                   : (pic.p.layout == DAV1D_PIXEL_LAYOUT_I422) ? VPX_IMG_FMT_I42216
                                                                               : VPX_IMG_FMT_I42016;
        return Convert16(static_cast<unsigned>(pic.p.bpc), layout, y, sy, u, suv, v, suv, dst, dstStride, k, w, h);
    }

    // 10/12-bit planes (strides in bytes). libyuv converts 10-bit directly;
    // 12-bit is shifted down to 10 first.
    static bool Convert16(unsigned bitDepth, vpx_img_fmt_t layout,
                          const uint8_t* y, int sy, const uint8_t* u, int su, const uint8_t* v, int sv,
                          uint8_t* dst, int dstStride, const libyuv::YuvConstants* k, int w, int h) {
        const int chromaW = (layout == VPX_IMG_FMT_I44416) ? w : (w + 1) / 2;
        const int chromaH = (layout == VPX_IMG_FMT_I42016) ? (h + 1) / 2 : h;

        std::vector<uint16_t> scratch;
        auto plane10 = [&](const uint8_t* src, int strideBytes, int pw, int ph, int& outStride) -> const uint16_t* {
            if (bitDepth <= 10) {
                outStride = strideBytes / 2;
                return reinterpret_cast<const uint16_t*>(src);
            }
            const size_t base = scratch.size();
            scratch.resize(base + static_cast<size_t>(pw) * ph);
            const int shift = static_cast<int>(bitDepth) - 10;
            for (int row = 0; row < ph; ++row) {
                const auto* s = reinterpret_cast<const uint16_t*>(src + static_cast<ptrdiff_t>(strideBytes) * row);
                for (int x = 0; x < pw; ++x) scratch[base + static_cast<size_t>(row) * pw + x] = static_cast<uint16_t>(s[x] >> shift);
            }
            outStride = pw;
            return nullptr; // resolved after all planes are sized (vector may reallocate)
        };

        if (bitDepth > 10) {
            scratch.reserve(static_cast<size_t>(w) * h + 2ull * chromaW * chromaH);
        }
        int ys = 0, us = 0, vs = 0;
        const uint16_t* y16 = plane10(y, sy, w, h, ys);
        const uint16_t* u16 = plane10(u, su, chromaW, chromaH, us);
        const uint16_t* v16 = plane10(v, sv, chromaW, chromaH, vs);
        if (bitDepth > 10) {
            y16 = scratch.data();
            u16 = y16 + static_cast<size_t>(w) * h;
            v16 = u16 + static_cast<size_t>(chromaW) * chromaH;
        }

        switch (layout) {
            case VPX_IMG_FMT_I42016: return libyuv::I010ToARGBMatrix(y16, ys, u16, us, v16, vs, dst, dstStride, k, w, h) == 0;
            case VPX_IMG_FMT_I42216: return libyuv::I210ToARGBMatrix(y16, ys, u16, us, v16, vs, dst, dstStride, k, w, h) == 0;
            case VPX_IMG_FMT_I44416: return libyuv::I410ToARGBMatrix(y16, ys, u16, us, v16, vs, dst, dstStride, k, w, h) == 0;
            default: return false;
        }
    }

    std::shared_ptr<MappedFile> m_file;
    std::unique_ptr<MappedMkvReader> m_reader;
    std::unique_ptr<mkvparser::Segment> m_segment;
    std::vector<FrameEntry> m_frames;
    size_t m_next = 0;

    VideoCodec m_codec = VideoCodec::None;
    bool m_hasAudio = false;
    vpx_codec_ctx_t m_vpx{};
    bool m_vpxOpen = false;
    vpx_image_t* m_vpxImage = nullptr;
    Dav1dContext* m_dav1d = nullptr;
    Dav1dPicture m_av1Pic{};
    bool m_haveImage = false;
};

} // namespace

std::unique_ptr<IAnimationDecoder> CreateWebmAnimator() {
    return std::make_unique<WebmAnimator>();
}

} // namespace QuickView
