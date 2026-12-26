#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

#include "gc/wii/ios.hpp"

namespace ezy::gc::wii {

// The console's flash memory: /dev/fs and the files a game opens by their path, in a folder of the
// PC (WiiBrew, "/dev/fs"; the results are those of ISFS). Owners and permissions are not kept.
class Nand {
public:
    static constexpr std::int32_t kBadArgument = -101, kExists = -105, kMissing = -106, kNotEmpty = -115;

    // Makes in `folder` what a console of the USA has and the game may read: its settings
    // (SYSCONF, setting.txt) and the folder of the game's saves.
    Nand(Ios& ios, std::filesystem::path folder);
    // The shape of the screen in the console's settings.
    void set_wide(bool wide) const;
    [[nodiscard]] std::shared_ptr<Device> control() const { return control_; }
    [[nodiscard]] std::shared_ptr<Device> open(const std::string& path, std::uint32_t mode, std::int32_t& error);
    // The file or folder of the PC for a path of the console; empty if it is not a good one.
    [[nodiscard]] std::filesystem::path host(const std::string& path) const;

private:
    Ios& ios_;
    std::filesystem::path folder_;
    std::shared_ptr<Device> control_;
};

// The 256 bytes of setting.txt, which are also at 0x80003800, as the console scrambles them.
[[nodiscard]] std::array<std::uint8_t, 256> console_settings();

}  // namespace ezy::gc::wii
