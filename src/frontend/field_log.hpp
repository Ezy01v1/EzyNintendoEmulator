#pragma once

#include <SDL3/SDL.h>

#include <array>
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

#include "gc/gamecube.hpp"
#include "gc/gekko/gekko_jit.hpp"

namespace ezy::frontend {

// --gc-field-log: where the time of each presented GameCube field went, one CSV row per field,
// written when the run ends. The columns of the core are inclusive and some overlap (a shader is
// compiled on the drawing thread, inside the field's emulation).
class FieldLog {
public:
    enum Step { Emulate, Image, Upload, Interface, Present, Count };

    FieldLog(std::string path, gc::GameCube& machine) : path_(std::move(path)), machine_(machine) {
        machine_.backend().profile.enabled = true;
        before_ = totals();
        last_ = SDL_GetPerformanceCounter();
    }
    // Ends a step: the time since the previous call belongs to it.
    void mark(Step step) {
        const auto now = SDL_GetPerformanceCounter();
        steps_[step] += now - last_;
        last_ = now;
    }
    void end_field() {
        const auto now = totals();
        Row row;
        for (std::size_t i = 0; i < steps_.size(); ++i) row.ms[i] = 1000.0 * static_cast<double>(steps_[i]) / frequency_;
        for (std::size_t i = 0; i < now.size(); ++i) row.core[i] = now[i] - before_[i];
        rows_.push_back(row);
        before_ = now;
        steps_ = {};
    }
    bool save() const {
        std::ofstream out(path_);
        out << "field,emulate,image,upload,interface,present,shaders,shader_ms,blocks,jit_ms,textures,texture_ms,"
               "copy_reads,copy_ms,drain_ms,cp_ms,draw_ms,vertices\n";
        for (std::size_t n = 0; n < rows_.size(); ++n) {
            const auto& [ms, core] = rows_[n];
            const auto time = [&](std::size_t i) { return static_cast<double>(core[i]) / 1e6; };
            out << n + 1;
            for (const double step : ms) out << ',' << step;
            out << ',' << core[0] << ',' << time(1) << ',' << core[2] << ',' << time(3) << ',' << core[4] << ',' << time(5)
                << ',' << core[6] << ',' << time(7) << ',' << time(8) << ',' << time(9) << ',' << time(10) << ',' << core[11] << '\n';
        }
        return static_cast<bool>(out.flush());
    }

private:
    using Totals = std::array<std::uint64_t, 12>;
    struct Row {
        std::array<double, Count> ms;
        Totals core;
    };
    // The drawing thread is idle between fields, so its counters can be read.
    Totals totals() {
        const auto& p = machine_.backend().profile;
        const auto* jit = machine_.cpu_jit();
        vertices_ += machine_.gx().last_field().vertices;
        return {p.shader.calls, p.shader.ns, jit ? jit->compiled() : 0, jit ? jit->compile_ns() : 0, p.new_texture.calls,
                p.new_texture.ns, p.copy_map.calls, p.copy_map.ns + p.efb_map.ns + p.xfb_map.ns, p.drain.ns, p.run_cp.ns,
                p.draw.ns, vertices_};
    }

    std::string path_;
    gc::GameCube& machine_;
    const double frequency_ = static_cast<double>(SDL_GetPerformanceFrequency());
    std::uint64_t last_ = 0, vertices_ = 0;
    std::array<std::uint64_t, Count> steps_{};
    Totals before_{};
    std::vector<Row> rows_;
};

}  // namespace ezy::frontend
