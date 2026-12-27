#pragma once

#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <span>
#include <vector>

#include "gc/gx/backend.hpp"
#include "gc/gx/efb_encode.hpp"

namespace ezy::gc::gx {

// EFB copies whose bytes have not reached MEM1 yet. The backend keeps the finished copy on the
// GPU; the host pages that lie wholly inside its destination are made inaccessible, so the
// first access by anyone in this process (native code, the interpreter, DMA, the CP) faults,
// writes the bytes a synchronous copy would have written, and resumes. A copy replaced by
// another of the same shape before anyone looked is never read back.
//
// - The edges of such a copy (under a page at each end) share their pages with guest data in
//   constant use and are NOT protected: this is the one inexact part. They are written with the
//   rest, or at the kEdgeFields-th end_field() after the copy: later than a game of 20 or more
//   pictures a second replaces it. Until then a guest load there sees the old bytes. If the guest has changed any of
//   them since the copy, they are its own newer data and all are kept.
//   prepare_access() makes a range exact; the texture cache and the VI use it.
// - A copy with no page of its own is protected with whatever is beside it. An access that
//   cannot reach the copied bytes runs alone, as a single step with the page open, and leaves
//   the copy pending. A page that needs it too often is resolved instead.
// - If that happens again and again on a page where the guest has not once touched the copied bytes
//   themselves, such copies on it are "loose" from then on: not protected, as if they were all
//   edge. (Only with an alias.) The GPU's image serves the draws, and the bytes are written when
//   they have come, or as the edges are. Where the guest does touch them they stay protected, unless
//   allow_late(): then it takes longer to give up, and the guest may see the bytes of the copy before
//   for a moment, in exchange for thousands of faults.
// - With `alias`, a second view of MEM1 without the protection, two threads can use this: the
//   Gekko, whose accesses fault, and the CP, which reads the alias and calls prepare_access()
//   for what a copy may have written. Copies are only made while the Gekko waits. Without it
//   all MEM1 accesses and all calls happen on one thread. The backend has to queue its own work
//   behind the draws (Backend::queues_calls) if another thread makes those.
// - Host page protection does not cover system calls: do not pass MEM1 to ReadFile or WriteFile.
// - Pending copies do not overlap, with two exceptions: the rows of two can alternate, and a newer
//   one can lie on part of an older one (a picture replaced piece by piece). An older one is
//   always written before those on it, and forgotten once they cover it.
// - A small copy written to MEM1 is kept as long as its bytes there stay the same: draws still
//   take it from the GPU. A page can hold several, and ordinary data beside them.
// - A backend failure inside the fault handler cannot be thrown through the faulting code. It
//   is kept, the bytes stay as they were, and check() throws it.
class DeferredCopies {
public:
    static constexpr int kEdgeFields = 4;
    struct Counters {
        std::uint64_t deferred = 0;       // copies that did not wait for the GPU
        std::uint64_t dropped = 0;        // replaced before any access to MEM1
        std::uint64_t resolved = 0;       // written to MEM1 because of an access or an overlap
        std::uint64_t faults = 0;         // accesses that found a protected page
        std::uint64_t stepped = 0;        // of those, beside a copy: it stayed pending
        std::uint64_t by_hand = 0;        // of those, without opening the page
        std::uint64_t loose = 0;          // copies that were not protected, beside busy data
        std::uint64_t edges = 0;          // copies whose edges end_field() wrote
        std::uint64_t gpu_textures = 0;   // draws' textures taken from a copy without MEM1
        std::uint64_t shown = 0;          // pictures shown from a copy without MEM1
    };

    DeferredCopies(Backend& backend, std::span<std::uint8_t> mem1, std::span<std::uint8_t> alias = {});
    ~DeferredCopies();
    DeferredCopies(const DeferredCopies&) = delete;
    DeferredCopies& operator=(const DeferredCopies&) = delete;

    [[nodiscard]] static bool available();

    void allow_late(bool on) { late_ = on; }

    // Call as an EFB copy starts: frees the copies that draws up to here could still sample.
    void begin_copy();
    // False or 0: nothing was done, and the caller must copy synchronously, after prepare_write()
    // on the destination. The caller has checked that an XFB destination lies inside MEM1.
    bool defer_xfb(Rect src, std::uint32_t dest, std::uint32_t stride, float y_scale, float gamma,
                   std::uint32_t filter_sum);
    // Gives the bytes from `dest` to the end of the copy.
    std::size_t defer_texture(const TextureCopy& copy, Rect src, std::uint32_t dest, std::uint32_t stride);
    void prepare_write(std::uint32_t at, std::size_t bytes);
    // Resolves the copies with bytes in the range.
    void prepare_access(std::uint32_t at, std::size_t bytes);
    void end_field();

    // The texture at `address` if it is exactly a pending copy, or several that cover all of it
    // (the parts of a picture, the levels of a mipmap); id 0 otherwise. The handle stays valid
    // until the next begin_copy().
    TextureHandle texture(std::uint32_t address, TextureFormat format, int width, int height, unsigned levels = 1);

    // For a texture that pending copies cover only in part (New Super Mario Bros. Wii draws its moving
    // blocks into a big one): whether they can be drawn over the texture its bytes in MEM1 make, as
    // they are without the copies, instead of being written there. Then overlay() does, given that
    // one and a number that no other content of it has had. The handle is as texture()'s.
    [[nodiscard]] bool can_overlay(std::uint32_t address, TextureFormat format, int width, int height);
    TextureHandle overlay(std::uint32_t address, TextureFormat format, int width, int height, TextureHandle base, std::uint64_t version);

    // The picture of `height` rows of `width` pixels at `address`, if it is exactly the start of
    // a pending XFB copy whose bytes nobody has changed; an empty one otherwise.
    SharedPicture show(std::uint32_t address, std::uint32_t stride, int width, int height);

    // Writes everything pending and removes every protection.
    void resolve_all();
    void check();
    [[nodiscard]] const Counters& counters() const { return counters_; }

    // For the fault handler, which runs on the faulting thread. After Step it must run one
    // instruction and call end_step(). `bytes` is the width of the access at `address`, 0 if it is
    // not known. After ByHand, only given if `by_hand`, it does the access itself, at unprotected().
    enum class Fault { NotOurs, Retry, Step, ByHand };
    Fault on_fault(std::uintptr_t address, std::size_t bytes = 0, bool by_hand = false) noexcept;
    [[nodiscard]] std::uint8_t* unprotected(std::uintptr_t address) const {
        return raw_.data() + (address - reinterpret_cast<std::uintptr_t>(mem1_.data()));
    }
    void end_step() noexcept;

private:
    struct Pending {
        std::uint32_t ticket = 0;
        std::uint64_t serial = 0;
        bool xfb = false;
        EfbCopyFormat format{};
        std::uint32_t dest = 0, stride = 0, row_bytes = 0, rows = 0;
        int width = 0, height = 0;    // of the backend's image, in 32-bit values
        float y_scale = 1;            // XFB
        TextureHandle texture{};
        TextureFormat texture_format{};
        int texture_width = 0, texture_height = 0;
        int fields = 0;
        bool loose = false;
        // MEM1 as the copy was made, before the first and after the last protected page; all of it
        // in `head` for a loose one.
        std::vector<std::uint8_t> head, tail;

        [[nodiscard]] std::size_t bytes() const { return std::size_t{rows - 1} * stride + row_bytes; }
        [[nodiscard]] std::size_t end() const { return dest + bytes(); }
        [[nodiscard]] bool contiguous() const { return stride == row_bytes || rows == 1; }
        [[nodiscard]] bool same_place(const Pending& o) const {
            return dest == o.dest && stride == o.stride && row_bytes == o.row_bytes && rows == o.rows;
        }
        // All of `o`'s bytes are this one's too.
        [[nodiscard]] bool covers(const Pending& o) const { return contiguous() && dest <= o.dest && o.end() <= end(); }
        // They have a byte in common.
        [[nodiscard]] bool overlaps(const Pending& o) const;
    };
    // A texture made of several copies, for as long as all of them are pending.
    struct Composed {
        std::uint32_t address = 0;
        TextureFormat format{};
        int width = 0, height = 0;
        unsigned levels = 0;
        std::vector<std::uint64_t> serials;
        TextureHandle texture{};
        std::uint64_t base = 0;  // overlay()'s version
    };
    // Written to MEM1, where these bytes were.
    struct Kept {
        Pending copy;
        std::vector<std::uint8_t> bytes;
    };
    [[nodiscard]] bool still_there(const Kept& k) const;
    void keep(Pending& p, bool exact);
    // Forgets the pending copies selected by `which` without writing them.
    template <typename Which> void discard(Which which);
    void forget_kept(const Pending& under);
    // Runs `write`, which writes `p`, and has the edges of the copies on it follow.
    template <typename Write> void write_under(const Pending& p, std::span<Pending> others, Write write);
    TextureHandle compose(std::uint32_t address, TextureFormat format, int width, int height, unsigned levels);
    // The copies in a texture and where each goes, the oldest first. False if one does not fit.
    struct Gathered {
        std::vector<Backend::CopyPart> parts;
        std::vector<std::uint64_t> serials;
        EfbCopyFormat copied{};
        std::size_t covered = 0, size = 0;
    };
    bool gather(std::uint32_t address, TextureFormat format, int width, int height, unsigned levels, bool with_kept, Gathered& out) const;
    TextureHandle composed(const Gathered& g, std::uint32_t address, TextureFormat format, int width, int height, unsigned levels,
                           TextureHandle base, std::uint64_t version);
    struct Pages {
        std::size_t first, last;  // inclusive, from base_
    };

    [[nodiscard]] bool guardable(const Pending& p) const;
    [[nodiscard]] Pages pages_of(std::size_t at, std::size_t bytes) const;
    // The pages to protect: those wholly inside, or all of them if there is none. None (last is
    // before first) for a loose copy.
    [[nodiscard]] Pages guarded(const Pending& p) const;
    [[nodiscard]] bool has_own_page(const Pending& p) const;
    [[nodiscard]] bool on_busy_page(const Pending& p);
    void note_busy(std::size_t page);
    // Stops protecting the small copies on the page.
    void loosen(std::size_t page);
    // The guest has written nothing over a loose copy.
    [[nodiscard]] bool untouched(const Pending& p) const;
    void open(const Pending& p) const;   // every page the copy touches
    void close(const Pending& p) const;  // those some pending copy protects
    void save_edges(Pending& p) const;
    void add(Pending p);
    void protect(Pages pages, bool accessible) const;
    // Resolves the pending copies selected by `which` (called with each).
    template <typename Which> void resolve(Which which);
    void render(const Pending& p, std::span<std::uint8_t> out, std::uint32_t at);
    bool write(Pending& p);  // whether all its bytes are in MEM1: the guest had changed none
    void write_edges(Pending& p);
    [[nodiscard]] bool reused(const Pending& p) const;
    void update_edges(Pending& p);  // from bytes_, the whole copy
    void resolve_fetched();

    std::recursive_mutex mutex_;  // of every public call but the constant ones
    Backend& backend_;
    std::span<std::uint8_t> mem1_;
    std::span<std::uint8_t> raw_;  // where this reads and writes: the alias, or mem1_
    const bool aliased_;           // raw_ can be used without opening pages
    std::uintptr_t base_ = 0;             // mem1_'s first host page
    std::vector<std::uint8_t> page_refs_;  // pending copies per host page
    std::vector<std::uint8_t> page_steps_;  // steps since a copy last covered the page
    // How many copies have had many accesses beside them on a page, and whether the guest has used
    // the copied bytes. It is learnt again after a while without copies there.
    struct Busy {
        std::uint8_t times = 0;
        bool touched = false;
        std::uint32_t field = 0;
    };
    std::vector<Busy> page_busy_;
    bool late_ = false;
    std::uint32_t field_ = 0;
    std::vector<std::size_t> open_pages_;   // during a step
    std::vector<Pending> pending_;
    std::vector<std::uint32_t> retired_;
    std::vector<Composed> composed_;
    std::vector<Kept> kept_;  // oldest first
    std::vector<std::uint32_t> image_;
    std::vector<std::uint8_t> bytes_;
    std::exception_ptr failure_;
    Counters counters_;
};

}  // namespace ezy::gc::gx
