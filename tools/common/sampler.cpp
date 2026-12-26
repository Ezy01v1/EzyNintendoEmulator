#include "sampler.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <map>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
#define EZY_SAMPLER 1
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <DbgHelp.h>
#include <TlHelp32.h>
#include <mmsystem.h>
#else
#define EZY_SAMPLER 0
#endif

namespace ezy {

#if EZY_SAMPLER

namespace {

void csv_string(std::ostream& out, const std::string& value) {
    out << '"';
    for (const char ch : value) {
        if (ch == '"') out << '"';
        out << ch;
    }
    out << '"';
}

}  // namespace

struct Sampler::Impl {
    struct Thread {
        HANDLE handle = nullptr;
        std::map<std::pair<DWORD64, bool>, std::uint64_t> samples;  // address, outside any module
    };
    std::vector<Thread> threads;
    std::thread worker;
    std::atomic<bool> finished{false};
    std::uint64_t errors = 0;
    bool timer_period = false, all = false;

    bool add(DWORD id) {
        const HANDLE handle = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, id);
        if (handle != nullptr) threads.push_back({handle, {}});
        return handle != nullptr;
    }

    void sample(Thread& thread) {
        CONTEXT context{};
        context.ContextFlags = CONTEXT_CONTROL;
        if (SuspendThread(thread.handle) == static_cast<DWORD>(-1)) {
            ++errors;
            return;
        }
        // No allocations, locks or symbol resolution while the target is suspended.
        const bool captured = GetThreadContext(thread.handle, &context) != FALSE;
        const auto resumed = ResumeThread(thread.handle);
        if (!captured || resumed == static_cast<DWORD>(-1)) {
            ++errors;
            return;
        }
        MEMORY_BASIC_INFORMATION region{};
        const bool queried = VirtualQuery(reinterpret_cast<const void*>(context.Rip), &region, sizeof(region)) != 0;
        const bool executable = (region.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                                   PAGE_EXECUTE_WRITECOPY)) != 0;
        ++thread.samples[{context.Rip, queried && region.Type == MEM_PRIVATE && executable}];
    }
};

Sampler::Sampler() : impl_(std::make_unique<Impl>()) {}

Sampler::~Sampler() {
    stop();
    for (const auto& thread : impl_->threads) CloseHandle(thread.handle);
}

bool Sampler::start(bool all_threads) {
    Impl& impl = *impl_;
    if (!impl.add(GetCurrentThreadId())) return false;
    impl.all = all_threads;
    if (all_threads) {
        const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE) return false;
        THREADENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry)) {
            if (entry.th32OwnerProcessID == GetCurrentProcessId() && entry.th32ThreadID != GetCurrentThreadId()) {
                impl.add(entry.th32ThreadID);
            }
        }
        CloseHandle(snapshot);
    }
    impl.timer_period = timeBeginPeriod(1) == TIMERR_NOERROR;
    impl.worker = std::thread([&impl] {
        while (!impl.finished.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (impl.finished.load(std::memory_order_relaxed)) break;
            for (auto& thread : impl.threads) impl.sample(thread);
        }
    });
    return true;
}

void Sampler::stop() {
    impl_->finished.store(true, std::memory_order_relaxed);
    if (impl_->worker.joinable()) impl_->worker.join();
    if (std::exchange(impl_->timer_period, false)) timeEndPeriod(1);
}

bool Sampler::write(const std::string& path, const std::function<std::string(std::uintptr_t)>& native) {
    stop();
    const auto process = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_LOAD_LINES | SYMOPT_DEFERRED_LOADS);
    if (!SymInitialize(process, nullptr, TRUE)) return false;
    std::ofstream output(path);
    output << (impl_->all ? "Thread," : "") << "Function,File,Samples,Percent\n";
    std::uint64_t all_samples = 0;
    for (std::size_t index = 0; index < impl_->threads.size(); ++index) {
        std::map<std::pair<std::string, std::string>, std::uint64_t> functions;
        std::uint64_t total = 0;
        for (const auto& [location, count] : impl_->threads[index].samples) {
            const auto [address, outside] = location;
            std::string name = outside ? native(address) : "unresolved", file;
            alignas(SYMBOL_INFO) std::byte storage[sizeof(SYMBOL_INFO) + MAX_SYM_NAME]{};
            auto* symbol = reinterpret_cast<SYMBOL_INFO*>(storage);
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = MAX_SYM_NAME;
            DWORD64 offset = 0;
            if (!outside && SymFromAddr(process, address, &offset, symbol)) name = symbol->Name;
            IMAGEHLP_LINE64 line{};
            line.SizeOfStruct = sizeof(line);
            DWORD displacement = 0;
            if (!outside && SymGetLineFromAddr64(process, address, &displacement, &line)) file = line.FileName;
            functions[{name, file}] += count;
            total += count;
        }
        for (const auto& [function, count] : functions) {
            if (impl_->all) output << index << ',';
            csv_string(output, function.first);
            output << ',';
            csv_string(output, function.second);
            output << ',' << count << ',' << 100.0 * static_cast<double>(count) / static_cast<double>(total) << '\n';
        }
        all_samples += total;
    }
    SymCleanup(process);
    output.close();
    std::cout << "Profile: samples=" << all_samples << " capture_errors=" << impl_->errors << " path=" << path << '\n';
    // A thread may end while the others are measured.
    return output.good() && all_samples > 0 && (impl_->all || impl_->errors == 0);
}

#else

struct Sampler::Impl {};
Sampler::Sampler() = default;
Sampler::~Sampler() = default;
bool Sampler::start(bool) { return false; }
void Sampler::stop() {}
bool Sampler::write(const std::string&, const std::function<std::string(std::uintptr_t)>&) { return false; }

#endif

}  // namespace ezy
