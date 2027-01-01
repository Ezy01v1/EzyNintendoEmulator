#include "gc/gekko/gekko_jit.hpp"

#if EZY_JIT_AVAILABLE && defined(_WIN64)
#include <asmjit/x86.h>
#include "gc/gekko/gekko.hpp"
#endif

namespace ezy::gc {

// The way in and out of a chain of blocks. Between the two, blocks jump to each other
// (jit::LinkTable) with these registers and the 32-byte home area for calls in place.
GekkoJit::Dispatcher GekkoJit::make_dispatcher(std::int32_t targets) {
#if EZY_JIT_AVAILABLE && defined(_WIN64)
    using namespace asmjit;
    using namespace asmjit::x86;
    static_assert(offsetof(Chain, context) == 0);
    // Outlives every code cache.
    static JitRuntime runtime;
    CodeHolder code;
    if (code.init(runtime.environment(), runtime.cpu_features()) != Error::kOk) return {};
    struct Errors final : ErrorHandler {
        bool failed = false;
        void handle_error(Error, const char*, BaseEmitter*) override { failed = true; }
    } errors;
    code.set_error_handler(&errors);
    Assembler a(&code);
    constexpr Gp saved[]{rbx, rbp, rsi, rdi, r12, r13, r14, r15};
    constexpr int kFrame = 32 + 16 * 10 + 8;  // the home area, xmm6-xmm15, and the alignment
    for (const auto& reg : saved) a.push(reg);
    a.sub(rsp, kFrame);
    for (int i = 0; i < 10; ++i) a.movups(xmmword_ptr(rsp, 32 + 16 * i), Vec::make_xmm(static_cast<std::uint32_t>(6 + i)));
    a.mov(r15, rcx);
    a.mov(r14, qword_ptr(r15, offsetof(jit::Context, guest)));
    a.mov(r13, qword_ptr(r15, offsetof(jit::Context, ram)));
    a.mov(r12d, dword_ptr(r14, offsetof(GekkoState, lr)));
    a.mov(eax, dword_ptr(r15, offsetof(Chain, current)));
    a.jmp(qword_ptr(r15, rax, 3, targets));
    // A link to a block that cannot run now: EAX has its address.
    const auto miss = a.offset();
    a.mov(dword_ptr(r14, offsetof(GekkoState, pc)), eax);
    a.mov(eax, Imm(kMissed));
    // EAX holds the exit's tag.
    const auto leave = a.offset();
    a.mov(dword_ptr(r14, offsetof(GekkoState, lr)), r12d);
    for (int i = 0; i < 10; ++i) a.movups(Vec::make_xmm(static_cast<std::uint32_t>(6 + i)), xmmword_ptr(rsp, 32 + 16 * i));
    a.add(rsp, kFrame);
    for (auto it = std::rbegin(saved); it != std::rend(saved); ++it) a.pop(*it);
    a.ret();
    Dispatcher result;
    if (errors.failed || runtime.add(&result.enter, &code) != Error::kOk) return {};
    result.leave = reinterpret_cast<std::uintptr_t>(result.enter) + leave;
    result.miss = reinterpret_cast<std::uintptr_t>(result.enter) + miss;
    return result;
#else
    (void)targets;
    return {};
#endif
}

}  // namespace ezy::gc
