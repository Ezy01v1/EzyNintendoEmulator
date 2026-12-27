#include "gc/disc.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include <algorithm>
#include <chrono>
#include <iostream>
#include <iterator>
#include <string>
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

// Of a Wii disc's data, and what is left of one without its hashes.
constexpr std::uint64_t kCluster = 0x8000, kClusterData = 0x7C00;

bool fits(std::uint64_t offset, std::uint64_t length, std::uint64_t size) {
    return offset <= size && length <= size - offset;
}

}  // namespace

std::unique_ptr<Disc> Disc::open(const std::filesystem::path& path, Lock* lock) {
    const auto reject = [&path](const std::string& why) {
        std::cerr << "Disc " << path.string() << ": " << why << "\n";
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
    if (const auto wrong = disc->open_blocks(); !wrong.empty()) return reject(wrong);
    if (!disc->read(0, disc->header_)) return reject("cannot read the header");

    const std::span<const std::uint8_t> h = disc->header_;
    if (be32(h, 0x18) == kWiiMagic) {
        const auto wrong = disc->open_partition();
        if (lock) *lock = disc->lock_;
        if (!wrong.empty()) return reject(wrong);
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
    const bool encrypted = !header_[0x61];
    if (encrypted != !header_[0x60]) return "its data is neither as on the disc nor in the clear";
    if (encrypted) {
        if (const auto wrong = unlock(); !wrong.empty()) return wrong;
        size_ = size_ / kCluster * kClusterData;
    }
    data_ = data;
    wii_ = true;
    if (!read(0, header_) || be32(header_, 0x18) != kWiiMagic) {
        if (!encrypted) return "the game partition has no disc header";
        lock_ = Lock::WrongKey;
        return "the common key is not the right one";
    }
    lock_ = Lock::None;
    return {};
}

std::string Disc::unlock() {
    lock_ = Lock::NoKey;
    std::string text;
    std::error_code ec;
    for (const auto& folder : {path_.parent_path(), path_.parent_path().parent_path()}) {
        std::ifstream file(folder / "common-key.bin", std::ios::binary);
        if (!file) continue;
        text.assign(std::istreambuf_iterator<char>(file), {});
        break;
    }
    if (text.empty()) return "it is encrypted, and there is no file common-key.bin with the console's key beside it";
    wii::Aes::Block common{};
    if (text.size() == common.size()) {
        std::ranges::transform(text, common.begin(), [](char c) { return static_cast<std::uint8_t>(c); });
    } else {
        std::size_t digits = 0;
        for (const char c : text) {
            const int value = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (value < 0) continue;
            if (digits < 32) common[digits / 2] = static_cast<std::uint8_t>(common[digits / 2] << 4 | value);
            ++digits;
        }
        if (digits != 32) return "common-key.bin does not have 16 bytes or 32 hexadecimal digits";
    }
    wii::Aes::Block key{}, iv{};
    std::copy_n(ticket_.begin() + 0x1BF, key.size(), key.begin());
    std::copy_n(ticket_.begin() + 0x1DC, 8, iv.begin());
    wii::Aes(common).decrypt(iv, key);
    key_.emplace(key);
    cluster_.resize(kClusterData);
    return {};
}

std::string Disc::open_blocks() {
    std::array<std::uint8_t, 16> h{};
    if (!read(0, h) || be32(h, 0) != 0x57424653) return {};  // "WBFS"
    constexpr std::uint64_t kLargest = 143432ull * 2 * 0x8000;
    const unsigned sector = h[8], shift = h[9];
    if (sector < 9 || sector > 16 || shift < 15 || shift > 28 || !h[12]) return "a WBFS file with no disc";
    const auto count = static_cast<std::size_t>((kLargest + (1ull << shift) - 1) >> shift);
    std::vector<std::uint8_t> table(count * 2);
    if (!read((1ull << sector) + 0x100, table)) return "a WBFS file cut short";
    blocks_.resize(count);
    for (std::size_t i = 0; i < count; ++i) blocks_[i] = static_cast<std::uint16_t>(table[2 * i] << 8 | table[2 * i + 1]);
    block_shift_ = shift;
    size_ = std::uint64_t{count} << shift;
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
    std::error_code ec;
    const std::uint64_t size = std::filesystem::file_size(path_, ec);
    if (ec) return;
    if (!GlobalMemoryStatusEx(&memory) || memory.ullAvailPhys < size + kLeftFree) return;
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

// `offset` is in the partition's data once it is known, before that in the image.
bool Disc::read_file(std::uint64_t offset, std::span<std::uint8_t> out) {
    if (!key_ || !wii_ || !data_) return read_image(data_ + offset, out);
    while (!out.empty()) {
        const auto number = offset / kClusterData, from = offset % kClusterData;
        if (number != cluster_number_) {
            cluster_number_ = ~0ull;
            std::array<std::uint8_t, 0x400> hashes;
            const auto at = data_ + number * kCluster;
            if (!read_image(at, hashes) || !read_image(at + hashes.size(), cluster_)) return false;
            wii::Aes::Block iv;
            std::copy_n(hashes.begin() + 0x3D0, iv.size(), iv.begin());
            key_->decrypt(iv, cluster_);
            cluster_number_ = number;
        }
        const auto count = std::min<std::size_t>(out.size(), kClusterData - from);
        std::copy_n(cluster_.begin() + static_cast<std::ptrdiff_t>(from), count, out.begin());
        out = out.subspan(count);
        offset += count;
    }
    return true;
}

bool Disc::read_image(std::uint64_t offset, std::span<std::uint8_t> out) {
    while (!blocks_.empty() && !out.empty()) {
        const auto number = offset >> block_shift_, from = offset & ((1ull << block_shift_) - 1);
        const auto count = std::min<std::uint64_t>(out.size(), (1ull << block_shift_) - from);
        const auto part = out.first(static_cast<std::size_t>(count));
        if (number >= blocks_.size()) return false;
        if (!blocks_[number]) {
            std::ranges::fill(part, std::uint8_t{0});
        } else {
            file_.clear();
            file_.seekg(static_cast<std::streamoff>((std::uint64_t{blocks_[number]} << block_shift_) + from));
            if (!file_.read(reinterpret_cast<char*>(part.data()), static_cast<std::streamsize>(part.size()))) return false;
        }
        out = out.subspan(part.size());
        offset += count;
    }
    if (out.empty()) return true;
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
