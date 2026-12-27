#include "gc/wii/ios.hpp"

#include <array>
#include <cstdio>
#include <iostream>
#include <utility>

#include "gc/disc.hpp"
#include "gc/scheduler.hpp"
#include "gc/wii/bluetooth.hpp"
#include "gc/wii/hollywood.hpp"
#include "gc/wii/nand.hpp"

namespace ezy::gc::wii {

namespace {

constexpr std::uint32_t kOpen = 1, kClose = 2, kRead = 3, kWrite = 4, kSeek = 5, kIoctl = 6, kIoctlv = 7, kAnswered = 8;
constexpr std::size_t kMostOpen = 32;

std::string hex(std::uint32_t value) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%X", value);
    return b;
}

// /dev/di: the disc drive. The input of an ioctl is 0x20 bytes: the command, then its words. The
// result 1 is success, 2 an error of the drive, 0x20 a buffer that is too small, 0x80 a bad argument.
class DiscDrive final : public Device {
public:
    explicit DiscDrive(Ios& ios) : ios_(ios) {}
    ~DiscDrive() override {
        if (!waiting_.empty()) (void)ios_.disc().end_read();  // it writes to data_
    }

    Result ioctl(const Request& r) override {
        Guest& guest = ios_.guest();
        const auto word = [&](std::uint32_t n) { return guest.read32(r.in.at + 4 * n); };
        const auto answer = [&](std::uint32_t value) {
            if (r.out.size < 4) return kSmall;
            guest.write32(r.out.at, value);
            return kDone;
        };
        switch (r.number) {
            case 0x12: {  // Inquiry, as Di
                if (r.out.size < 0x20) return kSmall;
                guest.fill(r.out.at, 0x20, 0);
                guest.write32(r.out.at, 0x00000002);
                guest.write32(r.out.at + 4, 0x20060526);
                guest.write32(r.out.at + 8, 0x41000000);
                return kDone;
            }
            case 0x70:  // the disc's identity
                if (r.out.size < 0x20) return kSmall;
                guest.write(r.out.at, ios_.disc().header().first(0x20));
                return kDone;
            case 0x71: return begin(r, word(1), std::uint64_t{word(2)} << 2);
            case 0x8D: {  // without decrypting: from the start of the image
                const auto size = word(1);
                if (size > r.out.size || size > 0x100000) return kSmall;
                std::vector<std::uint8_t> data(size);
                error_ = 0;
                if (!ios_.disc().read_raw(std::uint64_t{word(2)} << 2, data)) {
                    // What a game looks for past the end of a disc, to tell a copy: this error.
                    error_ = 0x00052100;
                    return kDriveError;
                }
                guest.write(r.out.at, data);
                return kDone;
            }
            case 0x79: return 4;  // closed
            case 0x7A: return answer(0);
            case 0x83: case 0x84: case 0x95: case 0x96: return answer(0);
            case 0x88: return answer(2);  // there is a disc
            case 0xE0: return answer(std::exchange(error_, 0));
            case 0xD1: case 0xD2: case 0xD9: case 0xDB: case 0xDC: case 0xE3: case 0xE4: return answer(0);
            case 0xDA:  // the burst cutting area
                if (r.out.size < 0x40) return kSmall;
                guest.fill(r.out.at, 0x40, 0);
                guest.write8(r.out.at + 0x33, 1);
                return kDone;
            // Of DVD video and of development drives. Games try the last to tell a real drive, which says so.
            case 0x80: case 0x81: case 0x82: case 0xA4: case 0xD0:
                error_ = 0x00052000;
                return kDriveError;
            case 0x7E: case 0x85: case 0x86: case 0x87: case 0x89: case 0x8A: case 0x8C: case 0xAB: case 0xDD:
            case 0xE1: case 0xE2: return kDone;
            default: ios_.note("/dev/di, command " + hex(r.number)); return kBadArgument;
        }
    }

    Result ioctlv(const Request& r) override {
        if (r.number != 0x8B) {
            ios_.note("/dev/di, vectors, command " + hex(r.number));
            return kBadArgument;
        }
        // Opens a partition: the game's is the only one here.
        const auto tmd = ios_.disc().tmd();
        if (!r.outs.empty() && r.outs[0].size >= tmd.size()) ios_.guest().write(r.outs[0].at, tmd);
        if (r.outs.size() > 1) ios_.guest().write32(r.outs[1].at, 0);
        return kDone;
    }

private:
    static constexpr std::int32_t kDone = 1, kDriveError = 2, kSmall = 0x20, kBadArgument = 0x80;
    struct Read {
        std::uint32_t request, to, size;
        std::uint64_t from;
    };

    Result begin(const Request& r, std::uint32_t size, std::uint64_t from) {
        if (size > r.out.size || (size & 31)) return kSmall;
        if (!size) return kDone;
        waiting_.push_back({r.at, r.out.at, size, from});
        if (waiting_.size() == 1) start();
        return {};
    }
    void start() {
        const auto& read = waiting_.front();
        ios_.count_read();
        data_.assign(read.size, 0);
        good_ = ios_.disc().begin_read(read.from, data_);
        // Some 8 MB/s, and the head's way there if it was not following.
        const bool follows = read.from == next_;
        next_ = read.from + read.size;
        ios_.in((follows ? 300 : 5000) * Ios::kMicrosecond + std::uint64_t{read.size} * 486 / 8, [this] { finish(); });
    }
    void finish() {
        const auto read = waiting_.front();
        good_ = good_ && ios_.disc().end_read();
        if (good_) ios_.guest().write(read.to, data_);
        else error_ = 0x00052100;
        waiting_.erase(waiting_.begin());
        ios_.answer(read.request, good_ ? kDone : kDriveError);
        if (!waiting_.empty()) start();
    }

    Ios& ios_;
    std::vector<Read> waiting_;
    std::vector<std::uint8_t> data_;
    std::uint64_t next_ = ~0ull;
    std::uint32_t error_ = 0;
    bool good_ = false;
};

// /dev/es: titles and their rights. Only what a game asks about itself.
class Titles final : public Device {
public:
    explicit Titles(Ios& ios) : ios_(ios) {}

    Result ioctlv(const Request& r) override {
        Guest& guest = ios_.guest();
        const auto tmd = ios_.disc().tmd();
        const auto ticket = ios_.disc().ticket();
        constexpr std::int32_t kBad = -1017;
        const auto out = [&](std::size_t n, std::uint32_t size) { return n < r.outs.size() && r.outs[n].size >= size; };
        const bool own = !r.ins.empty() && r.ins[0].size == 8 && guest.read64(r.ins[0].at) == ios_.title();
        const auto count = [&](std::uint32_t value) {
            if (!out(0, 4)) return kBad;
            guest.write32(r.outs[0].at, value);
            return kOk;
        };
        // What the SDK keeps of a ticket: its version, then from the ticket's identity on.
        const auto view = [&](std::uint32_t at) {
            guest.fill(at, 0xD8, 0);
            guest.write(at + 4, ticket.subspan(0x1D0, 0xD4));
        };
        const std::uint32_t contents = std::uint32_t{tmd[0x1DE]} << 8 | tmd[0x1DF];
        const std::uint32_t tmd_view = 0x5C + contents * 0x10;
        switch (r.number) {
            case 0x07: return count(0x0403AC68);  // the console's number
            case 0x0C: case 0x0E: return count(1);
            case 0x0D: case 0x0F:
                if (!out(0, 8)) return kBad;
                guest.write64(r.outs[0].at, ios_.title());
                return kOk;
            case 0x12: return count(own ? 1 : 0);
            case 0x13:
                if (!own || !out(0, 0xD8)) return kBad;
                view(r.outs[0].at);
                return kOk;
            case 0x14: return own ? count(tmd_view) : kNoTitle;
            case 0x15: {
                if (!own) return kNoTitle;
                if (!out(0, tmd_view)) return kBad;
                const auto to = r.outs[0].at;
                guest.fill(to, tmd_view, 0);
                guest.write(to, tmd.subspan(0x180, 1));          // the version
                guest.write(to + 4, tmd.subspan(0x184, 0x16));   // IOS, title, type, group
                guest.write(to + 0x58, tmd.subspan(0x1DC, 4));   // version, contents
                for (std::uint32_t i = 0; i < contents; ++i)
                    if (0x1E4 + 36 * (i + 1) <= tmd.size()) guest.write(to + 0x5C + 0x10 * i, tmd.subspan(0x1E4 + 36 * i, 0x10));
                return kOk;
            }
            case 0x16: return r.outs.size() > 1 ? (guest.write32(r.outs[1].at, 0), kOk) : kBad;  // no limits
            case 0x1B: 
                if (!out(0, 0xD8)) return kBad;
                view(r.outs[0].at);
                return kOk;
            case 0x1D: {
                if (r.ins.empty() || !out(0, 30)) return kBad;
                const auto title = guest.read64(r.ins[0].at);
                char path[32];
                std::snprintf(path, sizeof path, "/title/%08x/%08x/data", static_cast<unsigned>(title >> 32), static_cast<unsigned>(title));
                guest.write(r.outs[0].at, std::span(reinterpret_cast<const std::uint8_t*>(path), 30));
                return kOk;
            }
            case 0x20:
                if (!out(0, 8)) return kBad;
                guest.write64(r.outs[0].at, ios_.title());
                return kOk;
            case 0x21: return kOk;
            case 0x34: return own ? count(static_cast<std::uint32_t>(tmd.size())) : kNoTitle;
            case 0x35:
                if (!own) return kNoTitle;
                if (!out(0, static_cast<std::uint32_t>(tmd.size()))) return kBad;
                guest.write(r.outs[0].at, tmd);
                return kOk;
            case 0x39: return count(static_cast<std::uint32_t>(tmd.size()));
            case 0x3A:
                if (!out(0, static_cast<std::uint32_t>(tmd.size()))) return kBad;
                guest.write(r.outs[0].at, tmd);
                return kOk;
            default: ios_.note("/dev/es, command " + hex(r.number)); return kBad;
        }
    }

private:
    static constexpr std::int32_t kNoTitle = -106;
    Ios& ios_;
};

// /dev/stm/eventhook: answers when somebody presses the console's power or reset button. Nobody does.
class ButtonHook final : public Device {
public:
    explicit ButtonHook(Ios& ios) : ios_(ios) {}
    Result ioctl(const Request& r) override {
        if (r.number != 0x1000 || waiting_) return kInvalid;
        waiting_ = r.at;
        return {};
    }
    void release() {
        if (waiting_) ios_.answer(std::exchange(waiting_, 0), kOk);
    }

private:
    Ios& ios_;
    std::uint32_t waiting_ = 0;
};

// /dev/stm/immediate: the console's state, its lights and its power.
class Power final : public Device {
public:
    Power(Ios& ios, ButtonHook& hook) : ios_(ios), hook_(hook) {}
    Result ioctl(const Request& r) override {
        if (r.out.size) ios_.guest().fill(r.out.at, r.out.size, 0);
        if (r.number == 0x3002) hook_.release();
        if (r.number == 0x2001 || r.number == 0x2003 || r.number == 0x2004) ios_.note("the game turned the console off or restarted it");
        return kOk;
    }

private:
    Ios& ios_;
    ButtonHook& hook_;
};

// /dev/net/kd: WiiConnect24, which a game only sets up to go on without it.
class Network final : public Device {
public:
    explicit Network(Ios& ios) : ios_(ios) {}
    Result ioctl(const Request& r) override {
        if (r.out.size) ios_.guest().fill(r.out.at, r.out.size, 0);
        if (r.number == 0x0F && r.out.size >= 0x10) {  // its number: it had one already
            ios_.guest().write32(r.out.at, static_cast<std::uint32_t>(-35));
            ios_.guest().write64(r.out.at + 4, 0x0000123456789ABC);
            ios_.guest().write32(r.out.at + 0xC, 1);
        }
        return kOk;
    }

private:
    Ios& ios_;
};

}  // namespace

Ios::Ios(Scheduler& scheduler, Hollywood& hollywood, std::span<std::uint8_t> ram, Disc& disc)
    : scheduler_(scheduler), hollywood_(hollywood), guest_(ram), disc_(disc), bluetooth_(std::make_unique<Bluetooth>(*this)) {
    for (const auto byte : disc.tmd().subspan(0x18C, 8)) title_ = title_ << 8 | byte;
    hollywood_.set_sinks([this](std::uint32_t address) { take(address); }, [this] { in(0, [this] { deliver(); }); });
    di_ = std::make_shared<DiscDrive>(*this);
    es_ = std::make_shared<Titles>(*this);
    auto hook = std::make_shared<ButtonHook>(*this);
    stm_ = std::make_shared<Power>(*this, *hook);
    stm_hook_ = std::move(hook);
    network_ = std::make_shared<Network>(*this);
}

Ios::~Ios() = default;

void Ios::set_folder(const std::filesystem::path& folder, bool wide) {
    nand_ = std::make_unique<Nand>(*this, folder);
    nand_->set_wide(wide);
}

void Ios::note(const std::string& what) {
    if (omissions_) omissions_->add("IOS: " + what);
    else std::cerr << "Wii: IOS: " << what << '\n';
}

void Ios::in(std::uint64_t cycles, std::function<void()> work) {
    work_.emplace(scheduler_.now() + cycles, std::move(work));
    scheduler_.schedule(EventType::Ios, work_.begin()->first);
}

void Ios::on_event() {
    while (!work_.empty() && work_.begin()->first <= scheduler_.now()) {
        const auto work = std::move(work_.begin()->second);
        work_.erase(work_.begin());
        work();
    }
    if (!work_.empty()) scheduler_.schedule(EventType::Ios, work_.begin()->first);
}

void Ios::take(std::uint32_t address) {
    in(8 * kMicrosecond, [this, address] {
        requests_.push(address);
        deliver();
    });
}

void Ios::deliver() {
    if (!hollywood_.ready()) return;
    if (!requests_.empty()) {
        const auto address = requests_.front();
        requests_.pop();
        hollywood_.acknowledge(address);
        run(address);
    } else if (!answers_.empty()) {
        const auto address = answers_.front();
        answers_.pop();
        hollywood_.answer(address);
    }
}

void Ios::answer(std::uint32_t request, std::int32_t result) {
    const auto command = guest_.read32(request);
    guest_.write32(request + 4, static_cast<std::uint32_t>(result));
    guest_.write32(request + 8, command);
    guest_.write32(request, kAnswered);
    answers_.push(request);
    deliver();
}

void Ios::run(std::uint32_t address) {
    Request r;
    r.at = address;
    r.command = guest_.read32(address);
    const auto descriptor = guest_.read32(address + 8);
    const auto arg = [&](std::uint32_t n) { return guest_.read32(address + 0xC + 4 * n); };
    switch (r.command) {
        case kRead:
        case kWrite: r.out = {arg(0), arg(1)}; break;
        case kSeek:
            r.offset = static_cast<std::int32_t>(arg(0));
            r.whence = arg(1);
            break;
        case kIoctl:
            r.number = arg(0);
            r.in = {arg(1), arg(2)};
            r.out = {arg(3), arg(4)};
            break;
        case kIoctlv: {
            r.number = arg(0);
            const auto ins = std::min(arg(1), 32u), outs = std::min(arg(2), 32u), at = arg(3);
            for (std::uint32_t i = 0; i < ins + outs; ++i)
                (i < ins ? r.ins : r.outs).push_back({guest_.read32(at + 8 * i), guest_.read32(at + 8 * i + 4)});
            break;
        }
        default: break;
    }
    if (const auto result = dispatch(r, descriptor)) {
        in(100 * kMicrosecond, [this, address, value = *result] { answer(address, value); });
    }
}

Device::Result Ios::dispatch(const Request& r, std::uint32_t descriptor) {
    if (r.command == kOpen) return open(guest_.text(guest_.read32(r.at + 0xC), 64), guest_.read32(r.at + 0x10));
    if (descriptor >= open_.size() || !open_[descriptor]) return kInvalid;
    const auto device = open_[descriptor];
    switch (r.command) {
        case kClose:
            device->close();
            open_[descriptor].reset();
            return kOk;
        case kRead: return device->read(r);
        case kWrite: return device->write(r);
        case kSeek: return device->seek(r);
        case kIoctl: return device->ioctl(r);
        case kIoctlv: return device->ioctlv(r);
        default: return kInvalid;
    }
}

Device::Result Ios::open(const std::string& path, std::uint32_t mode) {
    std::shared_ptr<Device> device;
    if (path == "/dev/di") device = di_;
    else if (path == "/dev/es") device = es_;
    else if (path == "/dev/stm/immediate") device = stm_;
    else if (path == "/dev/stm/eventhook") device = stm_hook_;
    else if (path == "/dev/usb/oh1/57e/305") device = std::shared_ptr<Device>(bluetooth_.get(), [](Device*) {});
    else if (path == "/dev/net/kd/request" || path == "/dev/net/kd/time") device = network_;
    else if (path == "/dev/fs" && nand_) device = nand_->control();
    else if (path.starts_with("/dev/")) {
        note("no " + path);
        return kNotFound;
    } else if (nand_) {
        std::int32_t error = kNotFound;
        device = nand_->open(path, mode, error);
        if (!device) return error;
    }
    if (!device) return kNotFound;
    const auto free = std::ranges::find(open_, nullptr);
    if (free == open_.end() && open_.size() == kMostOpen) return -5;
    const auto number = static_cast<std::int32_t>(free - open_.begin());
    if (free == open_.end()) open_.push_back(std::move(device));
    else *free = std::move(device);
    return number;
}

}  // namespace ezy::gc::wii
