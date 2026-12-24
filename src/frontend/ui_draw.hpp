#pragma once

#include <SDL3/SDL.h>
#include <imgui.h>

#include <filesystem>
#include <map>
#include <string>
#include <string_view>

#include "library.hpp"
#include "picture.hpp"

// How the interface looks: colours, type, the logo and the pieces that several screens share.
// Everything is laid out on a canvas 1080 units high (at least 1920 wide), whatever the window.
namespace ezy::frontend {

namespace colors {
inline constexpr ImU32 kBrand = IM_COL32(250, 152, 1, 255);  // logo, focus and main button only
inline constexpr ImU32 kCream = IM_COL32(246, 231, 211, 255);
inline constexpr ImU32 kDim = IM_COL32(196, 178, 158, 255);
inline constexpr ImU32 kFaint = IM_COL32(133, 116, 100, 255);
inline constexpr ImU32 kInk = IM_COL32(24, 14, 10, 255);  // text on the brand colour
inline constexpr ImU32 kPanel = IM_COL32(30, 20, 17, 255);
inline constexpr ImU32 kRow = IM_COL32(38, 27, 23, 255);
inline constexpr ImU32 kRowFocus = IM_COL32(56, 38, 28, 255);
inline constexpr ImU32 kLine = IM_COL32(66, 50, 42, 255);
inline constexpr ImU32 kDanger = IM_COL32(255, 116, 108, 255);
}  // namespace colors

[[nodiscard]] ImU32 console_color(Console console);
[[nodiscard]] ImU32 mix(ImU32 a, ImU32 b, float t);
[[nodiscard]] ImU32 faded(ImU32 color, float alpha);

enum class Type { Body, Strong, Title, Big };  // 28, 32, 46 and 72 units
enum class Align { Left, Center, Right };

struct Box {
    float x = 0, y = 0, w = 0, h = 0;
    [[nodiscard]] Box grown(float by) const { return {x - by, y - by, w + 2 * by, h + 2 * by}; }
};
[[nodiscard]] Box mix(const Box& a, const Box& b, float t);

class Ui {
public:
    static constexpr float kMargin = 96;  // 5 % of 1920

    explicit Ui(SDL_Renderer* renderer) : renderer_(renderer) {}
    ~Ui();
    Ui(const Ui&) = delete;
    Ui& operator=(const Ui&) = delete;

    // Before ImGui::NewFrame: builds the fonts for this size if it changed.
    void prepare(int pixel_width, int pixel_height);
    // After ImGui::NewFrame.
    void begin(float dt, bool animate);

    [[nodiscard]] float width() const { return width_; }
    [[nodiscard]] float height() const { return height_; }
    [[nodiscard]] double time() const { return time_; }

    // Everything drawn after is moved and faded, until the next call.
    void set_offset(float x, float y) { offset_ = {x, y}; }
    void set_alpha(float alpha) { alpha_ = alpha; }
    void clip(const Box& box);
    void unclip();

    void fill(const Box& box, ImU32 color, float radius = 0);
    void outline(const Box& box, ImU32 color, float thickness, float radius = 0);
    void circle(float x, float y, float radius, ImU32 color);
    void ring(float x, float y, float radius, ImU32 color, float thickness);
    void quad(ImVec2 a, ImVec2 b, ImVec2 c, ImVec2 d, ImU32 color);
    void triangle(ImVec2 a, ImVec2 b, ImVec2 c, ImU32 color);
    void line(ImVec2 a, ImVec2 b, ImU32 color, float thickness);
    void image(SDL_Texture* texture, const Box& box, ImU32 tint = IM_COL32_WHITE);

    // x is the left, the centre or the right of the text; y its top. Returns the width.
    float text(float x, float y, std::string_view text, Type type, ImU32 color, Align align = Align::Left);
    // Up to `lines` lines; what does not fit ends in "…". Returns the height used.
    float paragraph(float x, float y, float width, std::string_view text, Type type, ImU32 color, int lines,
                    Align align = Align::Left);
    [[nodiscard]] float text_width(std::string_view text, Type type) const;
    [[nodiscard]] static float line_height(Type type);

    // The logo in a box of this height; `progress` 0 to 1 assembles it. Returns its width.
    float logo(float x, float y, float height, float progress = 1);
    // The part of a box that a game's cover fills: whole, with the shape of its picture or, without
    // one, of its console's boxes. In the middle, or at the bottom left.
    [[nodiscard]] float cover_aspect(const Game& game, const std::filesystem::path& picture);
    [[nodiscard]] Box cover_box(const Game& game, const std::filesystem::path& picture, const Box& box, bool bottom_left = false);
    // The picture, or the drawn placeholder.
    void cover(const Game& game, const std::filesystem::path& picture, const Box& box);
    void chip(float x, float y, Console console);
    // A round pad button with its letter, or a small key for LB, RB, View and Menu. Returns the width.
    float pad_button(float x, float center_y, std::string_view name, float size = 40);
    // "A Jugar", from right to left at the bottom margin.
    void hints(std::initializer_list<std::pair<std::string_view, std::string_view>> hints);
    void top_bar(std::string_view title, bool pad_connected, std::string_view clock);
    void pad_icon(float x, float y, float width, ImU32 color);
    void folder_icon(float x, float y, float width, ImU32 color);
    void focus_ring(const Box& box, float strength = 1, float radius = 0);
    void button(const Box& box, std::string_view label, bool focused, std::string_view hint = {});

    // Moves a remembered value towards `target`, in about a quarter of a second.
    float animate(std::string_view key, float target);
    void set_animated(std::string_view key, float value);

    // Pictures from disk, loaded once. nullptr if there is none.
    [[nodiscard]] SDL_Texture* picture(const std::filesystem::path& path);
    void forget_picture(const std::filesystem::path& path);

private:
    [[nodiscard]] ImVec2 at(float x, float y) const { return {(x + offset_.x) * scale_, (y + offset_.y) * scale_}; }
    [[nodiscard]] ImU32 shade(ImU32 color) const { return alpha_ >= 1 ? color : faded(color, alpha_); }
    [[nodiscard]] ImFont* font(Type type) const { return fonts_[static_cast<int>(type)]; }

    SDL_Renderer* renderer_;
    ImDrawList* list_ = nullptr;
    ImFont* fonts_[4] = {};
    float scale_ = 0, width_ = 1920, height_ = 1080, dt_ = 0, alpha_ = 1;
    ImVec2 offset_{0, 0};
    bool animated_ = true;
    double time_ = 0;
    std::map<std::string, float, std::less<>> values_;
    std::map<std::filesystem::path, SDL_Texture*> pictures_;
};

}  // namespace ezy::frontend
