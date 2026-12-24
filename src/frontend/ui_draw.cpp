#include "ui_draw.hpp"

#include <imgui_impl_sdlrenderer3.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <span>
#include <system_error>
#include <vector>

#include "logo.hpp"

namespace ezy::frontend {

namespace {

constexpr std::array<float, 4> kTypeSizes = {28, 32, 46, 72};

ImVec4 to_float(ImU32 c) { return ImGui::ColorConvertU32ToFloat4(c); }

// Bytes of the UTF-8 character that starts at `i`.
std::size_t char_length(std::string_view text, std::size_t i) {
    std::size_t n = 1;
    while (i + n < text.size() && (static_cast<unsigned char>(text[i + n]) & 0xC0) == 0x80) ++n;
    return n;
}

#ifdef _WIN32
constexpr const char *kFont = "bahnschrift.ttf", *kFallbackFont = "segoeui.ttf";
#else
constexpr const char *kFont = "SFNS.ttf", *kFallbackFont = "Helvetica.ttc";
#endif

std::filesystem::path system_font(const char* name) {
#ifdef _WIN32
    const char* root = SDL_getenv("SystemRoot");
    return std::filesystem::path(root ? root : "C:/Windows") / "Fonts" / name;
#else
    return std::filesystem::path("/System/Library/Fonts") / name;
#endif
}

}  // namespace

ImU32 console_color(Console console) {
    switch (console) {
        case Console::GameBoy: return IM_COL32(34, 197, 94, 255);
        case Console::Gba: return IM_COL32(168, 85, 247, 255);
        case Console::N64: return IM_COL32(229, 72, 77, 255);
        case Console::GameCube: return IM_COL32(99, 102, 241, 255);
        case Console::Wii: return IM_COL32(125, 211, 232, 255);
    }
    return colors::kDim;
}

ImU32 mix(ImU32 a, ImU32 b, float t) {
    const ImVec4 x = to_float(a), y = to_float(b);
    return ImGui::ColorConvertFloat4ToU32({x.x + (y.x - x.x) * t, x.y + (y.y - x.y) * t, x.z + (y.z - x.z) * t, x.w + (y.w - x.w) * t});
}

ImU32 faded(ImU32 color, float alpha) {
    const auto a = static_cast<float>(color >> IM_COL32_A_SHIFT) * std::clamp(alpha, 0.0F, 1.0F);
    return (color & ~IM_COL32_A_MASK) | static_cast<ImU32>(a + 0.5F) << IM_COL32_A_SHIFT;
}

Box mix(const Box& a, const Box& b, float t) {
    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.w + (b.w - a.w) * t, a.h + (b.h - a.h) * t};
}

Ui::~Ui() {
    for (const auto& [path, texture] : pictures_) {
        if (texture) SDL_DestroyTexture(texture);
    }
}

void Ui::prepare(int pixel_width, int pixel_height) {
    const float scale = std::max(0.2F, std::min(static_cast<float>(pixel_width) / 1920.0F, static_cast<float>(pixel_height) / 1080.0F));
    width_ = static_cast<float>(pixel_width) / scale;
    height_ = static_cast<float>(pixel_height) / scale;
    if (scale == scale_) return;
    scale_ = scale;

    ImFontAtlas* atlas = ImGui::GetIO().Fonts;
    ImGui_ImplSDLRenderer3_DestroyFontsTexture();
    atlas->Clear();
    // Latin with its accents, dashes and quotes, and "…".
    static constexpr ImWchar kRanges[] = {0x20, 0x17F, 0x2010, 0x2026, 0};
    const auto regular = system_font(kFont), fallback = system_font(kFallbackFont);
    std::error_code ec;
    const auto& file = std::filesystem::exists(regular, ec) ? regular : fallback;
    for (std::size_t i = 0; i < kTypeSizes.size(); ++i) {
        const float size = std::round(kTypeSizes[i] * scale);
        ImFont* font = nullptr;
        if (std::filesystem::exists(file, ec)) font = atlas->AddFontFromFileTTF(to_utf8(file).c_str(), size, nullptr, kRanges);
        if (!font) {
            ImFontConfig config;
            config.SizePixels = size;
            font = atlas->AddFontDefault(&config);
        }
        fonts_[i] = font;
    }
    atlas->Build();
    ImGui_ImplSDLRenderer3_CreateFontsTexture();
}

void Ui::begin(float dt, bool animate) {
    list_ = ImGui::GetBackgroundDrawList();
    dt_ = dt;
    animated_ = animate;
    time_ += dt;
    offset_ = {0, 0};
    alpha_ = 1;
}

void Ui::clip(const Box& b) { list_->PushClipRect(at(b.x, b.y), at(b.x + b.w, b.y + b.h), true); }
void Ui::unclip() { list_->PopClipRect(); }

void Ui::fill(const Box& b, ImU32 color, float radius) {
    list_->AddRectFilled(at(b.x, b.y), at(b.x + b.w, b.y + b.h), shade(color), radius * scale_);
}

void Ui::outline(const Box& b, ImU32 color, float thickness, float radius) {
    list_->AddRect(at(b.x, b.y), at(b.x + b.w, b.y + b.h), shade(color), radius * scale_, 0, std::max(1.0F, thickness * scale_));
}

void Ui::circle(float x, float y, float radius, ImU32 color) { list_->AddCircleFilled(at(x, y), radius * scale_, shade(color)); }

void Ui::ring(float x, float y, float radius, ImU32 color, float thickness) {
    list_->AddCircle(at(x, y), radius * scale_, shade(color), 0, thickness * scale_);
}

void Ui::quad(ImVec2 a, ImVec2 b, ImVec2 c, ImVec2 d, ImU32 color) {
    list_->AddQuadFilled(at(a.x, a.y), at(b.x, b.y), at(c.x, c.y), at(d.x, d.y), shade(color));
}

void Ui::triangle(ImVec2 a, ImVec2 b, ImVec2 c, ImU32 color) {
    list_->AddTriangleFilled(at(a.x, a.y), at(b.x, b.y), at(c.x, c.y), shade(color));
}

void Ui::line(ImVec2 a, ImVec2 b, ImU32 color, float thickness) {
    list_->AddLine(at(a.x, a.y), at(b.x, b.y), shade(color), thickness * scale_);
}

void Ui::image(SDL_Texture* texture, const Box& b, ImU32 tint) {
    if (texture) list_->AddImage(static_cast<ImTextureID>(reinterpret_cast<std::intptr_t>(texture)), at(b.x, b.y), at(b.x + b.w, b.y + b.h), {0, 0}, {1, 1}, shade(tint));
}

float Ui::line_height(Type type) { return kTypeSizes[static_cast<std::size_t>(type)] * 1.2F; }

float Ui::text_width(std::string_view text, Type type) const {
    if (text.empty()) return 0;
    ImFont* f = font(type);
    return f->CalcTextSizeA(f->FontSize, FLT_MAX, 0, text.data(), text.data() + text.size()).x / scale_;
}

float Ui::text(float x, float y, std::string_view text, Type type, ImU32 color, Align align) {
    if (text.empty()) return 0;
    const float w = text_width(text, type);
    if (align == Align::Center) x -= w / 2;
    if (align == Align::Right) x -= w;
    ImFont* f = font(type);
    ImVec2 pos = at(x, y);
    pos = {std::round(pos.x), std::round(pos.y)};
    const char *begin = text.data(), *end = begin + text.size();
    list_->AddText(f, f->FontSize, pos, shade(color), begin, end);
    // Bahnschrift's file gives one weight: the headings are thickened by drawing them twice.
    if (type != Type::Body) list_->AddText(f, f->FontSize, {pos.x + std::max(0.6F, f->FontSize * 0.024F), pos.y}, shade(color), begin, end);
    return w;
}

float Ui::paragraph(float x, float y, float width, std::string_view text, Type type, ImU32 color, int lines, Align align) {
    const float height = line_height(type);
    float used = 0;
    for (int n = 0; n < lines && !text.empty(); ++n, used += height) {
        // The longest start that fits, cut at a space if there is one.
        std::size_t fits = 0, space = 0;
        while (fits < text.size()) {
            const std::size_t next = fits + char_length(text, fits);
            if (text_width(text.substr(0, next), type) > width) break;
            if (next < text.size() && text[next] == ' ') space = next;
            fits = next;
        }
        std::string line;
        if (fits == text.size()) {
            line = text;
            text = {};
        } else if (n + 1 == lines) {
            line = text.substr(0, fits);
            while (!line.empty() && text_width(line + "\xE2\x80\xA6", type) > width) {
                do line.pop_back();
                while (!line.empty() && (static_cast<unsigned char>(line.back()) & 0xC0) == 0x80);
            }
            if (!line.empty() && static_cast<unsigned char>(line.back()) >= 0xC0) line.pop_back();
            while (line.ends_with(' ')) line.pop_back();
            line += "\xE2\x80\xA6";
        } else {
            const std::size_t cut = space ? space : std::max<std::size_t>(fits, 1);
            line = text.substr(0, cut);
            text.remove_prefix(cut);
            while (text.starts_with(' ')) text.remove_prefix(1);
        }
        const float anchor = align == Align::Center ? x + width / 2 : align == Align::Right ? x + width : x;
        this->text(anchor, y + used, line, type, color, align);
    }
    return used;
}

float Ui::logo(float x, float y, float height, float progress) {
    const float k = height / logo::kHeight;
    // Each piece arrives a little after the one before.
    const auto piece = [&](int order) {
        const float t = std::clamp(progress * 2.2F - static_cast<float>(order) * 0.3F, 0.0F, 1.0F);
        return 1 - (1 - t) * (1 - t) * (1 - t);
    };
    const auto polygon = [&](std::span<const ImVec2> points, ImU32 color, int order, float dx, float dy) {
        const float t = piece(order);
        if (t <= 0) return;
        std::vector<ImVec2> moved;
        moved.reserve(points.size());
        for (const ImVec2& p : points) moved.push_back(at(x + p.x * k + dx * (1 - t) * height, y + p.y * k + dy * (1 - t) * height));
        list_->AddConcavePolyFilled(moved.data(), static_cast<int>(moved.size()), shade(faded(color, t)));
    };
    polygon(logo::kE, colors::kCream, 0, -0.35F, 0);
    polygon(logo::kZ, colors::kCream, 1, 0, 0.35F);
    polygon(logo::kY, colors::kCream, 2, 0.35F, 0);
    polygon(logo::kCross, colors::kBrand, 3, 0, -0.35F);
    for (int i = 0; i < 2; ++i) {
        const float t = piece(4);
        const ImVec2 dot = logo::kDots[i];
        if (t > 0) circle(x + dot.x * k, y + dot.y * k, logo::kDotRadius * k * t, colors::kBrand);
    }
    return logo::kWidth * k;
}

float Ui::cover_aspect(const Game& game, const std::filesystem::path& path) {
    float w = 0, h = 0;
    if (SDL_Texture* texture = picture(path); texture && SDL_GetTextureSize(texture, &w, &h) && h > 0) return std::clamp(w / h, 0.6F, 1.8F);
    switch (game.console) {
        case Console::N64: return 1.4F;
        case Console::GameCube: case Console::Wii: return 0.71F;
        default: return 1;
    }
}

Box Ui::cover_box(const Game& game, const std::filesystem::path& path, const Box& b, bool bottom_left) {
    const float aspect = cover_aspect(game, path), h = std::min(b.h, b.w / aspect), w = h * aspect;
    return bottom_left ? Box{b.x, b.y + b.h - h, w, h} : Box{b.x + (b.w - w) / 2, b.y + (b.h - h) / 2, w, h};
}

void Ui::cover(const Game& game, const std::filesystem::path& path, const Box& box) {
    const Box b = cover_box(game, path, box);
    const ImU32 accent = console_color(game.console), dark = mix(IM_COL32(12, 8, 10, 255), accent, 0.20F);
    fill(b, dark);
    if (SDL_Texture* texture = picture(path)) {
        float w = 1, h = 1;  // a picture of an odd shape does not fill it
        SDL_GetTextureSize(texture, &w, &h);
        const float k = std::min(b.w / w, b.h / h);
        image(texture, {b.x + (b.w - w * k) / 2, b.y + (b.h - h * k) / 2, w * k, h * k});
        return;
    }
    // Always the same drawing for the same game.
    std::uint32_t seed = 2166136261U;
    for (const char c : game.title) seed = (seed ^ static_cast<unsigned char>(c)) * 16777619U;
    seed = (seed ^ seed >> 16) * 0x45D9F3BU;
    seed ^= seed >> 16;
    // Six drawings, each also mirrored and with its two colours exchanged.
    const bool mirrored = (seed >> 8 & 1) != 0, exchanged = (seed >> 9 & 1) != 0;
    const ImU32 pale = mix(accent, IM_COL32_WHITE, 0.45F), deep = mix(dark, accent, 0.45F);
    const ImU32 main = exchanged ? pale : accent, light = exchanged ? accent : pale;
    const auto p = [&](float px, float py) { return ImVec2{b.x + (mirrored ? 1 - px : px) * b.w, b.y + py * b.h}; };
    const auto dot = [&](float px, float py, float r, ImU32 color) { circle(p(px, py).x, p(px, py).y, r * b.w, color); };
    const auto bar = [&](float px, float py, float w, float h, ImU32 color) {
        fill({p(mirrored ? px + w : px, py).x, b.y + py * b.h, w * b.w, h * b.h}, color);
    };
    clip(b);
    switch (seed % 6) {
        case 0:
            dot(0.66F, 0.36F, 0.25F, main);
            dot(0.66F, 0.36F, 0.11F, colors::kCream);
            triangle(p(0, 0.55F), p(0, 1), p(0.62F, 1), light);
            break;
        case 1:
            bar(0, 0.16F, 1, 0.17F, main);
            bar(0, 0.42F, 1, 0.17F, light);
            dot(0.74F, 0.76F, 0.16F, colors::kCream);
            break;
        case 2:
            quad(p(0.12F, 1), p(0.62F, 0), p(1, 0), p(0.5F, 1), main);
            dot(0.72F, 0.72F, 0.17F, colors::kCream);
            dot(0.72F, 0.72F, 0.07F, dark);
            break;
        case 3:
            quad(p(0, 0.72F), p(0, 0.94F), p(1, 0.34F), p(1, 0.12F), main);
            ring(p(0.31F, 0).x, p(0, 0.3F).y, b.w * 0.13F, colors::kCream, b.w * 0.07F);
            bar(0.62F, 0.72F, 0.26F, 0.07F, light);
            break;
        case 4:
            triangle(p(0, 0), p(1, 0), p(1, 0.78F), main);
            dot(0.34F, 0.66F, 0.21F, light);
            dot(0.34F, 0.66F, 0.09F, dark);
            break;
        default:
            quad(p(0, 0), p(0.52F, 0), p(0.36F, 1), p(0, 1), main);
            bar(0.6F, 0.2F, 0.24F, 0.6F, deep);
            bar(0, 0.47F, 1, 0.05F, colors::kCream);
            break;
    }
    unclip();
}

void Ui::chip(float x, float y, Console console) {
    const auto name = console_name(console);
    const ImU32 color = console_color(console);
    const bool light = console == Console::GameBoy || console == Console::Wii;
    fill({x, y, text_width(name, Type::Body) + 28, 42}, color, 6);
    text(x + 14, y + 5, name, Type::Body, light ? colors::kInk : IM_COL32_WHITE);
}

float Ui::pad_button(float x, float cy, std::string_view name, float size) {
    if (name.size() == 1) {
        const ImU32 color = name == "A"   ? IM_COL32(56, 190, 96, 255)
                            : name == "B" ? IM_COL32(232, 78, 72, 255)
                            : name == "X" ? IM_COL32(66, 140, 245, 255)
                                          : IM_COL32(240, 190, 40, 255);
        circle(x + size / 2, cy, size / 2, color);
        text(x + size / 2, cy - 17, name, Type::Body, colors::kInk, Align::Center);
        return size;
    }
    const float w = text_width(name, Type::Body) + 22;
    fill({x, cy - size / 2, w, size}, colors::kLine, 8);
    text(x + 11, cy - 17, name, Type::Body, colors::kCream);
    return w;
}

void Ui::hints(std::initializer_list<std::pair<std::string_view, std::string_view>> hints) {
    float total = 0;
    for (const auto& [name, label] : hints)
        total += (name.size() == 1 ? 40 : text_width(name, Type::Body) + 22) + 12 + (label.empty() ? 0 : text_width(label, Type::Body) + 40);
    float x = width_ - kMargin - total + 40;
    const float y = height_ - 62;
    for (const auto& [name, label] : hints) {
        x += pad_button(x, y, name) + 12;
        if (!label.empty()) x += text(x, y - 17, label, Type::Body, colors::kDim) + 40;
    }
}

void Ui::top_bar(std::string_view title, bool pad_connected, std::string_view clock) {
    const float w = logo(kMargin, 54, 64);
    if (!title.empty()) text(kMargin + w + 32, 60, title, Type::Title, colors::kCream);
    const float right = width_ - kMargin;
    const float clock_width = text(right, 70, clock, Type::Body, colors::kCream, Align::Right);
    pad_icon(right - clock_width - 70, 72, 46, pad_connected ? IM_COL32(56, 190, 96, 255) : colors::kFaint);
}

void Ui::pad_icon(float x, float y, float w, ImU32 color) {
    const float h = w * 0.62F;
    fill({x + w * 0.08F, y, w * 0.84F, h * 0.72F}, color, h * 0.34F);
    circle(x + w * 0.19F, y + h * 0.68F, w * 0.17F, color);
    circle(x + w * 0.81F, y + h * 0.68F, w * 0.17F, color);
    const ImU32 hole = IM_COL32(20, 12, 10, 255);
    circle(x + w * 0.30F, y + h * 0.36F, w * 0.075F, hole);
    circle(x + w * 0.70F, y + h * 0.36F, w * 0.075F, hole);
}

void Ui::folder_icon(float x, float y, float w, ImU32 color) {
    const float h = w * 0.76F;
    fill({x, y, w * 0.45F, h * 0.4F}, color, w * 0.07F);
    fill({x, y + h * 0.16F, w, h * 0.84F}, color, w * 0.07F);
}

void Ui::focus_ring(const Box& box, float strength, float radius) {
    if (strength > 0.02F) outline(box.grown(7), faded(colors::kBrand, strength), 5, radius > 0 ? radius + 7 : 0);
}

void Ui::button(const Box& b, std::string_view label, bool focused, std::string_view hint) {
    fill(b, focused ? colors::kBrand : colors::kRow, 10);
    if (!focused) outline(b, colors::kLine, 2, 10);
    const float tw = text_width(label, Type::Strong), hw = hint.empty() ? 0.0F : 52.0F;
    const float x = b.x + (b.w - tw - hw) / 2, cy = b.y + b.h / 2;
    if (!hint.empty()) pad_button(x, cy, hint);
    text(x + hw, cy - 19, label, Type::Strong, focused ? colors::kInk : colors::kCream);
}

float Ui::animate(std::string_view key, float target) {
    const auto it = values_.find(key);
    if (it == values_.end()) return values_.emplace(std::string(key), target).first->second;
    float& value = it->second;
    if (!animated_ || std::abs(target - value) < 0.002F) return value = target;
    return value += (target - value) * (1 - std::exp(-dt_ * 18));  // 99 % of the way in 0.25 s
}

void Ui::set_animated(std::string_view key, float value) { values_.insert_or_assign(std::string(key), value); }

SDL_Texture* Ui::picture(const std::filesystem::path& path) {
    if (path.empty()) return nullptr;
    if (const auto it = pictures_.find(path); it != pictures_.end()) return it->second;
    SDL_Texture* texture = nullptr;
    if (const auto read = read_picture(path, 640)) {
        texture = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, read->width, read->height);
        if (texture) {
            SDL_UpdateTexture(texture, nullptr, read->argb.data(), read->width * 4);
            SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
        }
    }
    return pictures_.emplace(path, texture).first->second;
}

void Ui::forget_picture(const std::filesystem::path& path) {
    if (const auto it = pictures_.find(path); it != pictures_.end()) {
        if (it->second) SDL_DestroyTexture(it->second);
        pictures_.erase(it);
    }
}

}  // namespace ezy::frontend
