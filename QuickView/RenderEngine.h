#pragma once
#include "pch.h"
#include <dxgi1_3.h>
#include <memory>
#include <mutex>
#include <dwrite.h>
#include "ImageTypes.h"  // RawImageFrame
#include "DisplayColorInfo.h"

#pragma comment(lib, "dwrite.lib")

/// <summary>
/// Direct2D resource manager (pure DComp backend).
/// Owns the D3D11/D2D devices plus the WIC and DirectWrite factories, and
/// turns decoded frames into D2D bitmaps. Images are shown as decoded (sRGB);
/// there is no colour management or HDR tone mapping.
/// </summary>
class CRenderEngine {
public:
    CRenderEngine() = default;
    ~CRenderEngine();

    HRESULT Initialize(HWND hwnd);

    void SetDisplayColorState(const QuickView::DisplayColorState& state) {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_displayColorState = state;
    }
    QuickView::DisplayColorState GetDisplayColorState() const {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        return m_displayColorState;
    }

    /// Create a D2D bitmap from a WIC bitmap (converted to BGRA when needed).
    HRESULT CreateBitmapFromWIC(IWICBitmapSource* wicBitmap, ID2D1Bitmap** d2dBitmap);

    /// Upload a decoded frame to the GPU as a D2D bitmap. Frames larger than
    /// the GPU's maximum texture size are downscaled to fit.
    HRESULT UploadRawFrameToGPU(const QuickView::RawImageFrame& frame, ID2D1Bitmap** outBitmap);

    /// Read GPU bitmap/texture pixels back to CPU memory.
    HRESULT ExtractBitmapPixels(ID2D1Bitmap* pBitmap, QuickView::RawImageFrame* outFrame);
    HRESULT ExtractTexturePixels(ID3D11Texture2D* pTexture, QuickView::RawImageFrame* outFrame);

    IWICImagingFactory* GetWICFactory() const { return m_wicFactory.Get(); }
    ID3D11Device* GetD3DDevice() const { return m_d3dDevice.Get(); }
    IDWriteFactory* GetDWriteFactory() const { return m_dwriteFactory.Get(); }
    ID2D1Device* GetD2DDevice() const { return m_d2dDevice.Get(); }

    // Context for resource creation (not drawing to screen)
    ID2D1DeviceContext* GetDeviceContext() const { return m_d2dContext.Get(); }

    std::recursive_mutex& GetGpuContextMutex() const noexcept { return m_gpuContextMutex; }

private:
    HRESULT CreateDeviceResources();

    HWND m_hwnd = nullptr;
    mutable std::mutex m_stateMutex;
    QuickView::DisplayColorState m_displayColorState;

    ComPtr<ID3D11Device> m_d3dDevice;
    ComPtr<ID3D11DeviceContext> m_d3dContext;

    ComPtr<ID2D1Factory1> m_d2dFactory;
    ComPtr<ID2D1Device> m_d2dDevice;
    ComPtr<ID2D1DeviceContext> m_d2dContext; // Resource creation only, not bound to a target

    ComPtr<IDWriteFactory> m_dwriteFactory;
    ComPtr<IWICImagingFactory> m_wicFactory;

    // Serializes GPU context use between the UI thread and worker threads
    mutable std::recursive_mutex m_gpuContextMutex;
};
