#include "benchmark.hpp"
#include "n64/n64.hpp"
#include "n64/rdp_counters.hpp"
#include "n64/cpu/vr4300_jit.hpp"
#include "../common/sampler.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#endif

namespace {

double process_cpu_seconds() {
#if defined(_WIN32)
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return -1;
    const auto ticks = [](FILETIME time) {
        return (std::uint64_t{time.dwHighDateTime} << 32) | time.dwLowDateTime;
    };
    return static_cast<double>(ticks(kernel) + ticks(user)) / 10'000'000.0;
#else
    const auto ticks = std::clock();
    return ticks == static_cast<std::clock_t>(-1) ? -1 : static_cast<double>(ticks) / CLOCKS_PER_SEC;
#endif
}

}

bool benchmark_frames(ezy::n64::N64& n64, int first, int end, const char* profile_path, bool vi_output,
                      const char* frame_times_path, std::optional<HoldSpec> hold) {
    if (first < 0 || first >= end) return false;
#if EZY_N64_RDP_COUNTERS
    if (n64.bus().rdp_threaded()) {
        std::cerr << "RDP counters require --rdp-sync\n";
        return false;
    }
#endif
    ezy::Sampler sampler;
    const auto press = [&](int field) {
        if (hold && field >= hold->from_field) n64.bus().pif().set_buttons(0, hold->buttons, 0, 0);
    };
    for (int frame = 0; frame < first; ++frame) { press(frame); n64.run_frame(); }
    n64.bus().drain_rdp();
    if (profile_path && !sampler.start(false)) {
        std::cerr << "Sampling requires Windows x64 and access to the main thread\n";
        return false;
    }
    const auto cpu_start = process_cpu_seconds();
#if EZY_N64_RDP_COUNTERS
    ezy::n64::rdp_counters::reset();
#endif
    double output_total = 0, output_max = 0;
    std::uint64_t output_pixels = 0;  // keeps the calls from being optimized away
    ezy::n64::Vi::Image picture;      // reused, as ezyemu does
    const auto started = std::chrono::steady_clock::now();
    std::vector<double> field_ms, field_compile_ms;
    const auto compile_ns = [&] { return n64.cpu_jit() ? n64.cpu_jit()->stats().compile_ns : std::uint64_t{0}; };
    for (int frame = first; frame < end; ++frame) {
        press(frame);
        const auto compile_before = compile_ns();
        const auto field_start = std::chrono::steady_clock::now();
        n64.run_frame();
        field_ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - field_start).count());
        field_compile_ms.push_back(static_cast<double>(compile_ns() - compile_before) / 1e6);
        if (!vi_output) continue;
        n64.bus().drain_rdp();
        const auto before = std::chrono::steady_clock::now();
        n64.output(picture);
        output_pixels += picture.argb.size();
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - before).count();
        output_total += seconds;
        output_max = std::max(output_max, seconds);
    }
    n64.bus().drain_rdp();
    const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    const double cpu_end = process_cpu_seconds();
    sampler.stop();
#if EZY_N64_RDP_COUNTERS
    ezy::n64::rdp_counters::write(std::cout);
#endif
    if (cpu_start < 0 || cpu_end < 0) { std::cerr << "Could not read process CPU time\n"; return false; }
    const double cpu = cpu_end - cpu_start;
    std::cout << std::setprecision(9) << "Benchmark: {\"first\":" << first << ",\"end\":" << end
              << ",\"fields\":" << end - first << ",\"wall_seconds\":" << wall
              << ",\"cpu_seconds\":" << cpu << ",\"fields_per_second\":" << (end - first) / wall
              << ",\"rdp_counters\":" << (EZY_N64_RDP_COUNTERS ? "true" : "false")
              << ",\"profiled\":" << (profile_path ? "true" : "false") << "}\n";
    if (vi_output) {
        std::cout << "VI output: {\"calls\":" << end - first << ",\"pixels\":" << output_pixels
                  << ",\"total_ms\":" << output_total * 1000 << ",\"mean_ms\":" << output_total * 1000 / (end - first)
                  << ",\"max_ms\":" << output_max * 1000 << "}\n";
    }
    const FrameSummary frames = summarize_frames(field_ms, 16.7);
    const FrameSummary compile = summarize_frames(field_compile_ms, 0);
    std::cout << "Frames: {\"max_ms\":" << frames.max_ms << ",\"p99_ms\":" << frames.p99_ms
              << ",\"mean_ms\":" << frames.mean_ms << ",\"over_16_7\":" << frames.over_budget
              << ",\"compile_max_ms\":" << compile.max_ms << ",\"compile_total_ms\":"
              << compile.mean_ms * static_cast<double>(field_compile_ms.size()) << "}\n";
    if (frame_times_path) {
        std::ofstream csv(frame_times_path);
        csv << "field,ms,compile_ms\n";
        for (std::size_t i = 0; i < field_ms.size(); ++i)
            csv << first + static_cast<int>(i) << ',' << field_ms[i] << ',' << field_compile_ms[i] << '\n';
        csv.close();
        if (!csv) { std::cerr << "Could not write " << frame_times_path << '\n'; return false; }
    }
    return !profile_path || sampler.write(profile_path, "RSP native code");
}
