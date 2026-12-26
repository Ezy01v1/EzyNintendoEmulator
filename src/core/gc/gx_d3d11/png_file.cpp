#include "gc/gx_d3d11/png_file.hpp"

#include <windows.h>

#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <system_error>

namespace ezy::gc::gx {
namespace {

using Microsoft::WRL::ComPtr;

ComPtr<IWICImagingFactory> make_factory() {
    // Once per thread, and never undone: whoever owns the thread may have done it already.
    thread_local const HRESULT ready = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    static_cast<void>(ready);
    ComPtr<IWICImagingFactory> factory;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    return factory;
}

bool encode(IWICImagingFactory& factory, const std::filesystem::path& path, UINT w, UINT h, std::span<const std::uint32_t> rgba) {
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IWICBitmap> bitmap;
    if (FAILED(factory.CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppRGBA, w * 4, w * h * 4,
                                              reinterpret_cast<BYTE*>(const_cast<std::uint32_t*>(rgba.data())), &bitmap)) ||
        FAILED(factory.CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) ||
        FAILED(factory.CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)) || FAILED(frame->SetSize(w, h)))
        return false;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    return SUCCEEDED(frame->SetPixelFormat(&format)) && SUCCEEDED(frame->WriteSource(bitmap.Get(), nullptr)) &&
           SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
}

}  // namespace

std::optional<PackPicture> read_png(const std::filesystem::path& path) {
    const auto factory = make_factory();
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> converter;
    UINT width = 0, height = 0;
    if (!factory ||
        FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&width, &height)) || width == 0 || height == 0 ||
        width > 16384 || height > 16384 || FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0,
                                     WICBitmapPaletteTypeCustom)))
        return std::nullopt;
    PackPicture picture;
    picture.width = static_cast<int>(width);
    picture.height = static_cast<int>(height);
    picture.bytes.resize(std::size_t{width} * height * 4);
    if (FAILED(converter->CopyPixels(nullptr, width * 4, static_cast<UINT>(picture.bytes.size()), picture.bytes.data())))
        return std::nullopt;
    return picture;
}

bool write_png(const std::filesystem::path& path, int width, int height, std::span<const std::uint32_t> rgba) {
    if (width <= 0 || height <= 0 || rgba.size() != static_cast<std::size_t>(width) * static_cast<std::size_t>(height)) return false;
    const auto factory = make_factory();
    if (!factory) return false;
    auto part = path;
    part += ".part";
    std::error_code ec;
    if (!encode(*factory.Get(), part, static_cast<UINT>(width), static_cast<UINT>(height), rgba)) {
        std::filesystem::remove(part, ec);
        return false;
    }
    std::filesystem::rename(part, path, ec);
    return !ec;
}

}  // namespace ezy::gc::gx
