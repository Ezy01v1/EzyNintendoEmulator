#include "gc/gx/deferred_copies.hpp"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <mutex>
#include <utility>

#include "gc/gx/efb_copy.hpp"
#include "gc/gx/host_access.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#undef DrawState
#endif
#if defined(_M_X64) || defined(__SSE2__)
#include <xmmintrin.h>
#endif

namespace ezy::gc::gx {
namespace {
constexpr std::size_t kPage = 4096;
// More than any frame makes; also bounds the per-page counts and the GPU images held.
constexpr std::size_t kMaxPending = 64;
constexpr std::size_t kMaxKept = 32, kMaxKeptBytes = 64 * 1024;
// The widest access made to MEM1 (an AVX copy), for one of unknown width.
constexpr std::size_t kMaxAccess = 32;
// A step costs two exceptions, some microseconds; reading a copy back, a wait for the GPU, which
// can take milliseconds.
constexpr std::uint8_t kMaxSteps = 250;
// A page is busy after having been resolved so often because of what is beside its copies.
constexpr std::uint8_t kBusyPage = 4, kBusyTouched = 12;
// Or so often had this many accesses beside one.
constexpr std::uint8_t kManySteps = 16;
constexpr std::uint32_t kBusyFields = 120;

#ifdef _WIN32
std::mutex registry_mutex;
std::vector<DeferredCopies*> registry;
void* handler = nullptr;
thread_local DeferredCopies* stepping = nullptr;
constexpr DWORD kTrapFlag = 0x100;

LONG CALLBACK handle_fault(EXCEPTION_POINTERS* info) {
    const auto& record = *info->ExceptionRecord;
    if (record.ExceptionCode == EXCEPTION_SINGLE_STEP && stepping) {
        std::exchange(stepping, nullptr)->end_step();
        info->ContextRecord->EFlags &= ~kTrapFlag;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (record.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record.NumberParameters < 2)
        return EXCEPTION_CONTINUE_SEARCH;
    // The faulting code may run with the guest's rounding mode. Resuming restores its context.
#if defined(_M_X64) || defined(__SSE2__)
    _mm_setcsr(0x1F80);
#endif
    std::vector<DeferredCopies*> owners;
    {
        std::lock_guard lock(registry_mutex);
        owners = registry;
    }
    // A write or a read, not an instruction fetch.
    const auto access = record.ExceptionInformation[0] <= 1
                            ? decode_host_access(reinterpret_cast<const std::uint8_t*>(info->ContextRecord->Rip)) : HostAccess{};
    for (auto* owner : owners) {
        const auto address = record.ExceptionInformation[1];
        const auto result = owner->on_fault(address, access.bytes, access.length != 0);
        if (result == DeferredCopies::Fault::NotOurs) continue;
        if (result == DeferredCopies::Fault::ByHand) {
            run_host_access(access, owner->unprotected(address), &info->ContextRecord->Rax);
            info->ContextRecord->Rip += access.length;
        }
        if (result == DeferredCopies::Fault::Step) {
            stepping = owner;
            info->ContextRecord->EFlags |= kTrapFlag;
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

int row_bytes_of(EfbCopyFormat format, int padded_width) {
    switch (efb_copy_texture_format(format)) {
        case TextureFormat::I4: return padded_width * 4;                      // 8x8 in 32 bytes
        case TextureFormat::I8:
        case TextureFormat::IA4: return padded_width * 4;                     // 8x4 in 32 bytes
        case TextureFormat::RGBA8: return padded_width * 16;                  // 4x4 in 64 bytes
        default: return padded_width * 8;                                     // 4x4 in 32 bytes
    }
}
int block_width(TextureFormat format) {
    return format == TextureFormat::I4 || format == TextureFormat::I8 || format == TextureFormat::IA4 ? 8 : 4;
}
int block_height(TextureFormat format) { return format == TextureFormat::I4 ? 8 : 4; }
// Bits per texel of the formats a GPU copy can be reinterpreted between; 0 for the others.
int texel_bits(TextureFormat format) {
    switch (format) {
        case TextureFormat::I4: return 4;
        case TextureFormat::I8:
        case TextureFormat::IA4: return 8;
        case TextureFormat::IA8:
        case TextureFormat::RGB565:
        case TextureFormat::RGB5A3: return 16;
        case TextureFormat::RGBA8: return 32;
        default: return 0;
    }
}
}  // namespace

bool DeferredCopies::available() {
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwPageSize == kPage;
#else
    return false;
#endif
}

DeferredCopies::DeferredCopies(Backend& backend, std::span<std::uint8_t> mem1, std::span<std::uint8_t> alias)
    : backend_(backend), mem1_(mem1), raw_(alias.empty() ? mem1 : alias), aliased_(!alias.empty()), base_(reinterpret_cast<std::uintptr_t>(mem1.data()) & ~(kPage - 1)) {
    page_refs_.resize((reinterpret_cast<std::uintptr_t>(mem1.data()) + mem1.size() - base_ + kPage - 1) / kPage);
    page_steps_.resize(page_refs_.size());
    page_busy_.resize(page_refs_.size());
    pending_.reserve(kMaxPending);
    open_pages_.reserve(8);
#ifdef _WIN32
    std::lock_guard lock(registry_mutex);
    if (!handler) handler = AddVectoredExceptionHandler(1, handle_fault);
    registry.push_back(this);
#endif
}

DeferredCopies::~DeferredCopies() {
    try {
        resolve_all();
    } catch (...) {
        // The machine is going away. resolve() has already lifted the protection.
    }
    for (const auto ticket : retired_) backend_.release_copy(ticket);
    for (const auto& c : composed_) backend_.release_texture(c.texture);
    for (const auto& k : kept_) backend_.release_copy(k.copy.ticket);
#ifdef _WIN32
    std::lock_guard lock(registry_mutex);
    std::erase(registry, this);
    if (registry.empty() && handler) {
        RemoveVectoredExceptionHandler(handler);
        handler = nullptr;
    }
#endif
}

bool DeferredCopies::Pending::overlaps(const Pending& o) const {
    if (dest >= o.end() || o.dest >= end()) return false;
    if (stride != o.stride || xfb || o.xfb) return true;
    // With the same stride they can be side by side, in other columns.
    const auto column = dest >= o.dest ? (dest - o.dest) % stride : (stride - (o.dest - dest) % stride) % stride;
    return column < o.row_bytes || column + row_bytes > stride;
}

void DeferredCopies::check() {
    std::lock_guard lock(mutex_);
    if (failure_) std::rethrow_exception(std::exchange(failure_, {}));
}

DeferredCopies::Pages DeferredCopies::pages_of(std::size_t at, std::size_t bytes) const {
    const auto start = reinterpret_cast<std::uintptr_t>(mem1_.data()) + at - base_;
    return {start / kPage, (start + bytes - 1) / kPage};
}

bool DeferredCopies::has_own_page(const Pending& p) const {
    const auto start = reinterpret_cast<std::uintptr_t>(mem1_.data()) + p.dest - base_;
    return (start + kPage - 1) / kPage < (start + p.bytes()) / kPage;
}

bool DeferredCopies::on_busy_page(const Pending& p) {
    if (!aliased_ || p.xfb || has_own_page(p)) return false;
    bool busy = false;
    const auto pages = pages_of(p.dest, p.bytes());
    for (auto page = pages.first; page <= pages.last; ++page) {
        auto& b = page_busy_[page];
        if (field_ - b.field > kBusyFields) b = {};
        b.field = field_;
        if (b.touched && (!late_ || b.times < kBusyTouched)) return false;
        busy = busy || b.times >= kBusyPage;
    }
    return busy;
}

void DeferredCopies::note_busy(std::size_t page) {
    auto& b = page_busy_[page];
    if (b.times < kBusyTouched) ++b.times;
    if (b.touched ? late_ && b.times == kBusyTouched : b.times >= kBusyPage) loosen(page);
}

void DeferredCopies::loosen(std::size_t page) {
    for (auto& p : pending_) {
        const auto pages = guarded(p);
        if (page < pages.first || page > pages.last || !on_busy_page(p)) continue;
        // Nobody has reached these bytes since the copy.
        const auto all = raw_.subspan(p.dest, p.bytes());
        p.head.assign(all.begin(), all.end());
        p.tail.clear();
        p.loose = true;
        ++counters_.loose;
        for (auto at = pages.first; at <= pages.last; ++at) --page_refs_[at];
        open(p);
        close(p);
    }
}

bool DeferredCopies::untouched(const Pending& p) const {
    return !p.loose || std::ranges::equal(p.head, raw_.subspan(p.dest, p.bytes()));
}

DeferredCopies::Pages DeferredCopies::guarded(const Pending& p) const {
    if (p.loose) return {1, 0};
    const auto start = reinterpret_cast<std::uintptr_t>(mem1_.data()) + p.dest - base_;
    const auto first = (start + kPage - 1) / kPage, end = (start + p.bytes()) / kPage;
    return first < end ? Pages{first, end - 1} : pages_of(p.dest, p.bytes());
}

void DeferredCopies::open(const Pending& p) const { protect(pages_of(p.dest, p.bytes()), true); }

void DeferredCopies::close(const Pending& p) const {
    const auto pages = pages_of(p.dest, p.bytes());
    for (auto page = pages.first; page <= pages.last;) {
        if (!page_refs_[page]) {
            ++page;
            continue;
        }
        const auto first = page;
        while (page <= pages.last && page_refs_[page]) ++page;
        protect({first, page - 1}, false);
    }
}

// Without an alias the caller has opened the pages.
void DeferredCopies::save_edges(Pending& p) const {
    const auto pages = guarded(p);
    if (p.loose) {
        const auto all = raw_.subspan(p.dest, p.bytes());
        p.head.assign(all.begin(), all.end());
        p.tail.clear();
        return;
    }
    const auto begin = reinterpret_cast<std::uintptr_t>(mem1_.data()) + p.dest, end = begin + p.bytes();
    const auto first = base_ + pages.first * kPage, last = base_ + (pages.last + 1) * kPage;
    const auto all = raw_.subspan(p.dest, p.bytes());
    const auto head = all.first(first > begin ? first - begin : 0), tail = all.last(end > last ? end - last : 0);
    p.head.assign(head.begin(), head.end());
    p.tail.assign(tail.begin(), tail.end());
}

// Never protect a host page that also holds memory outside MEM1.
bool DeferredCopies::guardable(const Pending& p) const {
    const auto pages = pages_of(p.dest, p.bytes());
    const auto begin = reinterpret_cast<std::uintptr_t>(mem1_.data());
    return base_ + pages.first * kPage >= begin && base_ + (pages.last + 1) * kPage <= begin + mem1_.size();
}

void DeferredCopies::protect(Pages pages, bool accessible) const {
#ifdef _WIN32
    DWORD old;
    if (!VirtualProtect(reinterpret_cast<void*>(base_ + pages.first * kPage), (pages.last - pages.first + 1) * kPage,
                        accessible ? PAGE_READWRITE : PAGE_NOACCESS, &old))
        throw BackendError("VirtualProtect failed on MEM1 with error " + std::to_string(GetLastError()));
#else
    (void)pages, (void)accessible;
#endif
}

void DeferredCopies::begin_copy() {
    std::lock_guard lock(mutex_);
    check();
    resolve_fetched();
    for (const auto ticket : retired_) backend_.release_copy(ticket);
    retired_.clear();
    std::erase_if(composed_, [&](const Composed& c) {
        const bool whole = std::ranges::all_of(c.serials, [&](std::uint64_t serial) {
            return std::ranges::any_of(pending_, [&](const Pending& p) { return p.serial == serial; }) ||
                   std::ranges::any_of(kept_, [&](const Kept& k) { return k.copy.serial == serial; });
        });
        if (!whole) backend_.release_texture(c.texture);
        return !whole;
    });
}

void DeferredCopies::add(Pending p) {
    p.serial = ++counters_.deferred;
    forget_kept(p);
    p.loose = on_busy_page(p);
    counters_.loose += p.loose;
    const auto pages = guarded(p);
    if (!p.loose) page_steps_[pages.first] = page_steps_[pages.last] = 0;
    // One that is not protected in the same way goes first.
    discard([&](const Pending& o) { return o.same_place(p) && o.loose != p.loose; });
    const auto old = std::ranges::find_if(pending_, [&](const Pending& o) { return o.same_place(p); });
    if (old != pending_.end()) {
        // Nobody looked at the old bytes, and the pages are already protected. If the old copy
        // was drawn with, the new one will be too: make its texture while no draw is queued.
        // The edge pages may be protected by a small copy beside this one.
        const auto touched = pages_of(p.dest, p.bytes());
        const bool shared = p.loose || (touched.first < pages.first && page_refs_[touched.first]) ||
                            (touched.last > pages.last && page_refs_[touched.last]);
        if (shared && !aliased_) open(p);
        save_edges(p);
        if (shared && !aliased_) close(p);
        const auto wanted = std::exchange(*old, p);
        backend_.release_copy(wanted.ticket);
        ++counters_.dropped;
        if (wanted.texture.id && wanted.format == p.format) {
            old->texture = backend_.copy_texture(p.ticket, p.format, wanted.texture_format, wanted.texture_width,
                                                 wanted.texture_height);
            old->texture_format = wanted.texture_format;
            old->texture_width = wanted.texture_width;
            old->texture_height = wanted.texture_height;
        }
        return;
    }
    try {
        if (!aliased_) open(p);
        save_edges(p);
        for (auto page = pages.first; page <= pages.last; ++page) ++page_refs_[page];
        close(p);
    } catch (...) {
        backend_.release_copy(p.ticket);
        throw;
    }
    pending_.push_back(std::move(p));
    // The pieces may now cover an older copy.
    const auto& last = pending_.back();
    const auto under = std::ranges::find_if(pending_, [&](const Pending& o) { return o.serial < last.serial && o.overlaps(last); });
    if (under == pending_.end()) return;
    std::vector<const Pending*> pieces;
    std::size_t covered = 0;
    for (const auto& q : pending_) {
        if (q.serial <= under->serial || !under->covers(q)) continue;
        if (std::ranges::any_of(pieces, [&](const Pending* other) { return other->overlaps(q); })) return;
        pieces.push_back(&q);
        covered += std::size_t{q.row_bytes} * q.rows;
    }
    if (covered == under->bytes()) discard([serial = under->serial](const Pending& o) { return o.serial == serial; });
}

template <typename Which>
void DeferredCopies::discard(Which which) {
    const auto chosen = std::stable_partition(pending_.begin(), pending_.end(), [&](const Pending& p) { return !which(p); });
    if (chosen == pending_.end()) return;
    const std::vector<Pending> gone(std::make_move_iterator(chosen), std::make_move_iterator(pending_.end()));
    pending_.erase(chosen, pending_.end());
    for (const auto& p : gone) {
        const auto pages = guarded(p);
        for (auto page = pages.first; page <= pages.last; ++page) --page_refs_[page];
        retired_.push_back(p.ticket);
        ++counters_.dropped;
    }
    for (const auto& p : gone) {
        open(p);
        close(p);
    }
}

bool DeferredCopies::still_there(const Kept& k) const {
    return std::ranges::equal(raw_.subspan(k.copy.dest, k.bytes.size()), k.bytes);
}

// `p` has just been written, `exact` if every byte.
void DeferredCopies::keep(Pending& p, bool exact) {
    const auto on_it = [&](const Pending& o) { return o.serial > p.serial && o.overlaps(p); };
    if (!exact || !aliased_ || p.xfb || !p.contiguous() || p.bytes() > kMaxKeptBytes || std::ranges::any_of(pending_, on_it)) {
        retired_.push_back(p.ticket);
        return;
    }
    forget_kept(p);
    if (kept_.size() >= kMaxKept) {
        retired_.push_back(kept_.front().copy.ticket);
        kept_.erase(kept_.begin());
    }
    const auto bytes = raw_.subspan(p.dest, p.bytes());
    kept_.push_back({p, {bytes.begin(), bytes.end()}});
}

void DeferredCopies::forget_kept(const Pending& under) {
    std::erase_if(kept_, [&](const Kept& k) {
        if (!k.copy.overlaps(under)) return false;
        retired_.push_back(k.copy.ticket);
        return true;
    });
}

// The bytes a copy saved at its edges tell what the guest changes afterwards, not what an older
// copy under it writes now.
template <typename Write>
void DeferredCopies::write_under(const Pending& p, std::span<Pending> others, Write write) {
    struct Edge {
        std::vector<std::uint8_t>* saved;
        std::span<const std::uint8_t> now;
        std::vector<std::uint8_t> before;
    };
    std::vector<Edge> edges;
    for (const auto list : {others, std::span(pending_)}) {
        for (auto& q : list) {
            if (q.serial <= p.serial || !q.overlaps(p)) continue;
            const auto all = raw_.subspan(q.dest, q.bytes());
            for (auto [saved, now] : {std::pair{&q.head, all.first(q.head.size())}, std::pair{&q.tail, all.last(q.tail.size())}})
                if (!now.empty()) edges.push_back({saved, now, {now.begin(), now.end()}});
        }
    }
    write();
    for (auto& e : edges)
        for (std::size_t i = 0; i < e.now.size(); ++i)
            if ((*e.saved)[i] == e.before[i]) (*e.saved)[i] = e.now[i];
}

bool DeferredCopies::defer_xfb(Rect src, std::uint32_t dest, std::uint32_t stride, float y_scale, float gamma,
                               std::uint32_t filter_sum) {
    std::lock_guard lock(mutex_);
    if (src.width <= 0 || src.height <= 0 || (src.width & 1) || !(y_scale > 0 && y_scale <= 256)) return false;
    Pending p;
    p.xfb = true;
    p.dest = dest;
    p.stride = stride;
    p.row_bytes = 2 * static_cast<std::uint32_t>(src.width);
    p.rows = xfb_copy_rows(src.height, y_scale);
    p.width = src.width / 2;
    p.height = src.height;
    p.y_scale = y_scale;
    // Rows that overlap each other depend on the write order. Leave them to the simple path.
    if (p.stride < p.row_bytes || !guardable(p)) return false;
    discard([&](const Pending& o) { return !o.same_place(p) && p.covers(o); });
    resolve([&](const Pending& o) { return !o.same_place(p) && o.overlaps(p); });
    if (pending_.size() >= kMaxPending) return false;
    p.ticket = backend_.begin_xfb_copy(src, gamma, filter_sum);
    if (!p.ticket) return false;
    add(p);
    return true;
}

std::size_t DeferredCopies::defer_texture(const TextureCopy& copy, Rect src, std::uint32_t dest, std::uint32_t stride) {
    std::lock_guard lock(mutex_);
    const auto size = texture_copy_size(copy, src);
    if (size.padded_width <= 0 || size.padded_height <= 0) return 0;
    Pending p;
    p.format = copy.format;
    p.dest = dest;
    p.stride = stride;
    p.row_bytes = static_cast<std::uint32_t>(row_bytes_of(copy.format, size.padded_width));
    p.rows = static_cast<std::uint32_t>(size.padded_height / block_height(efb_copy_texture_format(copy.format)));
    p.width = size.padded_width;
    p.height = size.padded_height;
    if (p.stride < p.row_bytes || p.dest + p.bytes() > mem1_.size() || !guardable(p)) return 0;
    // Nobody will see what it covers. It can lie on part of older copies; all wait then.
    discard([&](const Pending& o) { return !o.same_place(p) && p.covers(o); });
    resolve([&](const Pending& o) { return o.xfb && !o.same_place(p) && o.overlaps(p); });
    if (pending_.size() >= kMaxPending) return 0;
    p.ticket = backend_.begin_texture_copy(copy, src);
    if (!p.ticket) return 0;
    add(p);
    return p.bytes();
}

void DeferredCopies::prepare_write(std::uint32_t at, std::size_t bytes) {
    std::lock_guard lock(mutex_);
    if (pending_.empty() || !bytes || at + bytes > mem1_.size()) return;
    const auto target = pages_of(at, bytes);
    resolve([&](const Pending& p) {
        const auto pages = pages_of(p.dest, p.bytes());
        return pages.first <= target.last && target.first <= pages.last;
    });
}

void DeferredCopies::prepare_access(std::uint32_t at, std::size_t bytes) {
    std::lock_guard lock(mutex_);
    resolve([&](const Pending& p) { return at < p.dest + p.bytes() && p.dest < at + bytes; });
}

// The copies without a page of their own whose bytes are here: an access beside one costs more.
void DeferredCopies::resolve_fetched() {
    resolve([&](const Pending& p) {
        return p.bytes() < 2 * kPage && !p.xfb && backend_.copy_fetched(p.ticket);
    });
}

void DeferredCopies::end_field() {
    std::lock_guard lock(mutex_);
    ++field_;
    check();
    for (auto& p : pending_) {
        if ((p.head.empty() && p.tail.empty()) || ++p.fields < kEdgeFields - 1 || p.fields > kEdgeFields) continue;
        if (p.fields == kEdgeFields - 1) {
            backend_.prefetch_copy(p.ticket);
        } else {
            write_edges(p);
            ++counters_.edges;
        }
    }
}

TextureHandle DeferredCopies::texture(std::uint32_t address, TextureFormat format, int width, int height, unsigned levels) {
    std::lock_guard lock(mutex_);
    if (levels != 1) return compose(address, format, width, height, levels);
    const auto here = [&](const Pending& p) { return !p.xfb && p.dest == address; };
    Pending* newest = nullptr;
    for (auto& p : pending_)
        if (here(p) && (!newest || p.serial > newest->serial)) newest = &p;
    Pending* found = nullptr;
    if (newest) {
        // Not with another on it.
        if (untouched(*newest) && std::ranges::none_of(pending_, [&](const Pending& o) { return o.serial > newest->serial && o.overlaps(*newest); }))
            found = newest;
    } else if (const auto old = std::ranges::find_if(kept_, [&](const Kept& k) { return here(k.copy); });
               old != kept_.end() && still_there(*old)) {
        found = &old->copy;
    }
    if (!found) return compose(address, format, width, height, levels);
    auto& p = *found;
    if (p.texture.id && p.texture_format == format && p.texture_width == width && p.texture_height == height) {
        ++counters_.gpu_textures;
        return p.texture;
    }
    // One reinterpretation per copy: a draw may already be using the first.
    const auto bits = texel_bits(format);
    const auto tile = block_width(format);
    if (p.texture.id || !bits || bits != texel_bits(efb_copy_texture_format(p.format)) ||
        p.stride != p.row_bytes || (width + tile - 1) / tile * tile != p.width || height > p.height)
        return compose(address, format, width, height, levels);
    p.texture = backend_.copy_texture(p.ticket, p.format, format, width, height);
    p.texture_format = format;
    p.texture_width = width;
    p.texture_height = height;
    if (p.texture.id) ++counters_.gpu_textures;
    return p.texture;
}

bool DeferredCopies::gather(std::uint32_t address, TextureFormat format, int width, int height, unsigned levels, bool with_kept,
                            Gathered& out) const {
    const auto bits = texel_bits(format);
    if (!bits) return false;
    for (unsigned level = 0; level < levels; ++level)
        out.size += texture_size(format, std::max(1, width >> level), std::max(1, height >> level));
    std::vector<const Pending*> copies;
    const auto inside = [&](const Pending& p) { return address < p.end() && p.dest < address + out.size; };
    for (const auto& p : pending_)
        if (inside(p)) copies.push_back(&p);
    if (with_kept)
        for (const auto& k : kept_)
            if (inside(k.copy) && still_there(k)) copies.push_back(&k.copy);
    std::ranges::sort(copies, {}, &Pending::serial);
    const auto tile = block_width(format), tile_height = block_height(format);
    const std::uint32_t tile_bytes = bits == 32 ? 64 : 32;
    for (const auto* copy : copies) {
        const auto& p = *copy;
        if (p.xfb || p.dest < address || !untouched(p) || bits != texel_bits(efb_copy_texture_format(p.format)) ||
            (!out.parts.empty() && p.format != out.copied)) return false;
        // Its level, and the place in it.
        std::size_t at = p.dest - address, bytes = 0;
        unsigned level = 0;
        for (;; at -= bytes, ++level) {
            bytes = texture_size(format, std::max(1, width >> level), std::max(1, height >> level));
            if (at < bytes) break;
        }
        const int w = (std::max(1, width >> level) + tile - 1) / tile * tile,
                  h = (std::max(1, height >> level) + tile_height - 1) / tile_height * tile_height;
        const auto stride = static_cast<std::uint32_t>(w / tile) * tile_bytes;
        if ((p.stride != stride && p.rows != 1) || at % tile_bytes) return false;
        const int x = static_cast<int>(at % stride / tile_bytes) * tile, y = static_cast<int>(at / stride) * tile_height;
        if (x + p.width > w || y + p.height > h) return false;
        out.copied = p.format;
        out.covered += std::size_t{p.row_bytes} * p.rows;
        out.parts.push_back({p.ticket, level, x, y});
        out.serials.push_back(p.serial);
    }
    return !out.parts.empty();
}

TextureHandle DeferredCopies::composed(const Gathered& g, std::uint32_t address, TextureFormat format, int width, int height,
                                       unsigned levels, TextureHandle base, std::uint64_t version) {
    for (const auto& c : composed_) {
        if (c.address == address && c.format == format && c.width == width && c.height == height && c.levels == levels &&
            c.base == version && c.serials == g.serials) {
            ++counters_.gpu_textures;
            return c.texture;
        }
    }
    const auto texture = backend_.compose_texture(g.parts, g.copied, format, width, height, levels, base);
    if (!texture.id) return {};
    composed_.push_back({address, format, width, height, levels, g.serials, texture, version});
    ++counters_.gpu_textures;
    return texture;
}

TextureHandle DeferredCopies::compose(std::uint32_t address, TextureFormat format, int width, int height, unsigned levels) {
    Gathered g;
    if (!gather(address, format, width, height, levels, true, g) || g.covered != g.size) return {};
    return composed(g, address, format, width, height, levels, {}, 0);
}

bool DeferredCopies::can_overlay(std::uint32_t address, TextureFormat format, int width, int height) {
    std::lock_guard lock(mutex_);
    Gathered g;
    return aliased_ && !pending_.empty() && gather(address, format, width, height, 1, false, g);
}

TextureHandle DeferredCopies::overlay(std::uint32_t address, TextureFormat format, int width, int height, TextureHandle base,
                                      std::uint64_t version) {
    std::lock_guard lock(mutex_);
    Gathered g;
    if (!gather(address, format, width, height, 1, false, g)) return {};
    return composed(g, address, format, width, height, 1, base, version);
}

SharedPicture DeferredCopies::show(std::uint32_t address, std::uint32_t stride, int width, int height) {
    std::lock_guard lock(mutex_);
    const auto it = std::ranges::find_if(pending_, [&](const Pending& p) {
        return p.xfb && p.dest == address && p.stride == stride && p.width * 2 == width && p.y_scale == 1 &&
               std::cmp_greater_equal(p.rows, height);
    });
    if (it == pending_.end() || height <= 0) return {};
    // The edges are not protected: the guest may have drawn there since.
    const auto all = raw_.subspan(it->dest, it->bytes());
    if (!it->head.empty() && !std::ranges::equal(it->head, all.first(it->head.size()))) return {};
    if (!it->tail.empty() && !std::ranges::equal(it->tail, all.last(it->tail.size()))) return {};
    auto picture = backend_.show_copy(it->ticket, height);
    if (picture.handle) ++counters_.shown;
    picture.id = it->serial;
    return picture;
}

void DeferredCopies::render(const Pending& p, std::span<std::uint8_t> out, std::uint32_t at) {
    image_.resize(static_cast<std::size_t>(p.width) * static_cast<std::size_t>(p.height));
    backend_.read_copy(p.ticket, image_);
    if (!p.xfb) {
        // The generations were already advanced when the copy was made.
        encode_efb_copy(p.format, image_, p.width, p.height, out, at, p.stride);
        return;
    }
    for (std::uint32_t row = 0; row < p.rows; ++row) {
        const auto from = static_cast<std::size_t>(xfb_source_row(row, p.y_scale, p.height)) * static_cast<std::size_t>(p.width);
        std::memcpy(out.data() + at + std::size_t{row} * p.stride, image_.data() + from, p.row_bytes);
    }
}

// Whether the guest has written over the copy itself at its edges, and not only between its rows.
bool DeferredCopies::reused(const Pending& p) const {
    const auto all = raw_.subspan(p.dest, p.bytes());
    const auto changed = [&](const std::vector<std::uint8_t>& saved, std::size_t at) {
        for (std::size_t i = 0; i < saved.size(); ++i)
            if (all[at + i] != saved[i] && (at + i) % p.stride < p.row_bytes) return true;
        return false;
    };
    return changed(p.head, 0) || changed(p.tail, p.bytes() - p.tail.size());
}

// Only what the guest has not changed since the copy. If it has changed anything, nothing: the
// memory serves for something else, and what the guest wrote there can also be what it was before.
// (Luigi's Mansion frees a picture when the player skips a scene. A zero of its list of free blocks
// was where there had been one.)
void DeferredCopies::update_edges(Pending& p) {
    if (reused(p)) return;
    const auto update = [](std::span<std::uint8_t> now, std::vector<std::uint8_t>& saved, const std::uint8_t* copied) {
        for (std::size_t i = 0; i < now.size(); ++i) {
            if (now[i] != saved[i]) continue;
            now[i] = saved[i] = copied[i];
        }
    };
    const auto all = raw_.subspan(p.dest, p.bytes());
    update(all.first(p.head.size()), p.head, bytes_.data());
    update(all.last(p.tail.size()), p.tail, bytes_.data() + bytes_.size() - p.tail.size());
}

bool DeferredCopies::write(Pending& p) {
    if (p.head.empty() && p.tail.empty()) {
        render(p, raw_, p.dest);
        return true;
    }
    // The guest may be using the edges.
    const auto all = raw_.subspan(p.dest, p.bytes());
    bytes_.assign(all.begin(), all.end());
    std::ranges::copy(p.head, bytes_.begin());
    std::ranges::copy(p.tail, bytes_.end() - static_cast<std::ptrdiff_t>(p.tail.size()));
    render(p, bytes_, 0);
    const auto middle = p.bytes() - p.head.size() - p.tail.size();
    std::memcpy(all.data() + p.head.size(), bytes_.data() + p.head.size(), middle);
    update_edges(p);
    return std::ranges::equal(all, bytes_);
}

void DeferredCopies::write_edges(Pending& p) {
    // Bytes between rows keep the saved value, so they compare as unchanged below.
    bytes_.resize(p.bytes());
    std::ranges::copy(p.head, bytes_.begin());
    std::ranges::copy(p.tail, bytes_.end() - static_cast<std::ptrdiff_t>(p.tail.size()));
    render(p, bytes_, 0);
    if (!aliased_) open(p);
    write_under(p, {}, [&] { update_edges(p); });
    if (!aliased_) close(p);
}

template <typename Which>
void DeferredCopies::resolve(Which which) {
    auto chosen = std::stable_partition(pending_.begin(), pending_.end(), [&](const Pending& p) { return !which(p); });
    if (chosen == pending_.end()) return;
    // With each, the older ones it lies on.
    for (auto before = pending_.end(); before != chosen;) {
        before = chosen;
        chosen = std::stable_partition(pending_.begin(), before, [&](const Pending& o) {
            return std::none_of(before, pending_.end(), [&](const Pending& p) { return o.serial < p.serial && o.overlaps(p); });
        });
    }
    std::vector<Pending> work(std::make_move_iterator(chosen), std::make_move_iterator(pending_.end()));
    pending_.erase(chosen, pending_.end());
    std::ranges::sort(work, {}, &Pending::serial);
    for (const auto& p : work) {
        const auto pages = guarded(p);
        for (auto page = pages.first; page <= pages.last; ++page) --page_refs_[page];
        if (!aliased_) open(p);
    }
    std::exception_ptr failure;
    std::size_t written = 0;
    try {
        for (; written < work.size(); ++written) {
            auto& p = work[written];
            const auto later = std::span(work).subspan(written + 1);
            bool exact = false;
            write_under(p, later, [&] { exact = write(p); });
            keep(p, exact && std::ranges::none_of(later, [&](const Pending& o) { return o.overlaps(p); }));
            ++counters_.resolved;
        }
    } catch (...) {
        failure = std::current_exception();
        for (; written < work.size(); ++written) retired_.push_back(work[written].ticket);
    }
    // Another copy may protect the first or last page of these. With an alias the pages open now
    // that the bytes are there.
    for (const auto& p : work) {
        if (aliased_) open(p);
        close(p);
    }
    if (failure) std::rethrow_exception(failure);
}

void DeferredCopies::resolve_all() {
    std::lock_guard lock(mutex_);
    resolve([](const Pending&) { return true; });
}

DeferredCopies::Fault DeferredCopies::on_fault(std::uintptr_t address, std::size_t bytes, bool by_hand) noexcept {
    if (address < base_) return Fault::NotOurs;
    const auto page = (address - base_) / kPage;
    if (page >= page_refs_.size()) return Fault::NotOurs;
    std::lock_guard lock(mutex_);
    if (!page_refs_[page]) {
        // The other thread may have just opened it.
#ifdef _WIN32
        MEMORY_BASIC_INFORMATION now;
        if (VirtualQuery(reinterpret_cast<void*>(address), &now, sizeof(now)) && now.Protect == PAGE_READWRITE) return Fault::Retry;
#endif
        return Fault::NotOurs;
    }
    ++counters_.faults;
    const auto at = address - reinterpret_cast<std::uintptr_t>(mem1_.data());
    if (std::ranges::any_of(pending_, [&](const Pending& p) { return at < p.end() && p.dest < at + std::max<std::size_t>(bytes, 1); }))
        page_busy_[page].touched = true;
    // An access that comes from the page before faults at the first byte of this one.
    if (!bytes || address % kPage == 0) bytes = kMaxAccess, by_hand = false;
    // Beside the copies, unless they can be written without waiting.
    const bool beside = std::ranges::none_of(pending_, [&](const Pending& p) {
        return at < p.dest + p.bytes() && p.dest < at + bytes;
    }) && std::ranges::any_of(pending_, [&](const Pending& p) {
        const auto pages = guarded(p);
        return pages.first <= page && page <= pages.last && !backend_.copy_fetched(p.ticket);
    });
    try {
        // Nothing else of the access can be on a protected page.
        if (beside && page_steps_[page] == kManySteps) {
            note_busy(page);  // once for each copy
            if (!page_refs_[page]) return Fault::Retry;
        }
        if (beside && by_hand && aliased_ && page_steps_[page] < kMaxSteps && address / kPage == (address + bytes - 1) / kPage) {
            ++page_steps_[page];
            ++counters_.stepped;
            ++counters_.by_hand;
            return Fault::ByHand;
        }
        if (beside && page_steps_[page] < kMaxSteps && open_pages_.size() < open_pages_.capacity()) {
            protect({page, page}, true);
            open_pages_.push_back(page);
            ++page_steps_[page];
            ++counters_.stepped;
            return Fault::Step;
        }
        if (beside && !page_busy_[page].touched) {
            note_busy(page);
            if (!page_refs_[page]) return Fault::Retry;
        }
        resolve([&](const Pending& p) {
            const auto pages = guarded(p);
            return pages.first <= page && page <= pages.last;
        });
    } catch (...) {
        if (!failure_) failure_ = std::current_exception();
    }
    return page_refs_[page] ? Fault::NotOurs : Fault::Retry;
}

void DeferredCopies::end_step() noexcept {
    std::lock_guard lock(mutex_);
    for (const auto page : open_pages_) {
        if (!page_refs_[page]) continue;
        try {
            protect({page, page}, false);
        } catch (...) {
            if (!failure_) failure_ = std::current_exception();
        }
    }
    open_pages_.clear();
}

}  // namespace ezy::gc::gx
