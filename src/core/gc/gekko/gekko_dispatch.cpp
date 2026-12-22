#include "gc/gekko/gekko_jit.hpp"

#if EZY_JIT_AVAILABLE && defined(_WIN64)
#include <asmjit/x86.h>
#include "gc/gekko/gekko_ops.hpp"
#endif

namespace ezy::gc {

GekkoJit::Dispatcher GekkoJit::make_dispatcher() {
#if EZY_JIT_AVAILABLE && defined(_WIN64)
    using namespace asmjit;
    using namespace asmjit::x86;
    static_assert(offsetof(ChainState, context) == 0 && sizeof(Dispatch) == 32);
    static_assert(kFastRamSize == (1u << 24));
    // The trampoline has no per-instance addresses and outlives every code
    // cache. Never retain a block pointer here across a return to C++.
    static const auto shared = []() -> Dispatcher {
        static JitRuntime runtime;
        CodeHolder code;
        if (code.init(runtime.environment(), runtime.cpu_features()) != Error::kOk) return {};
        struct Errors final : ErrorHandler {
            bool failed = false;
            void handle_error(Error, const char*, BaseEmitter*) override { failed = true; }
        } errors;
        code.set_error_handler(&errors);
        Assembler a(&code);
        const auto run = a.new_label(), done = a.new_label(), dynamic = a.new_label();
        const auto check = a.new_label(), verify = a.new_label(), linked = a.new_label();
        const auto compare_bytes = a.new_label();
        const auto state = [](int offset) { return dword_ptr(r15, offset); };
        const auto pc = dword_ptr(r14, offsetof(GekkoState, pc));
        const auto npc = dword_ptr(r14, offsetof(GekkoState, npc));
        // Win64 ABI. Save once per chain. The 32-byte home area is reused
        // by all helpers and every block returns here by jump, never by call.
        constexpr Gp saved[]{rbx, rbp, rsi, rdi, r12, r13, r14, r15};
        for (auto reg : saved) a.push(reg);
        a.sub(rsp, 40);
        a.mov(r15, rcx);
        a.mov(r14, qword_ptr(r15, offsetof(jit::Context, guest)));
        a.mov(r13, qword_ptr(r15, offsetof(jit::Context, ram)));
        a.mov(r12d, dword_ptr(r14, offsetof(GekkoState, lr)));
        a.mov(r8, qword_ptr(r15, offsetof(ChainState, current)));
        a.jmp(run);

        // EAX remains intact on every slow exit. Only commit a transition
        // once the *actual* next block and its live instructions are verified.
        // Static exit: the source PC guard also excludes alternate BAT aliases.
        // R8 points into the fixed slot array, never directly into freed code.
        const auto direct_offset = a.offset();
        a.cmp(ecx, state(offsetof(ChainState, entry)));
        a.jne(done);
        a.mov(edi, ecx);
        a.mov(ecx, eax);
        a.and_(ecx, 127);
        a.mov(r9d, state(offsetof(ChainState, total)));
        a.add(r9d, ecx);
        a.cmp(r9d, state(offsetof(ChainState, stop)));
        a.jae(done);
        a.lea(ebx, ptr(rdi, rcx, 2, -4));
        a.mov(esi, edx);
        a.xor_(esi, Imm(0x80000000u));
        a.mov(ebp, 1);
        a.jmp(verify);

        const auto offset = a.offset();
        a.mov(ecx, eax);
        a.and_(ecx, 127);
        a.jz(done);
        a.mov(r9d, state(offsetof(ChainState, total)));
        a.add(r9d, ecx);
        a.cmp(r9d, state(offsetof(ChainState, stop)));
        a.jae(done);
        a.mov(edi, state(offsetof(ChainState, entry)));
        a.mov(edx, eax);
        a.and_(edx, -128);
        a.cmp(edx, Imm(0x80000000u));
        a.je(dynamic);
        a.sar(edx, 5);
        a.add(edx, edi);
        a.jmp(check);
        a.bind(dynamic);
        a.mov(edx, pc);
        a.bind(check);
        a.cmp(edx, edi);
        a.je(done); // self loops already have a checked fast path
        a.lea(ebx, ptr(rdi, rcx, 2, -4));
        a.lea(esi, ptr(rbx, -8));
        a.cmp(esi, edx);
        a.je(done); // let C++ recognize polling loops
        a.mov(esi, edx);
        a.xor_(esi, Imm(0x80000000u));
        a.test(esi, Imm(0xFF000003u));
        a.jnz(done);
        a.mov(r8d, esi);
        a.and_(r8d, 0x3FFFC);
        a.shl(r8d, 3);
        a.add(r8, qword_ptr(r15, offsetof(ChainState, slots)));
        a.xor_(ebp, ebp);
        a.bind(verify);
        a.mov(r10d, esi);
        a.or_(r10d, state(offsetof(ChainState, mode)));
        a.cmp(r10d, dword_ptr(r8, offsetof(Dispatch, tag)));
        a.jne(done);
        a.mov(r10d, dword_ptr(r8, offsetof(Dispatch, requirements)));
        a.test(state(offsetof(ChainState, blocked)), r10d);
        a.jnz(done);
        a.shr(r10d, 24);
        a.add(r10d, r9d);
        a.cmp(r10d, state(offsetof(ChainState, limit)));
        a.ja(done);
        a.mov(r11, qword_ptr(r15, offsetof(ChainState, generations)));
        a.test(r11, r11);
        a.jz(compare_bytes);
        a.mov(edi, esi);
        a.shr(edi, Mem1Writes::shift);
        a.mov(rdi, qword_ptr(r11, rdi, 3));
        a.cmp(rdi, qword_ptr(r8, offsetof(Dispatch, generation)));
        a.jne(done);
#ifdef NDEBUG
        a.jmp(linked);
#endif
        // Standalone machines allow arbitrary edits to RAM. Debug builds
        // also cross-check tracked entries against the original instructions.
        a.bind(compare_bytes);
        a.sub(r10d, r9d);
        a.lea(rdi, ptr(r13, rsi));
        a.mov(r11, qword_ptr(r8, offsetof(Dispatch, code)));
        const auto more = a.new_label();
        a.bind(more);
        a.mov(esi, dword_ptr(rdi, r10, 2, -4));
        a.cmp(esi, dword_ptr(r11, r10, 2, -4));
        a.jne(done);
        a.dec(r10d);
        a.jnz(more);

        a.bind(linked);
        a.add(qword_ptr(r15, offsetof(ChainState, direct_links)), rbp);
        a.mov(qword_ptr(r15, offsetof(ChainState, current)), r8);
        a.mov(state(offsetof(ChainState, total)), r9d);
        a.mov(state(offsetof(ChainState, last)), ebx);
        a.mov(state(offsetof(ChainState, entry)), edx);
        a.mov(pc, edx);
        a.mov(npc, edx);
        a.inc(qword_ptr(r15, offsetof(ChainState, links)));
        a.cmp(ecx, 3);
        a.adc(qword_ptr(r15, offsetof(ChainState, short_blocks)), 0);

        a.bind(run);
        a.jmp(qword_ptr(r8, offsetof(Dispatch, fn)));

        a.bind(done);
        a.mov(dword_ptr(r14, offsetof(GekkoState, lr)), r12d);
        a.add(rsp, 40);
        for (auto it = std::rbegin(saved); it != std::rend(saved); ++it) a.pop(*it);
        a.ret();
        Dispatcher result;
        if (errors.failed || runtime.add(&result.enter, &code) != Error::kOk) return {};
        result.continuation = reinterpret_cast<std::uintptr_t>(result.enter) + offset;
        result.direct = reinterpret_cast<std::uintptr_t>(result.enter) + direct_offset;
        return result;
    }();
    return shared;
#else
    return {};
#endif
}

}  // namespace ezy::gc
