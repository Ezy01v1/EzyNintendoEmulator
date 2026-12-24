#include "picture.hpp"

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <system_error>

namespace ezy::frontend {

namespace {

using Microsoft::WRL::ComPtr;

ComPtr<IWICImagingFactory> make_factory() {
    // Once per thread, and never undone: SDL may have done it already, in either mode.
    thread_local const HRESULT ready = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    static_cast<void>(ready);
    ComPtr<IWICImagingFactory> factory;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    return factory;
}

bool encode(IWICImagingFactory& factory, const std::filesystem::path& path, int width, int height,
            std::span<const std::uint32_t> argb) {
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IWICBitmap> bitmap;
    const auto w = static_cast<UINT>(width), h = static_cast<UINT>(height);
    if (FAILED(factory.CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppBGR, w * 4, w * h * 4,
                                              reinterpret_cast<BYTE*>(const_cast<std::uint32_t*>(argb.data())), &bitmap)) ||
        FAILED(factory.CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) ||
        FAILED(factory.CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)) || FAILED(frame->SetSize(w, h)))
        return false;
    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    return SUCCEEDED(frame->SetPixelFormat(&format)) && SUCCEEDED(frame->WriteSource(bitmap.Get(), nullptr)) &&
           SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
}

}  // namespace

std::optional<Picture> read_picture(const std::filesystem::path& path, int max_side) {
    const auto factory = make_factory();
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    UINT width = 0, height = 0;
    if (!factory ||
        FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&width, &height)) || width == 0 || height == 0)
        return std::nullopt;

    ComPtr<IWICBitmapSource> source = frame;
    const auto limit = static_cast<UINT>(std::max(max_side, 1));
    if (const UINT longest = std::max(width, height); longest > limit) {
        const auto fit = [&](UINT side) { return std::max<UINT>(1, static_cast<UINT>(std::uint64_t{side} * limit / longest)); };
        width = fit(width);
        height = fit(height);
        ComPtr<IWICBitmapScaler> scaler;
        if (FAILED(factory->CreateBitmapScaler(&scaler)) ||
            FAILED(scaler->Initialize(source.Get(), width, height, WICBitmapInterpolationModeFant)))
            return std::nullopt;
        source = scaler;
    }
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(source.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                     WICBitmapPaletteTypeCustom)))
        return std::nullopt;

    Picture picture{static_cast<int>(width), static_cast<int>(height), std::vector<std::uint32_t>(std::size_t{width} * height)};
    if (FAILED(converter->CopyPixels(nullptr, width * 4, width * height * 4, reinterpret_cast<BYTE*>(picture.argb.data()))))
        return std::nullopt;
    return picture;
}

bool write_png(const std::filesystem::path& path, int width, int height, std::span<const std::uint32_t> argb) {
    if (width <= 0 || height <= 0 || argb.size() != static_cast<std::size_t>(width) * static_cast<std::size_t>(height)) return false;
    const auto factory = make_factory();
    if (!factory) return false;
    std::filesystem::path tmp = path;
    tmp += ".tmp";
    std::error_code ec;
    if (!encode(*factory.Get(), tmp, width, height, argb)) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    std::filesystem::rename(tmp, path, ec);
    return !ec;
}

}  // namespace ezy::frontend
