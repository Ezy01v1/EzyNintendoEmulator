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

#include <algorithm>
#include <iterator>
#include <vector>

namespace ezy::frontend {

#ifdef _WIN32
using Microsoft::WRL::ComPtr;

struct GpuScreen::Impl {
    SDL_Renderer* renderer = nullptr;
    ComPtr<ID3D11Device> device;
    struct Picture {
        void* handle = nullptr;
        int width = 0, height = 0;
        ComPtr<IDXGIKeyedMutex> mutex;
        SDL_Texture* texture = nullptr;  // null if it could not be opened
    };
    // The game alternates between a few; the first one is the current one.
    std::vector<Picture> pictures;

    void open(Picture& p) const {
        ComPtr<ID3D11Texture2D> shared;
        if (!device || FAILED(device->OpenSharedResource(p.handle, IID_PPV_ARGS(&shared))) || FAILED(shared.As(&p.mutex)))
            return;
        const auto props = SDL_CreateProperties();
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, SDL_PIXELFORMAT_ABGR8888);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STATIC);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, p.width);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, p.height);
        SDL_SetPointerProperty(props, SDL_PROP_TEXTURE_CREATE_D3D11_TEXTURE_POINTER, shared.Get());
        p.texture = SDL_CreateTextureWithProperties(renderer, props);
        SDL_DestroyProperties(props);
        if (p.texture) SDL_SetTextureScaleMode(p.texture, SDL_SCALEMODE_LINEAR);
    }
};

GpuScreen::GpuScreen(SDL_Renderer* renderer) : impl_(std::make_unique<Impl>()) {
    impl_->renderer = renderer;
    impl_->device = static_cast<ID3D11Device*>(SDL_GetPointerProperty(SDL_GetRendererProperties(renderer),
                                                                      SDL_PROP_RENDERER_D3D11_DEVICE_POINTER, nullptr));
}

GpuScreen::~GpuScreen() {
    for (const auto& p : impl_->pictures)
        if (p.texture) SDL_DestroyTexture(p.texture);
}

SDL_Texture* GpuScreen::texture(const gc::gx::SharedPicture& picture) {
    if (!picture.handle) return nullptr;
    auto& all = impl_->pictures;
    auto it = std::ranges::find_if(all, [&](const auto& p) {
        return p.handle == picture.handle && p.width == picture.width && p.height == picture.height;
    });
    if (it == all.end()) {
        if (all.size() == 8) {
            if (all.back().texture) SDL_DestroyTexture(all.back().texture);
            all.pop_back();
        }
        all.push_back({picture.handle, picture.width, picture.height, nullptr, nullptr});
        it = std::prev(all.end());
        impl_->open(*it);
    }
    std::rotate(all.begin(), it, std::next(it));
    return all.front().texture;
}

bool GpuScreen::lock() {
    const auto& mutex = impl_->pictures.front().mutex;
    return mutex && mutex->AcquireSync(0, 100) == S_OK;
}
void GpuScreen::unlock() { impl_->pictures.front().mutex->ReleaseSync(0); }

#else

struct GpuScreen::Impl {};
GpuScreen::GpuScreen(SDL_Renderer*) {}
GpuScreen::~GpuScreen() = default;
SDL_Texture* GpuScreen::texture(const gc::gx::SharedPicture&) { return nullptr; }
bool GpuScreen::lock() { return false; }
void GpuScreen::unlock() {}

#endif

}  // namespace ezy::frontend
