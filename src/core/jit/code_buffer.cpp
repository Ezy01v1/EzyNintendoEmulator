#include "jit/code_buffer.hpp"

#include <algorithm>
#include <cstring>

#include "jit/code_buffer_impl.hpp"

namespace ezy::jit {

namespace {
constexpr std::size_t kUnit = 64 * 1024;  // what the system allocates at least
std::size_t rounded(std::size_t bytes) { return std::max(kUnit, (bytes + kUnit - 1) & ~(kUnit - 1)); }
}  // namespace

CodeBuffer::CodeBuffer(std::size_t budget_bytes) : impl_(std::make_unique<Impl>(budget_bytes)) {}

CodeBuffer::~CodeBuffer() = default;

CodeBuffer::Impl::~Impl() {
#if EZY_JIT_AVAILABLE
    if (memory) (void)asmjit::VirtMem::release(memory, 2 * rounded(budget / 2));
#endif
}

#if EZY_JIT_AVAILABLE
asmjit::Error CodeBuffer::Impl::add(asmjit::CodeHolder& code, const asmjit::Section& first_cold, void*& entry, bool& fits) {
    using namespace asmjit;
    fits = true;
    if (const auto error = code.flatten(); error != Error::kOk) return error;
    const auto hot_bytes = static_cast<std::size_t>(first_cold.offset());
    const auto cold_bytes = static_cast<std::size_t>(code.code_size()) - hot_bytes;
    constexpr std::size_t kAlign = 16;
    const auto up = [](std::size_t n) { return (n + kAlign - 1) & ~(kAlign - 1); };
    if (std::max(hot + up(hot_bytes), cold + up(cold_bytes + kAlign)) > budget / 2) {
        fits = false;
        return Error::kOk;
    }
    const auto half = rounded(budget / 2);
    if (!memory) {
        void* p = nullptr;
        const auto flags = VirtMem::MemoryFlags::kAccessRWX;
        if (const auto error = VirtMem::alloc(&p, 2 * half, flags); error != Error::kOk) return error;
        memory = static_cast<std::uint8_t*>(p);
    }
    auto* const base = memory + hot;
    // Sections keep their distance to each other within each part, which is a multiple of any
    // alignment they ask for.
    const auto shift = static_cast<std::uint64_t>(half + cold - hot) - (hot_bytes & ~(kAlign - 1));
    bool is_cold = false;
    for (auto* section : code.sections_by_order()) {
        is_cold |= section == &first_cold;
        if (is_cold) section->set_offset(section->offset() + shift);
    }
    if (const auto error = code.resolve_cross_section_fixups(); error != Error::kOk) return error;
    if (code.has_unresolved_fixups()) return Error::kUnresolvedFixups;
    if (const auto error = code.relocate_to_base(reinterpret_cast<std::uintptr_t>(base)); error != Error::kOk) return error;
    for (const auto* section : code.sections_by_order()) std::memcpy(base + section->offset(), section->data(), section->buffer_size());
    VirtMem::flush_instruction_cache(base, hot_bytes);
    VirtMem::flush_instruction_cache(memory + half + cold, cold_bytes);
    hot += up(hot_bytes);
    cold += up(cold_bytes + (hot_bytes & (kAlign - 1)));
    entry = base;
    return Error::kOk;
}
#endif

bool CodeBuffer::available() const { return EZY_JIT_AVAILABLE == 1; }

std::size_t CodeBuffer::used() const { return impl_->hot + impl_->cold; }

std::size_t CodeBuffer::budget() const { return impl_->budget; }

std::size_t CodeBuffer::used_by_common_paths() const { return impl_->hot; }

void CodeBuffer::reset() { impl_->hot = impl_->cold = 0; }

}  // namespace ezy::jit
