#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "gc/wii/aes.hpp"

namespace ezy::gc {

// A GameCube disc image in GCM layout (a plain .iso/.gcm, or an NKit ISO, which keeps the
// layout but drops the padding: design, "Disco"). Read by streaming from the file, never
// loaded whole. The header fields (YAGCD, "DVD"; Dolphin's DiscIO): game id at 0x000, the
// GameCube magic 0xC2339F3D at 0x01C, the DOL offset at 0x420, the FST offset, size and
// maximum size at 0x424/0x428/0x42C, BI2 (0x2000 bytes) at 0x440.
//
// Or a Wii disc (WiiBrew, "Wii disc"): magic 0x5D1C9EA3 at 0x018, and at 0x40000 the table of its
// partitions, each with a ticket, a title metadata (TMD) and data of its own. The game is the
// first partition of type 0; its data starts as a GameCube disc does, with every offset divided by
// four. Everything here but read_raw() is about that data. An image can have it in the clear and
// without its hashes (0x60 and 0x61 of the header, as NKit leaves them), or as on the disc: in
// clusters of 32 KiB, the first of them hashes, encrypted with the title's key, which is in the
// ticket encrypted with the key all consoles share. That one is not here: the user has to bring it,
// in a file "common-key.bin" (16 bytes, or 32 hexadecimal digits) beside the image or in the folder
// above. A WBFS file has the image in blocks, without the empty ones.
class Disc {
public:
    static constexpr std::uint32_t kMagic = 0xC2339F3D, kWiiMagic = 0x5D1C9EA3;
    static constexpr std::uint32_t kBi2Offset = 0x440;
    static constexpr std::uint32_t kBi2Size = 0x2000;
    // The header through BI2: what open() reads and checks.
    static constexpr std::uint32_t kHeaderSize = kBi2Offset + kBi2Size;

    // nullptr (with the reason on stderr) when the file cannot be read, is too short for the
    // header, lacks the magic, or has a DOL header or FST that falls outside the file. The
    // full-size check of a retail image (1,459,978,240 bytes) is deliberately not made, so
    // NKit images open. `lock`, if given, tells whether that is because the image is encrypted.
    enum class Lock : std::uint8_t { None, NoKey, WrongKey };
    static std::unique_ptr<Disc> open(const std::filesystem::path& path, Lock* lock = nullptr);

    // Reads out.size() bytes at `offset`. False (out unspecified) when the range does not fit
    // in the file or the read fails; the reader stays usable.
    bool read(std::uint64_t offset, std::span<std::uint8_t> out);

    // The same from the start of the image, not of the game's data.
    bool read_raw(std::uint64_t offset, std::span<std::uint8_t> out);

    // The same on a thread of its own, one read at a time: the console's drive takes milliseconds
    // too, and a hard disk that has to look for the data would stop the game for as long. False,
    // with nothing begun, when the range does not fit in the file. `out` must stay until end_read(),
    // which waits for the read and says whether it could be done.
    bool begin_read(std::uint64_t offset, std::span<std::uint8_t> out);
    bool end_read();
    // How long end_read() has had to wait, in all.
    [[nodiscard]] std::uint64_t waited_ns() const { return waited_ns_; }

    // Has the system read the whole file once, giving way to everything else, so that later reads
    // find it in memory. Only with plenty of free memory, which it does not keep: it stays the
    // system's file cache. Nothing outside Windows.
    void warm();

    ~Disc();

    [[nodiscard]] std::string game_id() const;  // 6 characters, e.g. "GM4E01"
    [[nodiscard]] std::uint64_t dol_offset() const { return dol_offset_; }
    [[nodiscard]] std::uint64_t fst_offset() const { return fst_offset_; }
    [[nodiscard]] std::uint32_t fst_size() const { return fst_size_; }
    [[nodiscard]] std::uint32_t fst_max_size() const { return fst_max_size_; }
    [[nodiscard]] std::uint64_t size() const { return size_; }
    [[nodiscard]] bool wii() const { return wii_; }
    // Of the game's partition on a Wii disc: where it is in the image, its ticket and its TMD.
    [[nodiscard]] std::uint64_t partition() const { return partition_; }
    [[nodiscard]] std::span<const std::uint8_t> ticket() const { return ticket_; }
    [[nodiscard]] std::span<const std::uint8_t> tmd() const { return tmd_; }
    // The header and BI2 (kHeaderSize bytes from offset 0), as read by open().
    [[nodiscard]] std::span<const std::uint8_t> header() const { return header_; }

private:
    Disc() = default;
    // Finds the game's partition; what is wrong with the image, or nothing.
    std::string open_partition();
    std::string open_blocks();  // of a WBFS file
    // The key of the partition's data, from its ticket.
    std::string unlock();
    bool read_image(std::uint64_t offset, std::span<std::uint8_t> out);  // of the disc as it is
    bool read_file(std::uint64_t offset, std::span<std::uint8_t> out);
    void serve();

    std::filesystem::path path_;
    std::ifstream file_;  // the reader's while a read is under way
    std::thread reader_, warmer_;
    std::atomic<bool> stop_warming_{false};
    std::mutex mutex_;
    std::condition_variable changed_;
    // Under the mutex.
    enum class ReadState { None, Asked, Done } state_ = ReadState::None;
    bool stop_ = false, read_ok_ = false;
    std::uint64_t read_offset_ = 0;
    std::span<std::uint8_t> read_out_;
    std::uint64_t waited_ns_ = 0;
    std::uint64_t size_ = 0;
    std::array<std::uint8_t, kHeaderSize> header_{};
    std::uint64_t dol_offset_ = 0, fst_offset_ = 0;
    std::uint32_t fst_size_ = 0, fst_max_size_ = 0;
    bool wii_ = false;
    std::uint64_t partition_ = 0, data_ = 0;  // data_: where offset 0 is in the file
    std::vector<std::uint8_t> ticket_, tmd_;
    Lock lock_ = Lock::None;
    std::optional<wii::Aes> key_;               // for encrypted data
    std::vector<std::uint8_t> cluster_;         // the last one read, in the clear
    std::uint64_t cluster_number_ = ~0ull;
    std::vector<std::uint16_t> blocks_;         // of a WBFS file: where each block of the disc is, 0 if nowhere
    unsigned block_shift_ = 0;
};

}  // namespace ezy::gc
