#pragma once

#include <SDL3/SDL.h>

#include <memory>

#include "gc/gx/backend.hpp"

namespace ezy::frontend {

// Shows a picture another Direct3D 11 device of this process made, without copying it through
// the CPU. Works with SDL's Direct3D 11 renderer only.
class GpuScreen {
public:
    explicit GpuScreen(SDL_Renderer* renderer);
    ~GpuScreen();
    GpuScreen(const GpuScreen&) = delete;
    GpuScreen& operator=(const GpuScreen&) = delete;

    // The picture as a texture of the renderer, owned by this object; nullptr if it cannot be
    // opened. Until the next call, draw it only between lock() and unlock().
    [[nodiscard]] SDL_Texture* texture(const gc::gx::SharedPicture& picture);
    [[nodiscard]] bool lock();
    // After the present: SDL submits its draws there.
    void unlock();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ezy::frontend
