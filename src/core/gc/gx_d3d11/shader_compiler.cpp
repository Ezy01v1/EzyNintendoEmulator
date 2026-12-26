#include "gc/gx_d3d11/shader_compiler.hpp"

#include <utility>

#include "gc/gx/backend.hpp"
#include "gc/gx_d3d11/d3d11_backend.hpp"
#include "gc/gx_d3d11/hlsl_gen.hpp"

namespace ezy::gc::gx::d3d11 {

ShaderCompiler::ShaderCompiler(Microsoft::WRL::ComPtr<ID3D11Device> device, unsigned threads) : device_(std::move(device)) {
    for (unsigned i = 0; i < threads; ++i) {
        threads_.emplace_back([this] { work(); });
        SetThreadPriority(threads_.back().native_handle(), THREAD_PRIORITY_BELOW_NORMAL);
    }
}

ShaderCompiler::~ShaderCompiler() {
    {
        const std::lock_guard lock(mutex_);
        stop_ = true;
    }
    wake_.notify_all();
    for (auto& thread : threads_) thread.join();
}

std::shared_ptr<const ShaderCompiler::Job> ShaderCompiler::compile(std::string hlsl) {
    auto job = std::make_shared<Job>();
    job->hlsl = std::move(hlsl);
    {
        const std::lock_guard lock(mutex_);
        jobs_.push_back(job);
    }
    wake_.notify_one();
    return job;
}

void ShaderCompiler::work() {
    for (;;) {
        std::shared_ptr<Job> job;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] { return stop_ || !jobs_.empty(); });
            if (stop_) return;
            job = std::move(jobs_.front());
            jobs_.pop_front();
        }
        try {
            job->code = compile_pixel_shader(job->hlsl);
            const HRESULT hr = device_->CreatePixelShader(job->code.data(), job->code.size(), nullptr, &job->shader);
            if (FAILED(hr)) throw BackendError(d3d11_error_message("CreatePixelShader (GX TEV)", hr, device_->GetDeviceRemovedReason()));
        } catch (...) {
            job->failure = std::current_exception();
        }
        job->done.store(true, std::memory_order_release);
        job->done.notify_all();
    }
}

}  // namespace ezy::gc::gx::d3d11
