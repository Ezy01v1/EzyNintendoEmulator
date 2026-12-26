#include "n64/vi.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <functional>
#include <utility>

#include "n64/row_pool.hpp"
#include "n64/vi_filter.hpp"

#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#define EZY_VI_SSE2 1
#else
#define EZY_VI_SSE2 0
#endif

namespace ezy::n64 {

namespace {

constexpr double kCpuHz = 93'750'000.0;
enum Reg : std::uint32_t { kCtrl, kOrigin, kWidth, kVIntr, kVCurrent, kBurst, kVSync, kHSync, kHSyncLeap, kHVideo,
                           kVVideo, kVBurst, kXScale, kYScale };

constexpr std::uint32_t expand5(std::uint32_t v) { return (v << 3) | (v >> 2); }

}  // namespace

void Vi::start(Scheduler& scheduler) {
    regs_[kVIntr] = 0x3FF;
    fraction_ = 0;
    const double cycles = cycles_per_line();
    const auto step = static_cast<std::uint64_t>(cycles);
    fraction_ = cycles - static_cast<double>(step);
    scheduler.schedule_in(EventType::ViLine, step);
}

double Vi::cycles_per_line() const {
    const std::uint32_t v_sync = regs_[kVSync] & 0x3FF;
    const double half_lines = v_sync != 0 ? v_sync + 1.0 : (region_ == Region::Pal ? 625.0 : 525.0);
    const double rate = region_ == Region::Pal ? 50.0 : 60.0 / 1.001;
    return kCpuHz / (rate * half_lines / 2.0);
}

std::uint32_t Vi::read(std::uint32_t offset) const {
    const std::uint32_t reg = (offset & 0x3F) / 4;
    if (reg == kVCurrent) return v_current_;
    return reg < regs_.size() ? regs_[reg] : 0;
}

void Vi::write(std::uint32_t offset, std::uint32_t value) {
    const std::uint32_t reg = (offset & 0x3F) / 4;
    if (reg >= regs_.size() || reg == kVCurrent) return;
    regs_[reg] = value;
}

void Vi::write(std::uint32_t offset, std::uint32_t value, Mi& mi) {
    if ((offset & 0x3F) / 4 == kVCurrent) {
        mi.clear(MiInterrupt::Vi);
        return;
    }
    write(offset, value);
}

void Vi::on_line(Mi& mi, Scheduler& scheduler, std::uint64_t when) {
    const std::uint32_t v_sync = (regs_[kVSync] & 0x3FF) != 0 ? regs_[kVSync] & 0x3FF : (region_ == Region::Pal ? 625 : 525);
    const bool interlaced = (regs_[kCtrl] & (1U << 6)) != 0;
    std::uint32_t line = (v_current_ & ~1U) + 2;
    if (line >= v_sync) {
        line = 0;
        field_ = interlaced ? !field_ : false;
        vblank_ = true;
    }
    v_current_ = line | (field_ ? 1U : 0U);
    if ((v_current_ & 0x3FE) == (regs_[kVIntr] & 0x3FE)) mi.raise(MiInterrupt::Vi);

    const double cycles = cycles_per_line() + fraction_;
    const auto step = static_cast<std::uint64_t>(cycles);
    fraction_ = cycles - static_cast<double>(step);
    scheduler.schedule(EventType::ViLine, when + step);
}

bool Vi::take_vblank() {
    const bool v = vblank_;
    vblank_ = false;
    return v;
}

Vi::Image Vi::image(std::span<const std::uint8_t> rdram) const {
    Image img;
    const std::uint32_t type = regs_[kCtrl] & 3;
    if (type < 2) return img;
    const std::uint32_t h_start = (regs_[kHVideo] >> 16) & 0x3FF, h_end = regs_[kHVideo] & 0x3FF;
    const std::uint32_t v_start = (regs_[kVVideo] >> 16) & 0x3FF, v_end = regs_[kVVideo] & 0x3FF;
    if (h_end <= h_start || v_end <= v_start) return img;
    const std::uint32_t x_scale = regs_[kXScale] & 0xFFF, y_scale = regs_[kYScale] & 0xFFF;
    // Width: the active screen pixels (H_VIDEO) times X_SCALE (2.10 fixed point). Height:
    // the nominal 240 (NTSC) or 288 (PAL) lines of a field times Y_SCALE. V_VIDEO usually
    // shows a few lines less (474 of a 480-line framebuffer in PeterLemon's 640x480 mode),
    // but the framebuffer, which is what we show and compare, is the full height.
    const std::uint32_t nominal_lines = region_ == Region::Pal ? 288 : 240;
    img.width = static_cast<int>(((h_end - h_start) * x_scale) >> 10);
    img.height = static_cast<int>((nominal_lines * y_scale) >> 10);
    if (img.width <= 0 || img.height <= 0) return Image{};
    img.argb.assign(static_cast<std::size_t>(img.width) * static_cast<std::size_t>(img.height), 0xFF000000);

    const std::uint32_t origin = regs_[kOrigin] & 0xFFFFFF;
    const std::uint32_t stride = regs_[kWidth] & 0xFFF;
    const std::uint32_t bpp = type == 2 ? 2 : 4;
    for (int y = 0; y < img.height; ++y) {
        for (int x = 0; x < img.width; ++x) {
            const std::size_t addr = origin + (static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x)) * bpp;
            if (addr + bpp > rdram.size()) continue;
            std::uint32_t argb;
            if (bpp == 2) {
                const std::uint32_t p = (rdram[addr] << 8) | rdram[addr + 1];
                argb = 0xFF000000 | (expand5((p >> 11) & 31) << 16) | (expand5((p >> 6) & 31) << 8) | expand5((p >> 1) & 31);
            } else {
                argb = 0xFF000000 | (static_cast<std::uint32_t>(rdram[addr]) << 16) | (rdram[addr + 1] << 8) | rdram[addr + 2];
            }
            img.argb[static_cast<std::size_t>(y) * static_cast<std::size_t>(img.width) + static_cast<std::size_t>(x)] = argb;
        }
    }
    return img;
}

namespace {

constexpr std::uint32_t kBlack = 0xFF000000;
constexpr int kScreenWidth = 640;
constexpr std::uint32_t kNoiseSeed = 0x2545F491;  // any non-zero value: the noise restarts each output

std::uint32_t to_argb(vi::Color c) {
    return kBlack | (std::uint32_t{c.r} << 16) | (std::uint32_t{c.g} << 8) | c.b;
}

std::uint32_t next_noise(std::uint32_t& state) {  // xorshift32
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

// The framebuffer rows the resampler reads, filtered (antialias / dither filter) and, with
// divot, divoted, for the columns [first, first + size). Two slots: the current row and the
// next. Each framebuffer row is decoded once (pixels and coverage, with the two extra
// columns on each side the filters look at) into one of three row buffers, which the rows
// above and below share, instead of fetching every neighbour of every pixel again.
class RowCache {
public:
    RowCache(const vi::Framebuffer& fb, int first, int size, bool dither_filter, bool divot)
        : fb_(fb), first_(first), size_(size), dither_filter_(dither_filter), divot_(divot),
          margin_(divot ? 1 : 0), neighbours_(fb.use_coverage || dither_filter) {
        for (auto& slot : slots_) slot.colors.resize(static_cast<std::size_t>(size));
        if (divot) filtered_.resize(static_cast<std::size_t>(size + 2 * margin_));
        for (auto& row : decoded_) row.colors.resize(static_cast<std::size_t>(size + 2 * margin_ + 2 * kPad));
    }

    // Row `row`, keeping the slot that holds row `keep` if there is one.
    const vi::Color* get(int row, int keep) {
        for (auto& slot : slots_)
            if (slot.valid && slot.row == row) return slot.colors.data();
        Slot& slot = slots_[0].valid && slots_[0].row == keep ? slots_[1] : slots_[0];
        fill(slot, row);
        return slot.colors.data();
    }

private:
    static constexpr int kPad = 2;  // columns the filters read on each side

    struct Slot {
        std::vector<vi::Color> colors;
        int row = 0;
        bool valid = false;
    };

    // Framebuffer row `row`, columns [first - margin - kPad, ...), decoded into a buffer that
    // does not hold one of the rows centre - 1..centre + 1 if it isn't there yet.
    const vi::Color* decoded(int row, int centre) {
        for (auto& d : decoded_)
            if (d.valid && d.row == row) return d.colors.data();
        Slot* victim = &decoded_[0];
        for (auto& d : decoded_) {
            if (!d.valid || d.row < centre - 1 || d.row > centre + 1) {
                victim = &d;
                break;
            }
        }
        decode(*victim, row);
        return victim->colors.data();
    }

    // As vi::fetch for each column: black with coverage 7 outside RDRAM.
    void decode(Slot& d, int row) {
        d.row = row;
        d.valid = true;
        const std::int64_t bytes = fb_.rgba32 ? 4 : 2;
        const std::int64_t index = static_cast<std::int64_t>(row) * fb_.width + (first_ - margin_ - kPad);
        const std::int64_t start = static_cast<std::int64_t>(fb_.origin) + index * bytes;
        const auto count = static_cast<std::int64_t>(d.colors.size());
        const auto limit = static_cast<std::int64_t>(fb_.rdram.size());
        vi::Color* out = d.colors.data();
        const bool inside = start >= 0 && start + count * bytes <= limit;
        std::int64_t i = 0;
#if EZY_VI_SSE2
        if (inside && !fb_.rgba32) i = decode16(out, fb_.rdram.data() + start, start >> 1, count);
#endif
        for (; i < count; ++i) {
            const std::int64_t address = start + i * bytes;
            if (!inside && (address < 0 || address + bytes > limit)) {
                out[i] = vi::Color{};
                continue;
            }
            const std::uint8_t* p = fb_.rdram.data() + address;
            vi::Color& c = out[i];
            if (fb_.rgba32) {
                c.r = p[0], c.g = p[1], c.b = p[2];
                c.coverage = fb_.use_coverage ? static_cast<std::uint8_t>((p[3] >> 5) & 7) : 7;
            } else {
                const unsigned pixel = (static_cast<unsigned>(p[0]) << 8) | p[1];
                c.r = static_cast<std::uint8_t>(((pixel >> 11) & 31) << 3);
                c.g = static_cast<std::uint8_t>(((pixel >> 6) & 31) << 3);
                c.b = static_cast<std::uint8_t>(((pixel >> 1) & 31) << 3);
                c.coverage = 7;
                if (fb_.use_coverage) {
                    const unsigned hidden = fb_.hidden ? fb_.hidden->read(static_cast<std::size_t>(address >> 1)) : 0;
                    c.coverage = static_cast<std::uint8_t>(((pixel & 1) << 2) | (hidden & 3));
                }
            }
        }
    }

    // fetch_filtered for `count` columns: the dither filter on every pixel (four at a time
    // with SSE2), then antialias over the pixels with partial coverage, as the hardware
    // picks one or the other per pixel.
    void filter_row(vi::Color* dst, const vi::Color* above, const vi::Color* mid, const vi::Color* below,
                    int count) const {
        if (!neighbours_) {  // without antialias or dither filter a pixel is its own filtered value
            std::copy(mid, mid + count, dst);
            return;
        }
        int i = 0;
        if (dither_filter_) {
#if EZY_VI_SSE2
            static_assert(sizeof(vi::Color) == 4);
            const __m128i top5 = _mm_set1_epi8(static_cast<char>(0xF8));
            const __m128i ones = _mm_set1_epi8(-1);
            const __m128i rgb = _mm_set1_epi32(0x00FFFFFF);  // coverage is the fourth byte
            const auto load = [](const vi::Color* p) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p)); };
            for (; i + 4 <= count; i += 4) {
                const __m128i centre = load(mid + i);
                const __m128i c5 = _mm_and_si128(centre, top5);
                __m128i delta = _mm_setzero_si128();
                const auto add = [&](__m128i neighbour) {
                    const __m128i n5 = _mm_and_si128(neighbour, top5);
                    const __m128i ge = _mm_cmpeq_epi8(_mm_max_epu8(n5, c5), n5);        // n >= c
                    const __m128i gt = _mm_andnot_si128(_mm_cmpeq_epi8(n5, c5), ge);    // n > c: -1
                    const __m128i lt = _mm_xor_si128(ge, ones);                         // n < c: -1
                    delta = _mm_add_epi8(_mm_sub_epi8(delta, gt), lt);
                };
                add(load(above + i - 1)), add(load(above + i)), add(load(above + i + 1));
                add(load(mid + i - 1)), add(load(mid + i + 1));
                add(load(below + i - 1)), add(load(below + i)), add(load(below + i + 1));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), _mm_add_epi8(centre, _mm_and_si128(delta, rgb)));
            }
#endif
            for (; i < count; ++i) dst[i] = vi::detail::dither_pixel(above + i, mid + i, below + i);
        } else {
            std::copy(mid, mid + count, dst);
        }
        if (!fb_.use_coverage) return;
        for (i = 0; i < count; ++i)
            if (mid[i].coverage < 7) dst[i] = vi::detail::antialias_pixel(above + i, mid + i, below + i);
    }

#if EZY_VI_SSE2
    // decode's 16-bit case eight pixels at a time, for a row inside RDRAM: `pixels` is its
    // first pixel, `halfword` that pixel's hidden-bits index. Returns the pixels decoded.
    std::int64_t decode16(vi::Color* out, const std::uint8_t* pixels, std::int64_t halfword, std::int64_t count) const {
        const std::uint8_t* hidden = nullptr;
        if (fb_.use_coverage && fb_.hidden) {
            if (halfword < 0 || halfword + count > static_cast<std::int64_t>(fb_.hidden->size())) return 0;
            hidden = fb_.hidden->data() + halfword;
        }
        const __m128i top5 = _mm_set1_epi16(0xF8);
        const __m128i one = _mm_set1_epi16(1), three = _mm_set1_epi16(3), zero = _mm_setzero_si128();
        std::int64_t i = 0;
        for (; i + 8 <= count; i += 8) {
            __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(pixels + 2 * i));
            v = _mm_or_si128(_mm_slli_epi16(v, 8), _mm_srli_epi16(v, 8));  // big-endian halfwords
            const __m128i r = _mm_and_si128(_mm_srli_epi16(v, 8), top5);   // bits 11-15
            const __m128i g = _mm_and_si128(_mm_srli_epi16(v, 3), top5);   // bits 6-10
            const __m128i b = _mm_and_si128(_mm_slli_epi16(v, 2), top5);   // bits 1-5
            __m128i coverage = _mm_set1_epi16(7);
            if (fb_.use_coverage) {
                coverage = _mm_slli_epi16(_mm_and_si128(v, one), 2);
                if (hidden) {
                    const __m128i low = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(hidden + i));
                    coverage = _mm_or_si128(coverage, _mm_and_si128(_mm_unpacklo_epi8(low, zero), three));
                }
            }
            const __m128i rg = _mm_or_si128(r, _mm_slli_epi16(g, 8));
            const __m128i bc = _mm_or_si128(b, _mm_slli_epi16(coverage, 8));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), _mm_unpacklo_epi16(rg, bc));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i + 4), _mm_unpackhi_epi16(rg, bc));
        }
        return i;
    }
#endif

    void fill(Slot& slot, int row) {
        slot.row = row;
        slot.valid = true;
        const vi::Color* mid = decoded(row, row) + kPad;
        const vi::Color* above = neighbours_ ? decoded(row - 1, row) + kPad : nullptr;
        const vi::Color* below = neighbours_ ? decoded(row + 1, row) + kPad : nullptr;
        if (!divot_) {
            filter_row(slot.colors.data(), above, mid, below, size_);
            return;
        }
        // Divot looks at the filtered neighbours on the left and right: one more column each side.
        filter_row(filtered_.data(), above, mid, below, size_ + 2);
        for (std::size_t i = 0; i < static_cast<std::size_t>(size_); ++i) {
            const vi::Color& left = filtered_[i];
            const vi::Color& centre = filtered_[i + 1];
            const vi::Color& right = filtered_[i + 2];
            slot.colors[i] = (left.coverage & centre.coverage & right.coverage) == 7
                                 ? centre
                                 : vi::divot(centre, left, right);
        }
    }

    const vi::Framebuffer& fb_;
    int first_, size_;
    bool dither_filter_, divot_;
    int margin_;       // 1 with divot: the filtered columns start one before first_
    bool neighbours_;  // antialias or dither filter may read the rows above and below
    std::array<Slot, 2> slots_;
    std::array<Slot, 3> decoded_;
    std::vector<vi::Color> filtered_;
};

#if EZY_VI_SSE2
// emit_row four screen pixels at a time; returns how many pixels it wrote (a multiple of 4).
// The same arithmetic in 16-bit lanes: lerp as vi::lerp, gamma as 2 * isqrt with sqrtps (exact
// below 2^24, so equal to kGammaTable), the noise drawn in the same order as the scalar loop.
template <bool kGamma, bool kGammaDither>
int emit_simd(std::uint32_t* out, const vi::Color* source, const std::uint32_t* columns, int count,
              std::uint32_t& noise) {
    const __m128i zero = _mm_setzero_si128();
    const __m128i round = _mm_set1_epi16(16);
    const __m128i low8 = _mm_set1_epi16(0xFF);
    const __m128i alpha = _mm_set1_epi32(static_cast<int>(kBlack));
    // Per pixel, 16-bit lanes [r, g, b, coverage] -> [b, g, r, coverage], the ARGB byte order.
    const auto to_bgr = [](__m128i v) {
        return _mm_shufflehi_epi16(_mm_shufflelo_epi16(v, _MM_SHUFFLE(3, 0, 1, 2)), _MM_SHUFFLE(3, 0, 1, 2));
    };
    const auto mix = [&](__m128i a, __m128i b, __m128i fraction) {
        const __m128i step = _mm_mullo_epi16(_mm_sub_epi16(b, a), fraction);
        return _mm_and_si128(_mm_add_epi16(_mm_srai_epi16(_mm_add_epi16(step, round), 5), a), low8);
    };
    int x = 0;
    for (; x + 4 <= count; x += 4) {
        alignas(16) std::uint32_t a[4], b[4];
        std::int16_t f[4];
        for (int k = 0; k < 4; ++k) {
            const std::uint32_t column = columns[x + k];
            a[k] = std::bit_cast<std::uint32_t>(source[column >> 5]);
            b[k] = std::bit_cast<std::uint32_t>(source[(column >> 5) + 1]);
            f[k] = static_cast<std::int16_t>(column & 31);
        }
        const __m128i va = _mm_load_si128(reinterpret_cast<const __m128i*>(a));
        const __m128i vb = _mm_load_si128(reinterpret_cast<const __m128i*>(b));
        __m128i lo = to_bgr(mix(_mm_unpacklo_epi8(va, zero), _mm_unpacklo_epi8(vb, zero),
                                _mm_setr_epi16(f[0], f[0], f[0], f[0], f[1], f[1], f[1], f[1])));
        __m128i hi = to_bgr(mix(_mm_unpackhi_epi8(va, zero), _mm_unpackhi_epi8(vb, zero),
                                _mm_setr_epi16(f[2], f[2], f[2], f[2], f[3], f[3], f[3], f[3])));
        if constexpr (kGamma || kGammaDither) {
            alignas(16) std::int16_t d[16];  // per pixel [b, g, r, 0]
            for (int k = 0; k < 4; ++k) {
                const std::uint32_t n = next_noise(noise);
                std::int16_t* lane = d + 4 * k;
                if constexpr (kGamma) {
                    lane[0] = static_cast<std::int16_t>(kGammaDither ? ((n >> 9) & 0x38u) | (n & 7u) : 0u);
                    lane[1] = static_cast<std::int16_t>(kGammaDither ? (n >> 6) & 0x3Fu : 0u);
                    lane[2] = static_cast<std::int16_t>(kGammaDither ? n & 0x3Fu : 0u);
                } else {
                    lane[0] = static_cast<std::int16_t>((n >> 2) & 1u);
                    lane[1] = static_cast<std::int16_t>((n >> 1) & 1u);
                    lane[2] = static_cast<std::int16_t>(n & 1u);
                }
                lane[3] = 0;
            }
            const __m128i dlo = _mm_load_si128(reinterpret_cast<const __m128i*>(d));
            const __m128i dhi = _mm_load_si128(reinterpret_cast<const __m128i*>(d + 8));
            if constexpr (kGamma) {
                const auto root2 = [&](__m128i v, __m128i dither) {  // 2 * isqrt((v << 6) | dither)
                    const __m128i index = _mm_or_si128(_mm_slli_epi16(v, 6), dither);
                    const __m128i r0 = _mm_cvttps_epi32(_mm_sqrt_ps(_mm_cvtepi32_ps(_mm_unpacklo_epi16(index, zero))));
                    const __m128i r1 = _mm_cvttps_epi32(_mm_sqrt_ps(_mm_cvtepi32_ps(_mm_unpackhi_epi16(index, zero))));
                    const __m128i r = _mm_packs_epi32(r0, r1);
                    return _mm_add_epi16(r, r);
                };
                lo = root2(lo, dlo);
                hi = root2(hi, dhi);
            } else {  // one noise bit per channel, except to 255
                const __m128i full = _mm_set1_epi16(255);
                lo = _mm_add_epi16(lo, _mm_andnot_si128(_mm_cmpeq_epi16(lo, full), dlo));
                hi = _mm_add_epi16(hi, _mm_andnot_si128(_mm_cmpeq_epi16(hi, full), dhi));
            }
        }
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + x), _mm_or_si128(_mm_packus_epi16(lo, hi), alpha));
    }
    return x;
}
#endif

// One screen line: each column's colour (interpolated with the next column by its fraction),
// then gamma. Local copies keep the uint8_t source reads from aliasing the stores.
template <bool kGamma, bool kGammaDither>
void emit_row(std::uint32_t* out, const vi::Color* source, const std::uint32_t* columns, int count,
              std::uint32_t& noise_state) {
    std::uint32_t noise = noise_state;
    int x = 0;
#if EZY_VI_SSE2
    x = emit_simd<kGamma, kGammaDither>(out, source, columns, count, noise);
#endif
    for (; x < count; ++x) {
        const std::uint32_t column = columns[x];
        const std::uint32_t i = column >> 5, xfrac = column & 31;
        vi::Color c = source[i];
        if (xfrac != 0) c = vi::lerp(c, source[i + 1], xfrac);
        if constexpr (kGamma) {  // vi::gamma on plain integers, straight into ARGB
            const std::uint32_t n = next_noise(noise);
            const std::uint32_t dr = kGammaDither ? n & 0x3Fu : 0u;
            const std::uint32_t dg = kGammaDither ? (n >> 6) & 0x3Fu : 0u;
            const std::uint32_t db = kGammaDither ? ((n >> 9) & 0x38u) | (n & 7u) : 0u;
            const std::uint8_t* table = vi::kGammaTable.data();
            out[x] = kBlack | (std::uint32_t{table[(std::uint32_t{c.r} << 6) | dr]} << 16) |
                     (std::uint32_t{table[(std::uint32_t{c.g} << 6) | dg]} << 8) | table[(std::uint32_t{c.b} << 6) | db];
        } else {
            if constexpr (kGammaDither) c = vi::gamma(c, false, true, next_noise(noise));
            out[x] = to_argb(c);
        }
    }
    noise_state = noise;
}
using EmitRow = void (*)(std::uint32_t*, const vi::Color*, const std::uint32_t*, int, std::uint32_t&);

}  // namespace

Vi::Window Vi::window() const {
    const bool pal = region_ == Region::Pal;
    const int field_lines = pal ? 288 : 240;
    const int h_start = static_cast<int>((regs_[kHVideo] >> 16) & 0x3FF), h_end = static_cast<int>(regs_[kHVideo] & 0x3FF);
    const int v_start = static_cast<int>((regs_[kVVideo] >> 16) & 0x3FF), v_end = static_cast<int>(regs_[kVVideo] & 0x3FF);
    int hres = h_end - h_start;
    int vres = v_end > v_start ? (v_end - v_start) >> 1 : 0;
    int column = h_start - (pal ? 128 : 108);
    int line = (v_start - (pal ? 44 : 34)) >> 1;  // floor, also for a window above the first line
    const std::uint32_t x_add = regs_[kXScale] & 0xFFF, y_add = regs_[kYScale] & 0xFFF;
    std::uint32_t x_start = (regs_[kXScale] >> 16) & 0xFFF, y_start = (regs_[kYScale] >> 16) & 0xFFF;
    if (column < 0) {
        x_start += x_add * static_cast<std::uint32_t>(-column);
        hres += column;
        column = 0;
    }
    if (line < 0) {
        y_start += y_add * static_cast<std::uint32_t>(-line);
        vres += line;
        line = 0;
    }
    hres = std::min(hres, kScreenWidth - column);
    vres = std::min(vres, field_lines - line);
    return {hres, vres, column, line, x_start, y_start, x_add, y_add, (regs_[kCtrl] & 3) >= 2 && hres > 0 && vres > 0};
}

std::pair<std::uint32_t, std::uint32_t> Vi::output_range() const {
    const auto w = window();
    if (!w.visible) return {0, 0};
    // Every row it shows and the ones the filters look at, with the columns beyond the edges.
    const auto width = static_cast<std::int64_t>(regs_[kWidth] & 0xFFF), pixel = std::int64_t{(regs_[kCtrl] & 3) == 3 ? 4 : 2};
    const auto last_column = static_cast<std::int64_t>((w.x_start + static_cast<std::uint32_t>(w.hres) * w.x_add) >> 10) + 8;
    const auto first = static_cast<std::int64_t>(w.y_start >> 10) - 1;
    const auto last = static_cast<std::int64_t>((w.y_start + static_cast<std::uint32_t>(w.vres) * w.y_add) >> 10) + 3;
    const auto origin = static_cast<std::int64_t>(regs_[kOrigin] & 0xFFFFFF);
    return {static_cast<std::uint32_t>(std::max<std::int64_t>(0, origin + (first * width - 8) * pixel)),
            static_cast<std::uint32_t>(origin + (last * width + last_column) * pixel)};
}

void Vi::output(std::span<const std::uint8_t> rdram, const RdpHiddenBits* hidden, Image& img) const {
    img.width = kScreenWidth;
    img.height = region_ == Region::Pal ? 576 : 480;
    const std::size_t size = static_cast<std::size_t>(img.width) * static_cast<std::size_t>(img.height);
    const int field_lines = img.height / 2;

    const std::uint32_t ctrl = regs_[kCtrl];
    const std::uint32_t type = ctrl & 3;
    const bool interlaced = (ctrl & (1U << 6)) != 0;
    const auto [hres, vres, column, line, x_start, y_start, x_add, y_add, visible] = window();
    if (!visible) {
        weave_.clear();
        weave_key_ = 0;
        img.argb.assign(size, kBlack);
        return;
    }

    // Interlaced: start from the previous field's output if it had the same size and pixel type.
    const int field = static_cast<int>(v_current_ & 1);
    const std::uint32_t key = 1U | (type << 1) | (static_cast<std::uint32_t>(img.height) << 3);
    if (interlaced && weave_key_ == key && weave_.size() == size) {
        img.argb.assign(weave_.begin(), weave_.end());  // weave_ keeps its buffer for the next field
        for (int y = 0; y < field_lines; ++y) {
            auto* row = img.argb.data() + static_cast<std::size_t>(2 * y + field) * kScreenWidth;
            std::fill(row, row + kScreenWidth, kBlack);
        }
    } else {
        img.argb.assign(size, kBlack);
    }

    const std::uint32_t aa_mode = (ctrl >> 8) & 3;
    vi::Framebuffer fb;
    fb.rdram = rdram;
    fb.hidden = hidden;
    fb.origin = regs_[kOrigin] & 0xFFFFFF;
    fb.width = regs_[kWidth] & 0xFFF;
    fb.rgba32 = type == 3;
    fb.use_coverage = aa_mode <= 1;
    const bool resample = aa_mode != 3;
    const bool gamma = (ctrl & (1U << 3)) != 0, gamma_dither = (ctrl & (1U << 2)) != 0;

    // Columns read: from x_start's to the last pixel's, plus the one it interpolates with.
    const auto first_col = static_cast<int>(x_start >> 10);
    const auto last_col = static_cast<int>((x_start + static_cast<std::uint32_t>(hres - 1) * x_add) >> 10) + 1;
    if ((gamma || gamma_dither) && (noise_width_ != hres || noise_.size() < static_cast<std::size_t>(vres))) {
        noise_width_ = hres;
        noise_.clear();
        std::uint32_t noise = kNoiseSeed;
        for (int y = 0; y < field_lines; ++y) {
            noise_.push_back(noise);
            for (int x = 0; x < hres; ++x) (void)next_noise(noise);
        }
    }
    // Per screen column: the row buffer index (<< 5) and the horizontal fraction.
    std::vector<std::uint32_t> columns(static_cast<std::size_t>(hres));
    for (int x = 0; x < hres; ++x) {
        const std::uint32_t xoffs = x_start + static_cast<std::uint32_t>(x) * x_add;
        columns[static_cast<std::size_t>(x)] =
            (static_cast<std::uint32_t>(static_cast<int>(xoffs >> 10) - first_col) << 5) | (resample ? (xoffs >> 5) & 31 : 0);
    }
    const EmitRow emit = gamma ? (gamma_dither ? &emit_row<true, true> : &emit_row<true, false>)
                               : (gamma_dither ? &emit_row<false, true> : &emit_row<false, false>);

    // Lines [from, to) of the picture, which depend on nothing but the framebuffer.
    const auto draw = [&, y0 = y_start, dy = y_add, width = hres, at_line = line, at_column = column](int from, int to) {
        RowCache rows(fb, first_col, last_col - first_col + 1, (ctrl & (1U << 16)) != 0, (ctrl & (1U << 4)) != 0);
        std::vector<vi::Color> blended(static_cast<std::size_t>(last_col - first_col + 1));
        for (int y = from; y < to; ++y) {
            const std::uint32_t curry = y0 + static_cast<std::uint32_t>(y) * dy;
            const auto fb_row = static_cast<int>(curry >> 10);
            const unsigned yfrac = (curry >> 5) & 31;
            const vi::Color* top = rows.get(fb_row, fb_row + 1);
            const vi::Color* source = top;
            if (resample && yfrac != 0) {  // interpolate the two rows once per column, not per screen pixel
                const vi::Color* bottom = rows.get(fb_row + 1, fb_row);
                for (std::size_t i = 0; i < blended.size(); ++i) blended[i] = vi::lerp(top[i], bottom[i], yfrac);
                source = blended.data();
            }
            const int screen_line = at_line + y;
            auto* out = img.argb.data() + static_cast<std::size_t>(2 * screen_line + (interlaced ? field : 0)) * kScreenWidth + at_column;
            std::uint32_t noise = noise_.empty() ? 0 : noise_[static_cast<std::size_t>(y)];
            emit(out, source, columns.data(), width, noise);
            if (!interlaced) std::copy(out, out + width, out + kScreenWidth);
        }
    };
    if (pool_ != nullptr) {
        const int parts = static_cast<int>(pool_->parts()), lines = vres;
        pool_->run([&](unsigned part) { draw(lines * static_cast<int>(part) / parts, lines * (static_cast<int>(part) + 1) / parts); });
    } else {
        draw(0, vres);
    }

    if (interlaced) {
        weave_ = img.argb;
        weave_key_ = key;
    } else {
        weave_.clear();
        weave_key_ = 0;
    }
}

}  // namespace ezy::n64
