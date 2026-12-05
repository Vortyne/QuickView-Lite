#include "pch.h"
#include <mutex>
#include <vector>
#include <algorithm>
#include "RenderEngine.h"
#include "ImageTypes.h"
#include "ImageLoaderSimd.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d2d1.lib")

// Helper to standardize D2D1 bitmap properties creation
static inline D2D1_BITMAP_PROPERTIES1 GetDefaultBitmapProps(
    DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM,
    D2D1_ALPHA_MODE alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED) {
  return D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                                 D2D1::PixelFormat(format, alphaMode), 96.0f,
                                 96.0f);
}

CRenderEngine::~CRenderEngine() = default;

HRESULT CRenderEngine::Initialize(HWND hwnd) {
  m_hwnd = hwnd;

  HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&m_wicFactory));
  if (FAILED(hr))
    return hr;

  hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                           (IUnknown **)(&m_dwriteFactory));
  if (FAILED(hr))
    return hr;

  return CreateDeviceResources();
}

HRESULT CRenderEngine::CreateDeviceResources() {
  HRESULT hr = S_OK;

  // D3D11 device creation flags
  // Note: BGRA_SUPPORT is required for D2D/DComp
  UINT creationFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#ifdef _DEBUG
  creationFlags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

  // Feature levels
  D3D_FEATURE_LEVEL featureLevels[] = {
      D3D_FEATURE_LEVEL_11_1,
      D3D_FEATURE_LEVEL_11_0,
      D3D_FEATURE_LEVEL_10_1,
      D3D_FEATURE_LEVEL_10_0,
  };

  D3D_FEATURE_LEVEL featureLevel;

  // Create D3D11 device
  hr = D3D11CreateDevice(nullptr,                  // Default adapter
                         D3D_DRIVER_TYPE_HARDWARE, // Hardware acceleration
                         nullptr,                  // Software rasterizer
                         creationFlags, featureLevels, ARRAYSIZE(featureLevels),
                         D3D11_SDK_VERSION, &m_d3dDevice, &featureLevel,
                         &m_d3dContext);
  if (FAILED(hr))
    return hr;

  // Enable D3D11 Multithread Protection (fixes crashes when Compute Shader runs on background thread)
  ComPtr<ID3D11Multithread> d3dMultithread;
  if (SUCCEEDED(m_d3dContext.As(&d3dMultithread))) {
    d3dMultithread->SetMultithreadProtected(TRUE);
  }

  // Get DXGI device
  ComPtr<IDXGIDevice1> dxgiDevice;
  hr = m_d3dDevice.As(&dxgiDevice);
  if (FAILED(hr))
    return hr;

  // Create D2D factory (Multi-Threaded to cooperate with D3D11 multithreading)
  D2D1_FACTORY_OPTIONS options = {};
#ifdef _DEBUG
  options.debugLevel = D2D1_DEBUG_LEVEL_INFORMATION;
#endif

  hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, options,
                         m_d2dFactory.GetAddressOf());
  if (FAILED(hr))
    return hr;

  // Create D2D device
  hr = m_d2dFactory->CreateDevice(dxgiDevice.Get(), &m_d2dDevice);
  if (FAILED(hr))
    return hr;

  // Create D2D device context (Unbound, for resource creation)
  hr = m_d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE,
                                        &m_d2dContext);
  if (FAILED(hr))
    return hr;


  return S_OK;
}

HRESULT CRenderEngine::CreateBitmapFromWIC(IWICBitmapSource *wicBitmap,
                                           ID2D1Bitmap **d2dBitmap) {
  if (!wicBitmap || !d2dBitmap)
    return E_INVALIDARG;

  HRESULT hr = S_OK;

  // Check source format first
  WICPixelFormatGUID srcFormat;
  hr = wicBitmap->GetPixelFormat(&srcFormat);
  if (FAILED(hr))
    return hr;

  IWICBitmapSource *srcToUse = wicBitmap;
  ComPtr<IWICFormatConverter> converter;

  // Preserve float HDR surfaces instead of collapsing them to 8-bit WIC BGRA.
  if (srcFormat == GUID_WICPixelFormat128bppRGBAFloat) {
    D2D1_BITMAP_PROPERTIES1 floatProps = GetDefaultBitmapProps(
        DXGI_FORMAT_R32G32B32A32_FLOAT, D2D1_ALPHA_MODE_STRAIGHT);
    return m_d2dContext->CreateBitmapFromWicBitmap(
        wicBitmap, &floatProps, reinterpret_cast<ID2D1Bitmap1 **>(d2dBitmap));
  }

  // Only convert if source is NOT already PBGRA or BGRA
  bool needConvert = !(srcFormat == GUID_WICPixelFormat32bppPBGRA ||
                       srcFormat == GUID_WICPixelFormat32bppBGRA);

  if (needConvert) {
    hr = m_wicFactory->CreateFormatConverter(&converter);
    if (FAILED(hr))
      return hr;

    hr = converter->Initialize(
        wicBitmap,
        GUID_WICPixelFormat32bppBGRA, // Use straight BGRA, not PBGRA
        WICBitmapDitherTypeNone, nullptr, 0.0f, WICBitmapPaletteTypeCustom);
    if (FAILED(hr))
      return hr;
    srcToUse = converter.Get();
  }

  // Use PREMULTIPLIED mode for proper transparency support
  D2D1_BITMAP_PROPERTIES1 props = GetDefaultBitmapProps();

  // Create D2D bitmap from WIC using Resource Context
  hr = m_d2dContext->CreateBitmapFromWicBitmap(
      srcToUse, &props, reinterpret_cast<ID2D1Bitmap1 **>(d2dBitmap));

  return hr;
}

HRESULT
CRenderEngine::UploadRawFrameToGPU(const QuickView::RawImageFrame &frame,
                                   ID2D1Bitmap **outBitmap) {
  if (!m_d2dContext)
    return E_POINTER;
  if (!outBitmap)
    return E_INVALIDARG;
  *outBitmap = nullptr;
  if (!frame.IsValid() || !frame.pixels)
    return E_INVALIDARG;

  // Frames larger than the GPU's max texture size are downscaled to fit.
  UINT32 maxBitmapDim = m_d2dContext->GetMaximumBitmapSize();
  if (maxBitmapDim == 0)
    maxBitmapDim = 8192;
  if (static_cast<UINT32>(frame.width) > maxBitmapDim ||
      static_cast<UINT32>(frame.height) > maxBitmapDim) {
    const double scale = (std::min)(
        static_cast<double>(maxBitmapDim) / static_cast<double>(frame.width),
        static_cast<double>(maxBitmapDim) / static_cast<double>(frame.height));
    const int dstW = (std::max)(1, static_cast<int>(std::floor(frame.width * scale)));
    const int dstH = (std::max)(1, static_cast<int>(std::floor(frame.height * scale)));
    const size_t bpp =
        (frame.format == QuickView::PixelFormat::R32G32B32A32_FLOAT) ? 16 :
        ((frame.format == QuickView::PixelFormat::R16G16B16A16_UNORM ||
          frame.format == QuickView::PixelFormat::R16G16B16A16_FLOAT) ? 8 : 4);
    const int dstStride = dstW * static_cast<int>(bpp);
    std::vector<uint8_t> scaledStorage(static_cast<size_t>(dstStride) * dstH);
    if (bpp == 4) {
      ImageLoaderSimd::ResizeBilinear(frame.pixels, frame.width, frame.height,
                                      frame.stride, scaledStorage.data(), dstW,
                                      dstH, dstStride);
    } else {
      for (int y = 0; y < dstH; ++y) {
        const int sy = (std::min)(frame.height - 1,
                                  static_cast<int>((static_cast<int64_t>(y) * frame.height) / dstH));
        const uint8_t* srcRow = frame.pixels + static_cast<size_t>(sy) * frame.stride;
        uint8_t* dstRow = scaledStorage.data() + static_cast<size_t>(y) * dstStride;
        for (int x = 0; x < dstW; ++x) {
          const int sx = (std::min)(frame.width - 1,
                                    static_cast<int>((static_cast<int64_t>(x) * frame.width) / dstW));
          memcpy(dstRow + static_cast<size_t>(x) * bpp,
                 srcRow + static_cast<size_t>(sx) * bpp, bpp);
        }
      }
    }

    QuickView::RawImageFrame scaledFrame;
    scaledFrame.pixels = scaledStorage.data();
    scaledFrame.width = dstW;
    scaledFrame.height = dstH;
    scaledFrame.stride = dstStride;
    scaledFrame.format = frame.format;
    scaledFrame.exifOrientation = frame.exifOrientation;
    return UploadRawFrameToGPU(scaledFrame, outBitmap);
  }

  DXGI_FORMAT dxgiFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
  D2D1_ALPHA_MODE alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
  switch (frame.format) {
  case QuickView::PixelFormat::BGRA8888:
    dxgiFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
    break;
  case QuickView::PixelFormat::BGRX8888:
    dxgiFormat = DXGI_FORMAT_B8G8R8X8_UNORM;
    alphaMode = D2D1_ALPHA_MODE_IGNORE;
    break;
  case QuickView::PixelFormat::RGBA8888:
    dxgiFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    break;
  case QuickView::PixelFormat::R32G32B32A32_FLOAT:
    dxgiFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;
    break;
  case QuickView::PixelFormat::R16G16B16A16_UNORM:
    dxgiFormat = DXGI_FORMAT_R16G16B16A16_UNORM;
    break;
  case QuickView::PixelFormat::R16G16B16A16_FLOAT:
    dxgiFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
    break;
  default:
    return E_NOTIMPL;
  }

  const D2D1_BITMAP_PROPERTIES1 props = GetDefaultBitmapProps(dxgiFormat, alphaMode);
  ComPtr<ID2D1Bitmap1> bitmap;
  HRESULT hr = m_d2dContext->CreateBitmap(
      D2D1::SizeU(static_cast<UINT32>(frame.width), static_cast<UINT32>(frame.height)),
      frame.pixels, static_cast<UINT32>(frame.stride), &props, &bitmap);
  if (FAILED(hr))
    return hr;
  *outBitmap = bitmap.Detach();
  return S_OK;
}

HRESULT CRenderEngine::ExtractTexturePixels(ID3D11Texture2D* pTexture, QuickView::RawImageFrame* outFrame) {
    if (!pTexture || !outFrame) return E_INVALIDARG;
    if (!m_d3dDevice || !m_d3dContext) return E_FAIL;

    std::lock_guard<std::recursive_mutex> lock(m_gpuContextMutex);

    D3D11_TEXTURE2D_DESC desc;
    pTexture->GetDesc(&desc);

    QuickView::PixelFormat outFormat = QuickView::PixelFormat::BGRA8888;
    int bytesPerPixel = 4;
    switch (desc.Format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            outFormat = QuickView::PixelFormat::RGBA8888;
            bytesPerPixel = 4;
            break;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            outFormat = QuickView::PixelFormat::BGRA8888;
            bytesPerPixel = 4;
            break;
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
            outFormat = QuickView::PixelFormat::BGRX8888;
            bytesPerPixel = 4;
            break;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            outFormat = QuickView::PixelFormat::R16G16B16A16_FLOAT;
            bytesPerPixel = 8;
            break;
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
            outFormat = QuickView::PixelFormat::R32G32B32A32_FLOAT;
            bytesPerPixel = 16;
            break;
        default:
            return E_NOTIMPL;
    }

    D3D11_TEXTURE2D_DESC stagingDesc = desc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stagingDesc.MiscFlags = 0;

    ComPtr<ID3D11Texture2D> stagingTex;
    HRESULT hr = m_d3dDevice->CreateTexture2D(&stagingDesc, nullptr, &stagingTex);
    if (FAILED(hr) || !stagingTex) return hr;

    m_d3dContext->CopyResource(stagingTex.Get(), pTexture);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = m_d3dContext->Map(stagingTex.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) return hr;

    outFrame->width = static_cast<int>(desc.Width);
    outFrame->height = static_cast<int>(desc.Height);
    outFrame->stride = static_cast<int>(desc.Width) * bytesPerPixel;
    outFrame->format = outFormat;
    outFrame->pixels = new uint8_t[static_cast<size_t>(outFrame->stride) * outFrame->height];
    outFrame->memoryDeleter = QuickView::MemoryDeleter::FromDeleteArray();

    const uint8_t* pSrc = static_cast<const uint8_t*>(mapped.pData);
    uint8_t* pDst = outFrame->pixels;
    for (UINT row = 0; row < desc.Height; ++row) {
        memcpy(pDst + static_cast<size_t>(row) * outFrame->stride, pSrc + static_cast<size_t>(row) * mapped.RowPitch, outFrame->stride);
    }

    m_d3dContext->Unmap(stagingTex.Get(), 0);
    return S_OK;
}

HRESULT CRenderEngine::ExtractBitmapPixels(ID2D1Bitmap* pBitmap, QuickView::RawImageFrame* outFrame) {
    if (!pBitmap || !outFrame) return E_INVALIDARG;
    if (!m_d3dDevice || !m_d3dContext || !m_d2dContext) return E_FAIL;

    std::lock_guard<std::recursive_mutex> lock(m_gpuContextMutex);

    ComPtr<ID2D1Bitmap1> bitmap1;
    if (SUCCEEDED(pBitmap->QueryInterface(IID_PPV_ARGS(&bitmap1))) && bitmap1) {
        ComPtr<IDXGISurface> dxgiSurface;
        if (SUCCEEDED(bitmap1->GetSurface(&dxgiSurface)) && dxgiSurface) {
            ComPtr<ID3D11Texture2D> srcTexture;
            if (SUCCEEDED(dxgiSurface.As(&srcTexture)) && srcTexture) {
                return ExtractTexturePixels(srcTexture.Get(), outFrame);
            }
        }
    }

    // Fallback for D2D bitmaps without an exposed DXGISurface (copy into CPU-readable D2D staging bitmap)
    const D2D1_SIZE_U sz = pBitmap->GetPixelSize();
    const D2D1_PIXEL_FORMAT pxFmt = pBitmap->GetPixelFormat();
    if (sz.width == 0 || sz.height == 0) return E_INVALIDARG;

    QuickView::PixelFormat outFormat = QuickView::PixelFormat::BGRA8888;
    int bytesPerPixel = 4;
    if (pxFmt.format == DXGI_FORMAT_R8G8B8A8_UNORM || pxFmt.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
        outFormat = QuickView::PixelFormat::RGBA8888;
    } else if (pxFmt.format == DXGI_FORMAT_B8G8R8X8_UNORM || pxFmt.format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB) {
        outFormat = QuickView::PixelFormat::BGRX8888;
    } else if (pxFmt.format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        outFormat = QuickView::PixelFormat::R16G16B16A16_FLOAT;
        bytesPerPixel = 8;
    } else if (pxFmt.format == DXGI_FORMAT_R32G32B32A32_FLOAT) {
        outFormat = QuickView::PixelFormat::R32G32B32A32_FLOAT;
        bytesPerPixel = 16;
    } else if (pxFmt.format != DXGI_FORMAT_B8G8R8A8_UNORM && pxFmt.format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
        return E_NOTIMPL;
    }

    D2D1_BITMAP_PROPERTIES1 cpuProps = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, pxFmt);
    ComPtr<ID2D1Bitmap1> cpuBitmap;
    HRESULT hr = m_d2dContext->CreateBitmap(sz, nullptr, 0, &cpuProps, &cpuBitmap);
    if (FAILED(hr) || !cpuBitmap) return hr;

    const D2D1_POINT_2U dstPt = D2D1::Point2U(0, 0);
    const D2D1_RECT_U srcRect = D2D1::RectU(0, 0, sz.width, sz.height);
    hr = cpuBitmap->CopyFromBitmap(&dstPt, pBitmap, &srcRect);
    if (FAILED(hr)) return hr;

    D2D1_MAPPED_RECT mapped{};
    hr = cpuBitmap->Map(D2D1_MAP_OPTIONS_READ, &mapped);
    if (FAILED(hr)) return hr;

    outFrame->width = static_cast<int>(sz.width);
    outFrame->height = static_cast<int>(sz.height);
    outFrame->stride = static_cast<int>(sz.width) * bytesPerPixel;
    outFrame->format = outFormat;
    outFrame->pixels = new uint8_t[static_cast<size_t>(outFrame->stride) * outFrame->height];
    outFrame->memoryDeleter = QuickView::MemoryDeleter::FromDeleteArray();

    for (UINT32 row = 0; row < sz.height; ++row) {
        memcpy(outFrame->pixels + static_cast<size_t>(row) * outFrame->stride,
               mapped.bits + static_cast<size_t>(row) * mapped.pitch,
               outFrame->stride);
    }
    cpuBitmap->Unmap();
    return S_OK;
}
