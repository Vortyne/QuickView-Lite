// MP4 playback for QuickView Lite: a silent, looping video shown through the
// same animation pipeline as GIF/WebP/WebM.
//
//   container + codec  Media Foundation source reader (H.264 built in; HEVC/AV1
//                      when the Windows extensions are installed)
//   YUV -> BGRA        libyuv (NV12); RGB32 fallback through MF's converter
//
// Audio tracks are never selected. Frames are decoded on demand; seeking goes
// to the previous keyframe and decodes forward.

#include "AnimationDecoder.h"
#include "MappedFile.h"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <propvarutil.h>
#include <wrl/client.h>
#include <libyuv.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace QuickView {

namespace {

using Microsoft::WRL::ComPtr;

constexpr LONGLONG kHns = 10'000'000; // 100 ns units per second
constexpr LONGLONG kDefaultFrameHns = kHns / 30;

// Decoder calls can arrive on different worker threads; Media Foundation needs
// COM on each of them.
void EnsureComOnThisThread() {
    thread_local struct ComInit {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ~ComInit() { if (SUCCEEDED(hr)) CoUninitialize(); }
    } init;
    (void)init;
}

class Mp4Animator final : public IAnimationDecoder {
public:
    ~Mp4Animator() override {
        m_reader.Reset();
        if (m_mfStarted) MFShutdown();
    }

    bool Initialize(std::shared_ptr<MappedFile> file, PixelFormat /*preferredFormat*/) override {
        if (!file || !file->IsValid() || file->GetPath().empty()) return false;
        m_file = std::move(file);
        EnsureComOnThisThread();
        if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) return false;
        m_mfStarted = true;

        ComPtr<IMFAttributes> attrs;
        if (FAILED(MFCreateAttributes(&attrs, 3))) return false;
        attrs->SetUINT32(MF_LOW_LATENCY, TRUE);                              // no reorder delay before the first frame
        attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);   // allows the RGB32 fallback
        if (FAILED(MFCreateSourceReaderFromURL(m_file->GetPath().c_str(), attrs.Get(), &m_reader))) return false;

        const DWORD video = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
        m_reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        if (FAILED(m_reader->SetStreamSelection(video, TRUE))) return false;

        // A sound track is only reported, never decoded.
        {
            ComPtr<IMFMediaType> audio;
            m_hasAudio = SUCCEEDED(m_reader->GetNativeMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), 0, &audio));
        }

        // Frame rate from the file's own video type.
        ComPtr<IMFMediaType> native;
        if (SUCCEEDED(m_reader->GetNativeMediaType(video, 0, &native))) {
            UINT32 num = 0, den = 0;
            if (SUCCEEDED(MFGetAttributeRatio(native.Get(), MF_MT_FRAME_RATE, &num, &den)) && num > 0 && den > 0) {
                m_frameHns = (std::max)(1LL, static_cast<LONGLONG>(std::llround(static_cast<double>(kHns) * den / num)));
            }
        }

        // NV12 is what the decoders produce, so it costs nothing; RGB32 is the fallback.
        if (!SetOutput(MFVideoFormat_NV12) && !SetOutput(MFVideoFormat_RGB32)) return false;

        PROPVARIANT var;
        PropVariantInit(&var);
        if (SUCCEEDED(m_reader->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION, &var)) &&
            var.vt == VT_UI8) {
            const LONGLONG duration = static_cast<LONGLONG>(var.uhVal.QuadPart);
            m_total = static_cast<uint32_t>((std::max)(1LL, (duration + m_frameHns / 2) / m_frameHns));
        }
        PropVariantClear(&var);
        if (m_total == 0) m_total = 1;
        return true;
    }

    std::shared_ptr<RawImageFrame> GetNextFrame() override {
        EnsureComOnThisThread();
        return ReadFrame(-1);
    }

    std::shared_ptr<RawImageFrame> SeekToFrame(uint32_t targetIndex) override {
        EnsureComOnThisThread();
        if (!m_reader) return nullptr;
        if (m_total > 0 && targetIndex >= m_total) targetIndex = m_total - 1;
        if (targetIndex == m_nextIndex) return ReadFrame(-1);

        PROPVARIANT pos;
        InitPropVariantFromInt64(targetIndex == 0 ? 0 : m_startHns + static_cast<LONGLONG>(targetIndex) * m_frameHns, &pos);
        const HRESULT hr = m_reader->SetCurrentPosition(GUID_NULL, pos);
        PropVariantClear(&pos);
        if (FAILED(hr)) return nullptr;
        m_ended = false;
        // The reader restarts at the keyframe before the target; skip up to it.
        return ReadFrame(static_cast<int64_t>(targetIndex));
    }

    uint32_t GetTotalFrames() const override { return m_total; }

    // Always played through the animation path, even a one-frame clip.
    bool IsAnimated() const override { return m_reader != nullptr; }
    bool HasAudio() const override { return m_hasAudio; }

private:
    bool SetOutput(const GUID& subtype) {
        ComPtr<IMFMediaType> type;
        if (FAILED(MFCreateMediaType(&type))) return false;
        type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        type->SetGUID(MF_MT_SUBTYPE, subtype);
        if (FAILED(m_reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, type.Get()))) {
            return false;
        }
        m_nv12 = (subtype == MFVideoFormat_NV12);
        return ReadOutputType();
    }

    // Frame size, pitch, visible area and colour matrix of the current output.
    bool ReadOutputType() {
        ComPtr<IMFMediaType> type;
        if (FAILED(m_reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &type))) return false;
        UINT32 w = 0, h = 0;
        if (FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h)) || w == 0 || h == 0) return false;
        m_codedW = static_cast<int>(w);
        m_codedH = static_cast<int>(h);
        m_cropX = m_cropY = 0;
        m_visW = m_codedW;
        m_visH = m_codedH;
        MFVideoArea area{};
        if (SUCCEEDED(type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), nullptr))) {
            const int ax = area.OffsetX.value, ay = area.OffsetY.value;
            const int aw = static_cast<int>(area.Area.cx), ah = static_cast<int>(area.Area.cy);
            if (aw > 0 && ah > 0 && ax >= 0 && ay >= 0 && ax + aw <= m_codedW && ay + ah <= m_codedH) {
                m_cropX = ax & ~1;
                m_cropY = ay & ~1;
                m_visW = aw;
                m_visH = ah;
            }
        }
        UINT32 stride = 0;
        m_defaultStride = SUCCEEDED(type->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)) ? static_cast<LONG>(static_cast<INT32>(stride))
                                                                                    : (m_nv12 ? m_codedW : m_codedW * 4);
        const UINT32 matrix = MFGetAttributeUINT32(type.Get(), MF_MT_YUV_MATRIX, MFVideoTransferMatrix_Unknown);
        const UINT32 range = MFGetAttributeUINT32(type.Get(), MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_Unknown);
        const bool bt709 = (matrix == MFVideoTransferMatrix_BT709) ||
                           (matrix == MFVideoTransferMatrix_Unknown && m_codedH >= 720);
        const bool full = (range == MFNominalRange_0_255);
        m_yuv = full ? (bt709 ? &libyuv::kYuvF709Constants : &libyuv::kYuvJPEGConstants)
                     : (bt709 ? &libyuv::kYuvH709Constants : &libyuv::kYuvI601Constants);
        return true;
    }

    // Reads samples until one at or past `minIndex` (-1: the next one).
    std::shared_ptr<RawImageFrame> ReadFrame(int64_t minIndex) {
        if (!m_reader || m_ended) return nullptr;
        for (int guard = 0; guard < 100000; ++guard) {
            DWORD flags = 0;
            LONGLONG time = 0;
            ComPtr<IMFSample> sample;
            if (FAILED(m_reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr, &flags, &time, &sample))) {
                return nullptr;
            }
            if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                if (!ReadOutputType()) return nullptr;
            }
            if (flags & (MF_SOURCE_READERF_ENDOFSTREAM | MF_SOURCE_READERF_ERROR)) {
                // Now the real count is known: the duration was only an estimate.
                if (m_nextIndex > 0) m_total = m_nextIndex;
                m_ended = true;
                return nullptr;
            }
            if (!sample) continue;

            if (!m_haveStart) {
                m_startHns = time;
                m_haveStart = true;
            }
            const int64_t index = (std::max)(0LL, (time - m_startHns + m_frameHns / 2) / m_frameHns);
            if (minIndex >= 0 && index < minIndex) continue;

            LONGLONG durationHns = 0;
            if (FAILED(sample->GetSampleDuration(&durationHns)) || durationHns <= 0) durationHns = m_frameHns;

            auto frame = Convert(sample.Get());
            if (!frame) return nullptr;
            const uint32_t idx = static_cast<uint32_t>(index);
            m_nextIndex = idx + 1;
            if (m_nextIndex > m_total) m_total = m_nextIndex;
            frame->frameMeta.index = idx;
            frame->frameMeta.delayMs = static_cast<uint32_t>((std::max)(1LL, (durationHns + 5'000) / 10'000));
            frame->frameMeta.totalFrames = m_total;
            frame->frameMeta.disposal = FrameDisposalMode::Keep;
            frame->frameMeta.isDelta = false;
            return frame;
        }
        return nullptr;
    }

    std::shared_ptr<RawImageFrame> Convert(IMFSample* sample) {
        ComPtr<IMFMediaBuffer> buffer;
        if (FAILED(sample->ConvertToContiguousBuffer(&buffer))) return nullptr;

        BYTE* base = nullptr;
        LONG pitch = 0;
        ComPtr<IMF2DBuffer> buf2d;
        bool locked2d = false;
        DWORD maxLen = 0, curLen = 0;
        if (SUCCEEDED(buffer.As(&buf2d)) && SUCCEEDED(buf2d->Lock2D(&base, &pitch))) {
            locked2d = true;
        } else if (SUCCEEDED(buffer->Lock(&base, &maxLen, &curLen))) {
            pitch = m_defaultStride;
        } else {
            return nullptr;
        }

        auto frame = std::make_shared<RawImageFrame>();
        const int w = m_visW, h = m_visH, stride = w * 4;
        bool ok = false;
        frame->pixels = static_cast<uint8_t*>(_aligned_malloc(static_cast<size_t>(stride) * h, 64));
        if (frame->pixels) {
            frame->memoryDeleter = MemoryDeleter::FromAlignedFree();
            if (m_nv12 && pitch > 0) {
                const uint8_t* y = base + static_cast<ptrdiff_t>(pitch) * m_cropY + m_cropX;
                const uint8_t* uv = base + static_cast<ptrdiff_t>(pitch) * m_codedH +
                                    static_cast<ptrdiff_t>(pitch) * (m_cropY / 2) + m_cropX;
                ok = libyuv::NV12ToARGBMatrix(y, pitch, uv, pitch, frame->pixels, stride, m_yuv, w, h) == 0;
            } else if (!m_nv12 && pitch != 0) {
                // RGB32: B,G,R,X rows (bottom-up when the pitch is negative); force opaque alpha.
                const uint8_t* src = base + static_cast<ptrdiff_t>(pitch) * m_cropY + m_cropX * 4;
                if (pitch < 0 && !locked2d) src = base + static_cast<ptrdiff_t>(-pitch) * (m_codedH - 1 - m_cropY) + m_cropX * 4;
                for (int row = 0; row < h; ++row) {
                    const auto* s = reinterpret_cast<const uint32_t*>(src + static_cast<ptrdiff_t>(pitch) * row);
                    auto* d = reinterpret_cast<uint32_t*>(frame->pixels + static_cast<ptrdiff_t>(stride) * row);
                    for (int x = 0; x < w; ++x) d[x] = s[x] | 0xFF000000u;
                }
                ok = true;
            }
        }
        if (locked2d) buf2d->Unlock2D(); else buffer->Unlock();
        if (!ok) return nullptr;

        frame->width = w;
        frame->height = h;
        frame->stride = stride;
        frame->format = PixelFormat::BGRA8888;
        frame->quality = DecodeQuality::Full;
        return frame;
    }

    std::shared_ptr<MappedFile> m_file;
    ComPtr<IMFSourceReader> m_reader;
    bool m_mfStarted = false;
    bool m_nv12 = true;
    bool m_ended = false;
    bool m_haveStart = false;
    LONGLONG m_startHns = 0;
    LONGLONG m_frameHns = kDefaultFrameHns;
    bool m_hasAudio = false;
    uint32_t m_total = 0;
    uint32_t m_nextIndex = 0;
    int m_codedW = 0, m_codedH = 0, m_visW = 0, m_visH = 0, m_cropX = 0, m_cropY = 0;
    LONG m_defaultStride = 0;
    const libyuv::YuvConstants* m_yuv = &libyuv::kYuvI601Constants;
};

} // namespace

std::unique_ptr<IAnimationDecoder> CreateMp4Animator() {
    return std::make_unique<Mp4Animator>();
}

} // namespace QuickView
