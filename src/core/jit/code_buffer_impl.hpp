#pragma once

// Private to ezy_jit (code_buffer.cpp and x64_backend.cpp): the only header that names AsmJit.
#include <cstddef>
#include <cstdint>

#include "jit/code_buffer.hpp"

#if EZY_JIT_AVAILABLE
#include <asmjit/core.h>
#endif

namespace ezy::jit {

struct CodeBuffer::Impl {
    explicit Impl(std::size_t bytes) : budget(bytes) {}
    ~Impl();
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    // Blocks hold more code for rare cases than for common ones. The parts that always run are
    // packed from the start of the memory; the others, from its middle.
    std::size_t budget;
    std::size_t hot = 0, cold = 0;  // bytes used
    std::uint8_t* memory = nullptr;  // allocated by the first block

#if EZY_JIT_AVAILABLE
    // Places a finished block whose sections from `first_cold` on are the rare ones. False if
    // it does not fit.
    asmjit::Error add(asmjit::CodeHolder& code, const asmjit::Section& first_cold, void*& entry, bool& fits);
#endif
};

}  // namespace ezy::jit
