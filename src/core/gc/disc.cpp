#include "gc/disc.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include <algorithm>
#include <chrono>
#include <iostream>
#include <system_error>
#include <utility>
#include <vector>

#include "gc/dol.hpp"

namespace ezy::gc {

namespace {

std::uint32_t be32(std::span<const std::uint8_t> bytes, std::size_t at) {
    return (static_cast<std::uint32_t>(bytes[at]) << 24) | (static_cast<std::uint32_t>(bytes[at + 1]) << 16) |
           (static_cast<std::uint32_t>(bytes[at + 2]) << 8) | bytes[at + 3];
}

bool fits(std::uint64_t offset, std::uint64_t length, std::uint64_t size) {
    return offset <= size && length <= size - offset;
}

}  // namespace

std::unique_ptr<Disc> Disc::open(const std::filesystem::path& path) {
    const auto reject = [&path](const std::string& why) {
        std::cerr << "GameCube disc " << path.string() << ": " << why << "\n";
        return std::unique_ptr<Disc>{};
    };
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec) return reject("cannot read the file (" + ec.message() + ")");
    if (size < kHeaderSize) return reject("too short for a disc header");

    std::unique_ptr<Disc> disc(new Disc());
    disc->file_.open(path, std::ios::binary);
    if (!disc->file_) return reject("cannot open the file");
    disc->size_ = size;
    disc->path_ = path;
    if (!disc->read(0, disc->header_)) return reject("cannot read the header");

    const std::span<const std::uint8_t> h = disc->header_;
    if (be32(h, 0x18) == kWiiMagic) {
        if (const auto wrong = disc->open_partition(); !wrong.empty()) return reject(wrong);
    } else if (be32(h, 0x1C) != kMagic) {
        return reject("no GameCube magic 0xC2339F3D at 0x1C (not a GCM image)");
    }
    const unsigned shift = disc->wii_ ? 2 : 0;
    disc->dol_offset_ = std::uint64_t{be32(h, 0x420)} << shift;
    disc->fst_offset_ = std::uint64_t{be32(h, 0x424)} << shift;
    disc->fst_size_ = be32(h, 0x428) << shift;
    disc->fst_max_size_ = be32(h, 0x42C) << shift;
    if (!fits(disc->dol_offset_, Dol::kHeaderSize, disc->size_)) return reject("the DOL header is outside the file");
    if (!fits(disc->fst_offset_, disc->fst_size_, disc->size_)) return reject("the FST is outside the file");
    return disc;
}

std::string Disc::open_partition() {
    constexpr std::uint64_t kTables = 0x40000;
    constexpr std::uint32_t kPartitionHeader = 0x2C0, kTicketSize = 0x2A4, kMostTmd = 0x49E4, kMostPartitions = 256;
    if (!header_[0x60] || !header_[0x61]) return "this Wii image is encrypted, which is not supported: only decrypted ones (NKit) are";
    std::array<std::uint8_t, 32> groups{};
    if (!read(kTables, groups)) return "no partition table";
    for (std::size_t g = 0; g < 4 && !partition_; ++g) {
        const std::uint32_t count = be32(groups, g * 8);
        const std::uint64_t table = std::uint64_t{be32(groups, g * 8 + 4)} << 2;
        for (std::uint32_t i = 0; i < std::min(count, kMostPartitions); ++i) {
            std::array<std::uint8_t, 8> entry{};
            if (!read(table + i * 8, entry)) return "the partition table runs past the end";
            if (be32(entry, 4) != 0) continue;  // an update, or a channel to install
            partition_ = std::uint64_t{be32(entry, 0)} << 2;
            break;
        }
    }
    std::array<std::uint8_t, kPartitionHeader> h{};
    if (!partition_ || !read(partition_, h)) return "no game partition";
    ticket_.assign(h.begin(), h.begin() + kTicketSize);
    const std::uint32_t tmd_size = be32(h, 0x2A4);
    if (tmd_size < 0x1E4 || tmd_size > kMostTmd) return "bad title metadata size";
    tmd_.resize(tmd_size);
    if (!read(partition_ + (std::uint64_t{be32(h, 0x2A8)} << 2), tmd_)) return "cannot read the title metadata";
    const std::uint64_t data = partition_ + (std::uint64_t{be32(h, 0x2B8)} << 2);
    if (data >= size_) return "the partition's data is outside the file";
    // A disc cut to what it has: the size in the header can be more than what there is.
    size_ = std::min(size_ - data, std::uint64_t{be32(h, 0x2BC)} << 2);
    data_ = data;
    wii_ = true;
    if (!read(0, header_) || be32(header_, 0x18) != kWiiMagic) return "the game partition has no disc header";
    return {};
}

Disc::~Disc() {
    stop_warming_ = true;
    {
        const std::lock_guard lock(mutex_);
        stop_ = true;
    }
    changed_.notify_all();
    if (reader_.joinable()) reader_.join();
    if (warmer_.joinable()) warmer_.join();
}

bool Disc::read(std::uint64_t offset, std::span<std::uint8_t> out) {
    if (!fits(offset, out.size(), size_)) return false;
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this] { return state_ != ReadState::Asked; });
    return read_file(offset, out);
}

bool Disc::read_raw(std::uint64_t offset, std::span<std::uint8_t> out) {
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this] { return state_ != ReadState::Asked; });
    const auto base = std::exchange(data_, 0);
    const bool ok = read_file(offset, out);
    data_ = base;
    return ok;
}

bool Disc::begin_read(std::uint64_t offset, std::span<std::uint8_t> out) {
    if (!fits(offset, out.size(), size_)) return false;
    if (!reader_.joinable()) reader_ = std::thread([this] { serve(); });
    {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [this] { return state_ != ReadState::Asked; });
        read_offset_ = offset;
        read_out_ = out;
        state_ = ReadState::Asked;
    }
    changed_.notify_all();
    return true;
}

bool Disc::end_read() {
    std::unique_lock lock(mutex_);
    if (state_ == ReadState::Asked) {
        const auto start = std::chrono::steady_clock::now();
        changed_.wait(lock, [this] { return state_ == ReadState::Done; });
        waited_ns_ += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    }
    const bool ok = state_ == ReadState::Done && read_ok_;
    state_ = ReadState::None;
    return ok;
}

void Disc::serve() {
    std::unique_lock lock(mutex_);
    for (;;) {
        changed_.wait(lock, [this] { return stop_ || state_ == ReadState::Asked; });
        // One that was asked for is finished first: its buffer may go once the disc has.
        if (state_ != ReadState::Asked) return;
        lock.unlock();
        const bool ok = read_file(read_offset_, read_out_);
        lock.lock();
        read_ok_ = ok;
        state_ = ReadState::Done;
        changed_.notify_all();
    }
}

void Disc::warm() {
#ifdef _WIN32
    if (warmer_.joinable()) return;
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof memory;
    constexpr std::uint64_t kLeftFree = 2ull << 30;
    if (!GlobalMemoryStatusEx(&memory) || memory.ullAvailPhys < data_ + size_ + kLeftFree) return;
    warmer_ = std::thread([this] {
        // The disk too serves what this thread asks for after everybody else.
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
        std::ifstream file(path_, std::ios::binary);
        std::vector<char> piece(256 * 1024);
        while (!stop_warming_ && file.read(piece.data(), static_cast<std::streamsize>(piece.size()))) {
        }
    });
#endif
}

bool Disc::read_file(std::uint64_t offset, std::span<std::uint8_t> out) {
    file_.clear();
    file_.seekg(static_cast<std::streamoff>(data_ + offset));
    file_.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
    if (!file_) {
        file_.clear();
        return false;
    }
    return true;
}

std::string Disc::game_id() const { return std::string(header_.begin(), header_.begin() + 6); }

}  // namespace ezy::gc
