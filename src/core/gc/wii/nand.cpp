#include "gc/wii/nand.hpp"

#include <fstream>
#include <initializer_list>
#include <iostream>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "gc/disc.hpp"
#include "gc/wii/bluetooth.hpp"

namespace ezy::gc::wii {

namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kCluster = 0x4000;
constexpr std::uint32_t kClusters = 0x7EC0, kInodes = 0x17FF;  // what the whole memory has

class File final : public Device {
public:
    File(Ios& ios, const fs::path& path, std::uint32_t mode)
        : ios_(ios), writes_((mode & 2) != 0), file_(path, std::ios::binary | std::ios::in | (writes_ ? std::ios::out : std::ios::openmode{})) {
        file_.seekg(0, std::ios::end);
        size_ = file_ ? static_cast<std::uint32_t>(file_.tellg()) : 0;
    }
    [[nodiscard]] bool good() const { return file_.is_open(); }

    void close() override { file_.close(); }
    Result read(const Request& r) override {
        const auto count = std::min(r.out.size, size_ - std::min(at_, size_));
        std::vector<char> data(count);
        file_.clear();
        file_.seekg(at_);
        if (count && !file_.read(data.data(), count)) return Nand::kBadArgument;
        ios_.guest().write(r.out.at, std::span(reinterpret_cast<const std::uint8_t*>(data.data()), count));
        at_ += count;
        return static_cast<std::int32_t>(count);
    }
    Result write(const Request& r) override {
        if (!writes_) return -102;
        const auto data = ios_.guest().bytes(r.out.at, r.out.size);
        if (data.size() != r.out.size) return Nand::kBadArgument;
        file_.clear();
        file_.seekp(at_);
        file_.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        file_.flush();
        if (!file_) return -108;  // no space
        at_ += r.out.size;
        size_ = std::max(size_, at_);
        return static_cast<std::int32_t>(r.out.size);
    }
    Result seek(const Request& r) override {
        const std::int64_t from = r.whence == 0 ? 0 : r.whence == 1 ? at_ : size_;
        const std::int64_t to = from + r.offset;
        if (r.whence > 2 || to < 0 || to > size_) return Nand::kBadArgument;
        at_ = static_cast<std::uint32_t>(to);
        return static_cast<std::int32_t>(at_);
    }
    Result ioctl(const Request& r) override {
        if (r.number != 11 || r.out.size < 8) return kInvalid;
        ios_.guest().write32(r.out.at, size_);
        ios_.guest().write32(r.out.at + 4, at_);
        return kOk;
    }

private:
    Ios& ios_;
    bool writes_;
    std::fstream file_;
    std::uint32_t size_ = 0, at_ = 0;
};

class Control final : public Device {
public:
    Control(Ios& ios, const Nand& nand) : ios_(ios), nand_(nand) {}

    Result ioctl(const Request& r) override {
        Guest& guest = ios_.guest();
        std::error_code ec;
        // The arguments of what makes or changes something: owner (6 bytes), path (64), permissions, attribute.
        const auto path = [&](std::uint32_t at) { return nand_.host(guest.text(at, 64)); };
        switch (r.number) {
            case 2: {
                if (r.out.size < 0x1C) return Nand::kBadArgument;
                const std::array<std::uint32_t, 7> stats{kCluster, 0x5DEC, 0x1DD4, 0x10, 0x02F0, 0x146B, 0x0394};
                for (std::uint32_t i = 0; i < stats.size(); ++i) guest.write32(r.out.at + 4 * i, stats[i]);
                return kOk;
            }
            case 3:
            case 9: {
                const auto at = path(r.in.at + 6);
                if (at.empty()) return Nand::kBadArgument;
                if (fs::exists(at, ec)) return Nand::kExists;
                if (!fs::is_directory(at.parent_path(), ec)) return Nand::kMissing;
                if (r.number == 3) return fs::create_directory(at, ec) ? kOk : Nand::kBadArgument;
                return std::ofstream(at, std::ios::binary) ? kOk : Nand::kBadArgument;
            }
            case 5: return fs::exists(path(r.in.at + 6), ec) ? kOk : Nand::kMissing;
            case 6: {
                const auto at = path(r.in.at);
                if (at.empty() || r.out.size < 0x4A) return Nand::kBadArgument;
                if (!fs::exists(at, ec)) return Nand::kMissing;
                guest.fill(r.out.at, 0x4A, 0);
                guest.write32(r.out.at, 0x1000);
                const auto tmd = ios_.disc().tmd();
                guest.write(r.out.at + 4, tmd.subspan(0x198, 2));
                for (std::uint32_t i = 0; i < 3; ++i) guest.write8(r.out.at + 0x46 + i, 3);
                return kOk;
            }
            case 7: {
                const auto at = path(r.in.at);
                if (at.empty() || !fs::exists(at, ec)) return Nand::kMissing;
                return fs::remove_all(at, ec) != static_cast<std::uintmax_t>(-1) ? kOk : Nand::kBadArgument;
            }
            case 8: {
                const auto from = path(r.in.at), to = path(r.in.at + 64);
                if (from.empty() || to.empty()) return Nand::kBadArgument;
                if (!fs::exists(from, ec)) return Nand::kMissing;
                if (fs::is_directory(to, ec)) fs::remove_all(to, ec);
                fs::rename(from, to, ec);  // over the other file, if there is one
                return ec ? Nand::kBadArgument : kOk;
            }
            case 10: case 13: return kOk;
            default: ios_.note("/dev/fs, command " + std::to_string(r.number)); return kInvalid;
        }
    }

    Result ioctlv(const Request& r) override {
        Guest& guest = ios_.guest();
        std::error_code ec;
        if (r.ins.empty() || r.outs.empty()) return Nand::kBadArgument;
        const auto at = nand_.host(guest.text(r.ins[0].at, 64));
        if (at.empty()) return Nand::kBadArgument;
        if (!fs::exists(at, ec)) return Nand::kMissing;
        if (r.number == 4) {
            if (!fs::is_directory(at, ec)) return Nand::kBadArgument;
            const bool names = r.ins.size() > 1 && r.outs.size() > 1;
            const std::uint32_t most = names ? guest.read32(r.ins[1].at) : ~0u;
            std::uint32_t count = 0, to = r.outs[0].at;
            for (const auto& entry : fs::directory_iterator(at, ec)) {
                if (count == most) break;
                ++count;
                if (!names) continue;
                const auto name = entry.path().filename().string();
                guest.write(to, std::span(reinterpret_cast<const std::uint8_t*>(name.c_str()), name.size() + 1));
                to += static_cast<std::uint32_t>(name.size()) + 1;
            }
            guest.write32(r.outs[names ? 1 : 0].at, count);
            return kOk;
        }
        if (r.number == 12 && r.outs.size() > 1) {
            std::uint32_t clusters = 0, inodes = 1;
            const auto add = [&](const fs::directory_entry& e) {
                ++inodes;
                if (e.is_regular_file(ec)) clusters += static_cast<std::uint32_t>((e.file_size(ec) + kCluster - 1) / kCluster);
            };
            if (fs::is_directory(at, ec))
                for (const auto& entry : fs::recursive_directory_iterator(at, ec)) add(entry);
            guest.write32(r.outs[0].at, clusters);
            guest.write32(r.outs[1].at, inodes);
            return kOk;
        }
        ios_.note("/dev/fs, vectors, command " + std::to_string(r.number));
        return kInvalid;
    }

private:
    Ios& ios_;
    const Nand& nand_;
};

// SYSCONF: the settings of the system menu. "SCv0", how many, where each is, the end, and in the
// last four bytes "SCed". Each one: its type and the length of its name less one, the name, the data.
class Settings {
public:
    void number(std::string_view name, std::uint32_t value, unsigned bytes) {  // 1, 2 or 4
        begin(bytes == 1 ? 3 : bytes == 2 ? 4 : 5, name);
        for (unsigned i = bytes; i-- > 0;) entries_.back().push_back(static_cast<std::uint8_t>(value >> 8 * i));
    }
    void flag(std::string_view name, bool value) {
        begin(7, name);
        entries_.back().push_back(value);
    }
    void bytes(std::string_view name, const std::vector<std::uint8_t>& data, bool big) {
        begin(big ? 1 : 2, name);
        auto& entry = entries_.back();
        if (big) entry.push_back(static_cast<std::uint8_t>((data.size() - 1) >> 8));
        entry.push_back(static_cast<std::uint8_t>(data.size() - 1));
        entry.insert(entry.end(), data.begin(), data.end());
    }
    [[nodiscard]] std::vector<std::uint8_t> file() const {
        std::vector<std::uint8_t> out{'S', 'C', 'v', '0'};
        const auto put16 = [&](std::size_t value) {
            out.push_back(static_cast<std::uint8_t>(value >> 8));
            out.push_back(static_cast<std::uint8_t>(value));
        };
        put16(entries_.size());
        std::size_t at = 6 + 2 * (entries_.size() + 1);
        for (const auto& entry : entries_) {
            put16(at);
            at += entry.size();
        }
        put16(at);
        for (const auto& entry : entries_) out.insert(out.end(), entry.begin(), entry.end());
        out.resize(0x4000);
        std::ranges::copy(std::string_view("SCed"), out.end() - 4);
        return out;
    }

private:
    void begin(unsigned type, std::string_view name) {
        entries_.emplace_back().push_back(static_cast<std::uint8_t>(type << 5 | (name.size() - 1)));
        entries_.back().insert(entries_.back().end(), name.begin(), name.end());
    }
    std::vector<std::vector<std::uint8_t>> entries_;
};

std::vector<std::uint8_t> system_settings() {
    Settings s;
    s.bytes("BT.DINF", Bluetooth::paired_devices(), true);
    s.number("BT.SENS", 3, 4);
    s.number("BT.BAR", 1, 1);   // the sensor bar is above the television
    s.number("BT.SPKV", 0x58, 1);
    s.number("BT.MOT", 1, 1);
    std::vector<std::uint8_t> name(22);
    for (std::size_t i = 0; i < 3; ++i) name[2 * i + 1] = static_cast<std::uint8_t>("Ezy"[i]);
    name[21] = 3;
    s.bytes("IPL.NIK", name, false);
    s.number("IPL.LNG", 1, 1);  // English
    std::vector<std::uint8_t> address(0x1008);
    address[0] = 0x31;          // the USA
    s.bytes("IPL.SADR", address, true);
    std::vector<std::uint8_t> parental(0x4A);
    parental[1] = 4;
    parental[2] = 20;
    s.bytes("IPL.PC", parental, false);
    s.number("IPL.CB", 0, 4);   // the clock against the RTC
    s.number("IPL.AR", 0, 1);   // 4:3
    s.number("IPL.SSV", 1, 1);
    s.flag("IPL.CD", true);
    s.flag("IPL.CD2", true);
    s.flag("IPL.EULA", true);
    s.number("IPL.UPT", 2, 1);
    s.number("IPL.PGS", 0, 1);  // interlaced
    s.number("IPL.E60", 1, 1);
    s.number("IPL.DH", 0, 1);
    s.number("IPL.INC", 8, 4);
    s.number("IPL.FRC", 0x28, 4);
    s.bytes("IPL.IDL", {0, 1}, false);
    s.number("NET.WCFG", 1, 4);
    s.number("NET.CTPC", 0, 4);
    s.number("WWW.RST", 0, 1);
    s.flag("MPLS.MOVIE", true);
    return s.file();
}

void put_file(const fs::path& path, std::span<const std::uint8_t> bytes) {
    std::error_code ec;
    if (fs::exists(path, ec)) return;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!out) std::cerr << "Wii: could not write " << path.string() << '\n';
}

// The files of WiiConnect24 (Dolphin's IOS/Network/KD, read on 2026-12-26): the console's number, its friends,
// what it downloads and its mail, all without anything. A game takes it for a broken memory if they are not there.
class Wc24File {
public:
    Wc24File(std::size_t size, std::string_view magic, std::uint32_t version) : bytes_(size) {
        std::ranges::copy(magic, bytes_.begin());
        put(4, version);
    }
    Wc24File& put(std::size_t at, std::uint32_t value) {
        for (std::size_t i = 0; i < 4; ++i) bytes_[at + i] = static_cast<std::uint8_t>(value >> (24 - 8 * i));
        return *this;
    }
    Wc24File& text(std::size_t at, std::string_view value) {
        std::ranges::copy(value, bytes_.begin() + static_cast<std::ptrdiff_t>(at));
        return *this;
    }
    [[nodiscard]] std::uint32_t sum(std::size_t words) const {
        std::uint32_t total = 0;
        for (std::size_t i = 0; i < words * 4; ++i) total += std::uint32_t{bytes_[i]} << (24 - 8 * (i & 3));
        return total;
    }
    [[nodiscard]] std::span<const std::uint8_t> bytes() const { return bytes_; }

private:
    std::vector<std::uint8_t> bytes_;
};

void put_wc24_files(const fs::path& folder) {
    Wc24File settings(0x400, "WcCf", 8);
    settings.put(0x08, 0x00001234).put(0x0C, 0x56789ABC).put(0x10, 1).put(0x14, 1).text(0x18, "@wii.com");
    constexpr std::array<std::string_view, 5> kPages{"account", "check", "receive", "delete", "send"};
    for (std::size_t i = 0; i < kPages.size(); ++i)
        settings.text(0x9C + 0x80 * i, "http://127.0.0.1/cgi-bin/" + std::string(kPages[i]) + ".cgi");  // nobody's
    settings.put(0x3FC, settings.sum(0xFF));
    put_file(folder / "nwc24msg.cfg", settings.bytes());
    put_file(folder / "nwc24msg.cbk", settings.bytes());
    Wc24File friends(0x8060, "WcFl", 2);
    friends.put(8, 100);
    put_file(folder / "nwc24fl.bin", friends.bytes());
    put_file(folder / "nwc24fls.bin", Wc24File(0x6560, "WcFs", 2).bytes());
    Wc24File downloads(0xF800, "WcDl", 1);
    downloads.put(0x10, 32u << 16 | 8).put(0x14, 120u << 16);
    for (std::size_t i = 0; i < 120; ++i) downloads.put(0x800 + 0x200 * i, static_cast<std::uint32_t>(i) << 16 | 0xFF00);
    put_file(folder / "nwc24dl.bin", downloads.bytes());
    for (const auto& [name, size] : {std::pair{"wc24send.ctl", 0x4000u}, std::pair{"wc24recv.ctl", 0x8000u}}) {
        Wc24File mail(size, "WcTf", 4);
        mail.put(0x0C, size / 0x80 - 1).put(0x14, size).put(0x18, 1).put(0x1C, 0x80);
        put_file(folder / "mbox" / name, mail.bytes());
    }
    // The mail itself is in file systems of their own. Games only look whether they are there.
    for (const char* name : {"wc24send.mbx", "wc24recv.mbx"}) put_file(folder / "mbox" / name, std::array<std::uint8_t, 32>{'V', 'F', 'F', ' '});
}

}  // namespace

std::array<std::uint8_t, 256> console_settings() {
    constexpr std::string_view kText =
        "AREA=USA\r\nMODEL=RVL-001(USA)\r\nDVD=0\r\nMPCH=0x7FFE\r\nCODE=LU\r\nSERNO=123456789\r\nVIDEO=NTSC\r\nGAME=US\r\n";
    std::array<std::uint8_t, 256> out{};
    std::uint32_t key = 0x73B5DBFA;
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<std::uint8_t>((i < kText.size() ? static_cast<std::uint8_t>(kText[i]) : 0u) ^ (key & 0xFF));
        key = key << 1 | key >> 31;
    }
    return out;
}

Nand::Nand(Ios& ios, fs::path folder) : ios_(ios), folder_(std::move(folder)), control_(std::make_shared<Control>(ios, *this)) {
    std::error_code ec;
    fs::remove_all(folder_ / "tmp", ec);  // as the console does when it starts
    char title[32];
    std::snprintf(title, sizeof title, "title/%08x/%08x", static_cast<unsigned>(ios.title() >> 32), static_cast<unsigned>(ios.title()));
    for (const char* name : {"tmp", "sys", "ticket", "import", "meta", "shared1", "shared2/sys", "shared2/wc24/mbox"})
        fs::create_directories(folder_ / name, ec);
    fs::create_directories(folder_ / title / "data", ec);
    fs::create_directories(folder_ / title / "content", ec);
    put_file(folder_ / title / "content/title.tmd", ios.disc().tmd());
    put_file(folder_ / "shared2/sys/SYSCONF", system_settings());
    put_wc24_files(folder_ / "shared2/wc24");
    put_file(folder_ / "title/00000001/00000002/data/setting.txt", console_settings());
}

void Nand::set_wide(bool wide) const {
    std::fstream file(folder_ / "shared2/sys/SYSCONF", std::ios::binary | std::ios::in | std::ios::out);
    std::string bytes(0x4000, 0);
    constexpr std::string_view kName = "IPL.AR";
    if (!file.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) return;
    const auto at = bytes.find(kName);
    if (at == std::string::npos) return;
    file.seekp(static_cast<std::streamoff>(at + kName.size()));
    file.put(wide ? 1 : 0);
}

fs::path Nand::host(const std::string& path) const {
    if (path.size() < 2 || path[0] != '/') return path == "/" ? folder_ : fs::path{};
    // No way out of the folder, and no name that the PC would take for something else.
    for (const char c : path)
        if (static_cast<unsigned char>(c) < 32 || std::string_view("\\:*?\"<>|").find(c) != std::string_view::npos) return {};
    for (std::size_t at = 0; at != std::string::npos;) {
        const auto end = path.find('/', at + 1);
        const auto part = path.substr(at + 1, end == std::string::npos ? end : end - at - 1);
        if (part.empty() || part.back() == '.' || part.back() == ' ') return {};
        at = end;
    }
    return folder_ / path.substr(1);
}

std::shared_ptr<Device> Nand::open(const std::string& path, std::uint32_t mode, std::int32_t& error) {
    const auto at = host(path);
    std::error_code ec;
    if (at.empty() || !fs::is_regular_file(at, ec)) {
        error = kMissing;
        return nullptr;
    }
    auto file = std::make_shared<File>(ios_, at, mode);
    if (file->good()) return file;
    error = -102;
    return nullptr;
}

}  // namespace ezy::gc::wii
