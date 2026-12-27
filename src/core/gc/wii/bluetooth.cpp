#include "gc/wii/bluetooth.hpp"

#include <algorithm>
#include <string_view>

namespace ezy::gc::wii {

namespace {
constexpr std::string_view kName = "Nintendo RVL-CNT-01";
constexpr std::uint16_t kFirstLink = 0x100, kControl = 0x11, kInterrupt = 0x13, kFirstChannel = 0x40;
constexpr std::array<std::uint8_t, 3> kClass{0x00, 0x04, 0x48};

void put16(std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value));
    out.push_back(static_cast<std::uint8_t>(value >> 8));
}
template <typename Range>
void put(std::vector<std::uint8_t>& out, const Range& bytes) {
    out.insert(out.end(), bytes.begin(), bytes.end());
}
std::uint16_t le16(std::span<const std::uint8_t> bytes, std::size_t at) {
    return at + 2 <= bytes.size() ? static_cast<std::uint16_t>(bytes[at] | bytes[at + 1] << 8) : std::uint16_t{0};
}
}  // namespace

std::array<std::uint8_t, 6> Bluetooth::address(std::size_t which) {
    return {0x11, 0x02, 0x19, 0x79, 0x00, static_cast<std::uint8_t>(which)};
}

std::size_t Bluetooth::find(std::span<const std::uint8_t> wanted) const {
    for (std::size_t i = 0; i < kRemotes; ++i)
        if (wanted.size() >= 6 && std::ranges::equal(wanted.first(6), address(i))) return i;
    return kRemotes;
}

std::vector<std::uint8_t> Bluetooth::paired_devices() {
    constexpr std::size_t kEntry = 70, kActive = 1 + 10 * kEntry;
    std::vector<std::uint8_t> out(0x461);
    out[0] = kRemotes;
    for (std::size_t i = 0; i < kRemotes; ++i) {
        for (const std::size_t at : {1 + i * kEntry, kActive + i * kEntry}) {
            const auto from = address(i);
            std::copy(from.rbegin(), from.rend(), out.begin() + static_cast<std::ptrdiff_t>(at));
            std::ranges::copy(kName, out.begin() + static_cast<std::ptrdiff_t>(at + 6));
        }
    }
    return out;
}

bool Bluetooth::connected(std::size_t which) const {
    return std::ranges::any_of(remotes_[which].channels, [](const Channel& c) { return c.service == kInterrupt && c.ready(); });
}

Device::Result Bluetooth::ioctlv(const Request& r) {
    if (!ticking_) {
        ticking_ = true;
        remotes_[0].on = true;
        tick();
    }
    Guest& guest = ios_.guest();
    if (r.outs.empty()) return kInvalid;
    const auto buffer = r.outs[0];
    if (r.number == 0) {
        const auto data = guest.bytes(buffer.at, buffer.size);
        if (data.size() >= 3) command(data);
        return static_cast<std::int32_t>(buffer.size);
    }
    if ((r.number != 1 && r.number != 2) || r.ins.empty()) return kInvalid;
    switch (guest.read8(r.ins[0].at)) {  // the endpoint
        case 0x02:
            data_from_game(guest.bytes(buffer.at, buffer.size));
            return static_cast<std::int32_t>(buffer.size);
        case 0x81: event_waits_.push_back(r); break;
        case 0x82: packet_waits_.push_back(r); break;
        default: return kInvalid;
    }
    ios_.in(50 * Ios::kMicrosecond, [this] { pump(); });
    return {};
}

void Bluetooth::pump() {
    const auto give = [&](std::deque<Bytes>& from, std::deque<Request>& to) {
        while (!from.empty() && !to.empty()) {
            const auto data = std::move(from.front());
            const auto request = std::move(to.front());
            from.pop_front();
            to.pop_front();
            const auto size = std::min<std::size_t>(data.size(), request.outs[0].size);
            ios_.guest().write(request.outs[0].at, std::span(data).first(size));
            ios_.answer(request.at, static_cast<std::int32_t>(size));
        }
    };
    give(events_, event_waits_);
    // The stack must know that a link is up before its first data.
    if (events_.empty()) give(packets_, packet_waits_);
}

void Bluetooth::event(std::uint8_t code, const Bytes& data) {
    Bytes out{code, static_cast<std::uint8_t>(data.size())};
    put(out, data);
    events_.push_back(std::move(out));
    ios_.in(100 * Ios::kMicrosecond, [this] { pump(); });
}

void Bluetooth::complete(std::uint16_t opcode, const Bytes& data) {
    Bytes out{1};
    put16(out, opcode);
    put(out, data);
    event(0x0E, out);
}

void Bluetooth::started(std::uint16_t opcode) {
    Bytes out{0, 1};
    put16(out, opcode);
    event(0x0F, out);
}

void Bluetooth::command(std::span<const std::uint8_t> data) {
    const auto opcode = le16(data, 0);
    const auto p = data.subspan(3);
    const auto handle = le16(p, 0);
    const auto which = static_cast<std::size_t>(handle - kFirstLink);
    const auto with_handle = [&](std::initializer_list<std::uint8_t> more) {
        Bytes out{0};
        put16(out, handle);
        put(out, more);
        return out;
    };
    switch (opcode) {
        case 0x0C03:  // reset
            for (auto& remote : remotes_) {
                remote.link = Remote::Link::None;
                remote.channels.clear();
                remote.wiimote.reset();
            }
            listening_ = false;
            packets_.clear();
            return complete(opcode, {0});
        case 0x0C1A:  // whether it answers calls
            listening_ = !p.empty() && (p[0] & 2);
            return complete(opcode, {0});
        case 0x0C0D: {  // the stored link keys
            const bool all = p.size() > 6 && p[6];
            if (all) {
                Bytes keys{static_cast<std::uint8_t>(kRemotes)};
                for (std::size_t i = 0; i < kRemotes; ++i) {
                    put(keys, address(i));
                    keys.insert(keys.end(), 16, static_cast<std::uint8_t>(0xA0 + i));
                }
                event(0x15, keys);
            }
            return complete(opcode, {0, 0xFF, 0, static_cast<std::uint8_t>(all ? kRemotes : 0), 0});
        }
        case 0x0C12: return complete(opcode, {0, 0, 0});
        case 0x0C37: return complete(opcode, with_handle({}));
        case 0x1001: return complete(opcode, {0, 0x03, 0xA7, 0x40, 0x03, 0x0F, 0x00, 0x0E, 0x43});  // version 1.1
        case 0x1003: return complete(opcode, {0, 0xFF, 0xFF, 0x8D, 0xFE, 0x9B, 0xF9, 0x00, 0x80});  // features
        case 0x1005: return complete(opcode, {0, 0x53, 0x01, 0x40, 10, 0, 0, 0});                   // buffers
        case 0x1009: return complete(opcode, {0, 0x11, 0x02, 0x19, 0x79, 0x00, 0xFF});              // its address
        case 0x0401:  // look for others: nobody else
            started(opcode);
            return event(0x01, {0, 0});
        case 0x0405: {  // call a remote
            started(opcode);
            const auto to = find(p);
            Bytes out{static_cast<std::uint8_t>(to < kRemotes && remotes_[to].on && remotes_[to].link != Remote::Link::Up ? 0 : 0x08)};
            put16(out, kFirstLink + static_cast<std::uint32_t>(to));
            put(out, p.first(std::min<std::size_t>(p.size(), 6)));
            put(out, std::array<std::uint8_t, 2>{1, 0});
            if (!out[0]) {
                remotes_[to].link = Remote::Link::Up;
                remotes_[to].channels.clear();
                remotes_[to].wiimote.reset();
            }
            return event(0x03, out);
        }
        case 0x0406:  // hang up
            started(opcode);
            if (which >= kRemotes) return;
            remotes_[which].link = Remote::Link::None;
            remotes_[which].called = 0;
            remotes_[which].channels.clear();
            return event(0x05, with_handle({p.size() > 2 ? p[2] : std::uint8_t{0x13}}));
        case 0x0409: {  // take a call
            started(opcode);
            const auto from = find(p);
            if (from >= kRemotes) return;
            auto& remote = remotes_[from];
            if (p.size() > 6 && p[6] == 0) {  // and lead it
                Bytes role{0};
                put(role, address(from));
                role.push_back(0);
                event(0x12, role);
            }
            Bytes out{0};
            put16(out, kFirstLink + static_cast<std::uint32_t>(from));
            put(out, address(from));
            put(out, std::array<std::uint8_t, 2>{1, 0});
            event(0x03, out);
            remote.link = Remote::Link::Up;
            remote.channels.clear();
            remote.wiimote.reset();
            return call_service(from, kControl);
        }
        case 0x040B: case 0x040C: {  // a link key, or none
            Bytes out{0};
            put(out, p.first(std::min<std::size_t>(p.size(), 6)));
            return complete(opcode, out);
        }
        case 0x040F:
            started(opcode);
            return event(0x1D, with_handle({p.size() > 2 ? p[2] : std::uint8_t{0}, p.size() > 3 ? p[3] : std::uint8_t{0}}));
        case 0x0411:
            started(opcode);
            return event(0x06, with_handle({}));
        case 0x0419: {
            started(opcode);
            const auto to = find(p);
            if (to >= kRemotes) return;
            Bytes out{0};
            put(out, address(to));
            put(out, kName);
            out.resize(255);
            return event(0x07, out);
        }
        case 0x041B:
            started(opcode);
            return event(0x0B, with_handle({0xBC, 0x02, 0x04, 0x38, 0x08, 0, 0, 0}));
        case 0x041D:
            started(opcode);
            return event(0x0C, with_handle({0x02, 0x0F, 0x00, 0x29, 0x02}));
        case 0x041F:
            started(opcode);
            return event(0x1C, with_handle({0x18, 0x38}));
        case 0x0803:  // sniff mode
            started(opcode);
            return event(0x14, with_handle({2, p.size() > 2 ? p[2] : std::uint8_t{0}, p.size() > 3 ? p[3] : std::uint8_t{0}}));
        case 0x080D: return complete(opcode, with_handle({}));
        default: return complete(opcode, {0});
    }
}

void Bluetooth::tick() {
    ios_.in(5000 * Ios::kMicrosecond, [this] { tick(); });
    Bytes taken{0};
    for (std::size_t i = 0; i < kRemotes; ++i) {
        auto& remote = remotes_[i];
        if (remote.link == Remote::Link::None && remote.on && listening_) {
            remote.link = Remote::Link::Called;
            remote.called = 0;
            Bytes out;
            put(out, address(i));
            put(out, kClass);
            out.push_back(1);
            event(0x04, out);
        } else if (remote.link == Remote::Link::Called && ++remote.called > 1000) {
            remote.link = Remote::Link::None;  // nobody answered: again
        }
        if (const auto count = std::exchange(remote.packets, std::uint16_t{0})) {
            ++taken[0];
            put16(taken, kFirstLink + static_cast<std::uint32_t>(i));
            put16(taken, count);
        }
        const auto channel = std::ranges::find(remote.channels, kInterrupt, &Channel::service);
        // What the game does not take in time is not sent, or it would be ever later.
        if (channel == remote.channels.end() || !channel->ready() || packets_.size() > 8) continue;
        if (auto report = remote.wiimote.next()) {
            report->insert(report->begin(), 0xA1);
            send(i, channel->theirs, *report);
        }
    }
    if (taken[0]) event(0x13, taken);
    pump();
}

void Bluetooth::send(std::size_t which, std::uint16_t channel, const Bytes& data) {
    Bytes out;
    put16(out, 0x2000 | (kFirstLink + static_cast<std::uint32_t>(which)));
    put16(out, static_cast<std::uint32_t>(data.size()) + 4);
    put16(out, static_cast<std::uint32_t>(data.size()));
    put16(out, channel);
    put(out, data);
    packets_.push_back(std::move(out));
    ios_.in(200 * Ios::kMicrosecond, [this] { pump(); });
}

void Bluetooth::send_signal(std::size_t which, std::uint8_t code, std::uint8_t id, const Bytes& data) {
    Bytes out{code, id};
    put16(out, static_cast<std::uint32_t>(data.size()));
    put(out, data);
    send(which, 1, out);
}

void Bluetooth::call_service(std::size_t which, std::uint16_t service) {
    auto& channels = remotes_[which].channels;
    Channel channel{.service = service, .ours = static_cast<std::uint16_t>(kFirstChannel + channels.size())};
    channels.push_back(channel);
    Bytes data;
    put16(data, service);
    put16(data, channel.ours);
    send_signal(which, 2, static_cast<std::uint8_t>(channel.ours), data);
}

void Bluetooth::configure(std::size_t which, const Channel& channel) {
    Bytes data;
    put16(data, channel.theirs);
    put16(data, 0);
    put(data, std::array<std::uint8_t, 4>{1, 2, 185, 0});  // packets of at most 185 bytes
    send_signal(which, 4, static_cast<std::uint8_t>(channel.ours + 0x40), data);
}

void Bluetooth::data_from_game(std::span<const std::uint8_t> packet) {
    const auto which = static_cast<std::size_t>((le16(packet, 0) & 0xFFF) - kFirstLink);
    if (packet.size() < 8 || which >= kRemotes || remotes_[which].link != Remote::Link::Up) return;
    auto& remote = remotes_[which];
    ++remote.packets;
    const auto to = le16(packet, 6);
    const auto data = packet.subspan(8, std::min<std::size_t>(packet.size() - 8, le16(packet, 4)));
    if (to == 1) return signal(which, data);
    const auto channel = std::ranges::find(remote.channels, to, &Channel::ours);
    if (channel == remote.channels.end() || data.empty()) return;
    if (channel->service == kInterrupt && data[0] == 0xA2) {
        remote.wiimote.receive(data.subspan(1));
    } else if (channel->service == kControl && data[0] == 0x52) {
        send(which, channel->theirs, {0});  // done
        remote.wiimote.receive(data.subspan(1));
    } else {
        ios_.note("Bluetooth: data for the service " + std::to_string(channel->service));
    }
}

void Bluetooth::signal(std::size_t which, std::span<const std::uint8_t> commands) {
    auto& channels = remotes_[which].channels;
    const auto by_ours = [&](std::uint16_t number) -> Channel* {
        const auto it = std::ranges::find(channels, number, &Channel::ours);
        return it == channels.end() ? nullptr : &*it;
    };
    while (commands.size() >= 4) {
        const auto code = commands[0], id = commands[1];
        const auto size = std::min<std::size_t>(le16(commands, 2), commands.size() - 4);
        const auto p = commands.subspan(4, size);
        commands = commands.subspan(4 + size);
        switch (code) {
            case 2: {  // the game opens a channel
                Channel channel{.service = le16(p, 0), .theirs = le16(p, 2), .open = true};
                channel.ours = kFirstChannel;
                while (by_ours(channel.ours)) ++channel.ours;
                channels.push_back(channel);
                Bytes out;
                put16(out, channel.ours);
                put16(out, channel.theirs);
                put16(out, 0);
                put16(out, 0);
                send_signal(which, 3, id, out);
                configure(which, channel);
                break;
            }
            case 3:  // it takes ours; 1: later
                if (auto* const channel = by_ours(le16(p, 2)); channel && le16(p, 4) == 0) {
                    channel->theirs = le16(p, 0);
                    channel->open = true;
                    configure(which, *channel);
                }
                break;
            case 4:
                if (auto* const channel = by_ours(le16(p, 0)); channel && p.size() >= 4) {
                    Bytes out;
                    put16(out, channel->theirs);
                    put16(out, 0);
                    put16(out, 0);
                    put(out, p.subspan(4));
                    send_signal(which, 5, id, out);
                    channel->they_agree = true;
                }
                break;
            case 5:
                if (auto* const channel = by_ours(le16(p, 0)); channel && le16(p, 4) == 0) channel->we_agree = true;
                break;
            case 6: {
                Bytes out;
                put(out, p.first(std::min<std::size_t>(p.size(), 4)));
                send_signal(which, 7, id, out);
                std::erase_if(channels, [&](const Channel& c) { return c.ours == le16(p, 0); });
                break;
            }
            default: break;
        }
    }
    // Once the first of a remote's two channels is up, it opens the other.
    const auto control = std::ranges::find(channels, kControl, &Channel::service);
    if (control != channels.end() && control->ready() && control->ours == kFirstChannel &&
        std::ranges::find(channels, kInterrupt, &Channel::service) == channels.end() && channels.size() == 1)
        call_service(which, kInterrupt);
}

}  // namespace ezy::gc::wii
