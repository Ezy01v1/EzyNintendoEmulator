#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <queue>
#include <string>
#include <vector>

#include "gc/omissions.hpp"
#include "gc/wii/guest.hpp"

namespace ezy::gc {
class Disc;
class Scheduler;
}

namespace ezy::gc::wii {

class Bluetooth;
class Hollywood;
class Ios;
class Nand;

// A request of the game, 64 bytes in its memory: the command (open 1, close 2, read 3, write 4,
// seek 5, ioctl 6, ioctlv 7), its result at 4, the descriptor at 8 and the arguments from 0xC.
struct Request {
    struct Vector {
        std::uint32_t at = 0, size = 0;
    };
    std::uint32_t at = 0;
    std::uint32_t command = 0;
    std::uint32_t number = 0;   // of an ioctl or an ioctlv
    Vector in, out;             // of an ioctl; `out` is also the buffer of a read or a write
    std::vector<Vector> ins, outs;  // of an ioctlv
    std::int32_t offset = 0;    // of a seek, and from where
    std::uint32_t whence = 0;
};

// The results of IOS itself.
inline constexpr std::int32_t kOk = 0, kAccess = -1, kInvalid = -4, kNotFound = -6;

// An open file or device. A result that is empty comes later, with Ios::answer().
class Device {
public:
    using Result = std::optional<std::int32_t>;
    virtual ~Device() = default;
    virtual void close() {}
    virtual Result read(const Request&) { return kInvalid; }
    virtual Result write(const Request&) { return kInvalid; }
    virtual Result seek(const Request&) { return kInvalid; }
    virtual Result ioctl(const Request&) { return kInvalid; }
    virtual Result ioctlv(const Request&) { return kInvalid; }
};

// The Wii's system software, which runs on a processor of its own and does for the game what has to
// do with devices, here in C++ (WiiBrew, "IOS" and the page of each device; Dolphin's Core/IOS; read
// on 2026-12-26). The game sends requests through Hollywood, and an interrupt says when each has been
// taken and answered. What takes time on the console takes it here too: see at().
class Ios {
public:
    Ios(Scheduler& scheduler, Hollywood& hollywood, std::span<std::uint8_t> ram, Disc& disc);
    ~Ios();
    Ios(const Ios&) = delete;
    Ios& operator=(const Ios&) = delete;

    void set_mem1_writes(Mem1Writes writes) { guest_.set_writes(writes); }
    void set_omissions(Omissions* omissions) { omissions_ = omissions; }
    // Where the console's flash memory is kept, as a folder with its files. What a console brings
    // is made there if it is missing. Without one no file can be opened. `wide`: the console is set
    // for a 16:9 screen. Before the game runs.
    void set_folder(const std::filesystem::path& folder, bool wide = false);

    // Handles EventType::Ios.
    void on_event();
    // `work` in `cycles` of the scheduler.
    void in(std::uint64_t cycles, std::function<void()> work);
    void answer(std::uint32_t request, std::int32_t result);

    [[nodiscard]] Guest& guest() { return guest_; }
    [[nodiscard]] Disc& disc() { return disc_; }
    [[nodiscard]] Nand* nand() { return nand_.get(); }
    [[nodiscard]] Bluetooth& bluetooth() { return *bluetooth_; }
    [[nodiscard]] std::uint64_t title() const { return title_; }
    [[nodiscard]] std::uint64_t reads() const { return reads_; }
    void count_read() { ++reads_; }
    // Says once that something was asked for that is not modeled.
    void note(const std::string& what);

    static constexpr std::uint64_t kMicrosecond = 486;

private:
    void take(std::uint32_t address);
    // Gives the game the next acknowledgement or answer, if it is ready for one.
    void deliver();
    void run(std::uint32_t address);
    Device::Result dispatch(const Request& request, std::uint32_t descriptor);
    Device::Result open(const std::string& path, std::uint32_t mode);

    Scheduler& scheduler_;
    Hollywood& hollywood_;
    Guest guest_;
    Disc& disc_;
    Omissions* omissions_ = nullptr;
    std::uint64_t title_ = 0;
    std::uint64_t reads_ = 0;

    std::queue<std::uint32_t> requests_, answers_;
    std::multimap<std::uint64_t, std::function<void()>> work_;  // by when it is due
    std::unique_ptr<Nand> nand_;
    std::unique_ptr<Bluetooth> bluetooth_;
    std::shared_ptr<Device> di_, es_, stm_, stm_hook_, network_;
    std::vector<std::shared_ptr<Device>> open_;  // by descriptor
};

}  // namespace ezy::gc::wii
