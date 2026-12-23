#include "gpu_screen.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#endif

namespace ezy::frontend {

#ifdef _WIN32
using Microsoft::WRL::ComPtr;

struct GpuScreen::Impl {
    SDL_Renderer* renderer = nullptr;
    ComPtr<ID3D11Device> device;
    ComPtr<IDXGIKeyedMutex> mutex;
    void* handle = nullptr;  // the last one tried, opened or not
    int width = 0, height = 0;
    SDL_Texture* texture = nullptr;

    void open() {
        ComPtr<ID3D11Texture2D> shared;
        if (!device || FAILED(device->OpenSharedResource(handle, IID_PPV_ARGS(&shared))) || FAILED(shared.As(&mutex))) return;
        const auto props = SDL_CreateProperties();
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, SDL_PIXELFORMAT_ABGR8888);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STATIC);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, width);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, height);
        SDL_SetPointerProperty(props, SDL_PROP_TEXTURE_CREATE_D3D11_TEXTURE_POINTER, shared.Get());
        texture = SDL_CreateTextureWithProperties(renderer, props);
        SDL_DestroyProperties(props);
        if (texture) SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_LINEAR);
    }
};

GpuScreen::GpuScreen(SDL_Renderer* renderer) : impl_(std::make_unique<Impl>()) {
    impl_->renderer = renderer;
    impl_->device = static_cast<ID3D11Device*>(SDL_GetPointerProperty(SDL_GetRendererProperties(renderer),
                                                                      SDL_PROP_RENDERER_D3D11_DEVICE_POINTER, nullptr));
}

GpuScreen::~GpuScreen() {
    if (impl_->texture) SDL_DestroyTexture(impl_->texture);
}

SDL_Texture* GpuScreen::texture(const gc::gx::SharedPicture& picture) {
    if (!picture.handle) return nullptr;
    auto& s = *impl_;
    if (picture.handle != s.handle || picture.width != s.width || picture.height != s.height) {
        if (s.texture) SDL_DestroyTexture(s.texture);
        s.texture = nullptr;
        s.mutex.Reset();
        s.handle = picture.handle;
        s.width = picture.width;
        s.height = picture.height;
        s.open();
    }
    return s.texture;
}

bool GpuScreen::lock() { return impl_->mutex && impl_->mutex->AcquireSync(0, 100) == S_OK; }
void GpuScreen::unlock() { impl_->mutex->ReleaseSync(0); }

#else

struct GpuScreen::Impl {};
GpuScreen::GpuScreen(SDL_Renderer*) {}
GpuScreen::~GpuScreen() = default;
SDL_Texture* GpuScreen::texture(const gc::gx::SharedPicture&) { return nullptr; }
bool GpuScreen::lock() { return false; }
void GpuScreen::unlock() {}

#endif

}  // namespace ezy::frontend
