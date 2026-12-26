#include "gc/disc.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include <chrono>
#include <iostream>
#include <system_error>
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
    if (be32(h, 0x1C) != kMagic) return reject("no GameCube magic 0xC2339F3D at 0x1C (not a GCM image)");
    disc->dol_offset_ = be32(h, 0x420);
    disc->fst_offset_ = be32(h, 0x424);
    disc->fst_size_ = be32(h, 0x428);
    disc->fst_max_size_ = be32(h, 0x42C);
    if (!fits(disc->dol_offset_, Dol::kHeaderSize, size)) return reject("the DOL header is outside the file");
    if (!fits(disc->fst_offset_, disc->fst_size_, size)) return reject("the FST is outside the file");
    return disc;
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
    if (!GlobalMemoryStatusEx(&memory) || memory.ullAvailPhys < size_ + kLeftFree) return;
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
    file_.seekg(static_cast<std::streamoff>(offset));
    file_.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
    if (!file_) {
        file_.clear();
        return false;
    }
    return true;
}

std::string Disc::game_id() const { return std::string(header_.begin(), header_.begin() + 6); }

}  // namespace ezy::gc
