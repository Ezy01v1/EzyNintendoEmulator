#pragma once

#include <d3d11_1.h>
#include <wrl/client.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ezy::gc::gx::d3d11 {

// Compiles pixel shaders on threads of its own, below the priority of the ones that run the game.
// Creating the shader is also done there (the device, unlike its context, may be used by any
// thread), since that is where the driver translates it.
class ShaderCompiler {
public:
    struct Job {
        std::string hlsl;
        // Set before `done`, and then never changed. Without a shader, `failure` says why.
        Microsoft::WRL::ComPtr<ID3D11PixelShader> shader;
        std::vector<std::uint8_t> code;
        std::exception_ptr failure;
        std::atomic<bool> done{false};
    };

    ShaderCompiler(Microsoft::WRL::ComPtr<ID3D11Device> device, unsigned threads);
    ShaderCompiler(const ShaderCompiler&) = delete;
    ShaderCompiler& operator=(const ShaderCompiler&) = delete;
    // Waits for the shaders being compiled, and forgets the ones not started.
    ~ShaderCompiler();

    [[nodiscard]] std::shared_ptr<const Job> compile(std::string hlsl);

private:
    void work();

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::shared_ptr<Job>> jobs_;
    bool stop_ = false;
    std::vector<std::thread> threads_;
};

}  // namespace ezy::gc::gx::d3d11
