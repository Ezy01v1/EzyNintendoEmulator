// picture.hpp on a Mac: ImageIO in place of Windows' codecs.
#include "picture.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>

#include <algorithm>
#include <memory>
#include <system_error>
#include <type_traits>

namespace ezy::frontend {

namespace {

struct Release {
    void operator()(const void* object) const { CFRelease(object); }
};
// What a Create or Copy function returns.
template <class T>
using Ref = std::unique_ptr<std::remove_pointer_t<T>, Release>;

Ref<CFURLRef> url_of(const std::filesystem::path& path) {
    const auto& text = path.native();
    return Ref<CFURLRef>(CFURLCreateFromFileSystemRepresentation(nullptr, reinterpret_cast<const UInt8*>(text.data()),
                                                                static_cast<CFIndex>(text.size()), false));
}

Ref<CGColorSpaceRef> srgb() { return Ref<CGColorSpaceRef>(CGColorSpaceCreateWithName(kCGColorSpaceSRGB)); }

Ref<CGContextRef> context_over(std::uint32_t* argb, int width, int height, CGColorSpaceRef space, CGImageAlphaInfo alpha) {
    const auto w = static_cast<std::size_t>(width), h = static_cast<std::size_t>(height);
    return Ref<CGContextRef>(CGBitmapContextCreate(argb, w, h, 8, w * 4, space,
                                                   static_cast<std::uint32_t>(alpha) | static_cast<std::uint32_t>(kCGBitmapByteOrder32Little)));
}

// Core Graphics only draws colours already multiplied by their alpha.
std::uint32_t straight(std::uint32_t pixel) {
    const std::uint32_t alpha = pixel >> 24;
    if (alpha == 0xFF) return pixel;
    if (alpha == 0) return 0;
    const auto channel = [&](int shift) { return std::min(255U, ((pixel >> shift & 0xFF) * 255 + alpha / 2) / alpha) << shift; };
    return alpha << 24 | channel(16) | channel(8) | channel(0);
}

bool encode(const std::filesystem::path& path, int width, int height, std::span<const std::uint32_t> argb) {
    std::vector<std::uint32_t> pixels(argb.begin(), argb.end());
    const auto space = srgb();
    const auto context = context_over(pixels.data(), width, height, space.get(), kCGImageAlphaNoneSkipFirst);
    if (!context) return false;
    const Ref<CGImageRef> image(CGBitmapContextCreateImage(context.get()));
    const auto url = url_of(path);
    if (!image || !url) return false;
    const Ref<CGImageDestinationRef> file(CGImageDestinationCreateWithURL(url.get(), CFSTR("public.png"), 1, nullptr));
    if (!file) return false;
    CGImageDestinationAddImage(file.get(), image.get(), nullptr);
    return CGImageDestinationFinalize(file.get());
}

}  // namespace

std::optional<Picture> read_picture(const std::filesystem::path& path, int max_side) {
    const auto url = url_of(path);
    if (!url) return std::nullopt;
    const Ref<CGImageSourceRef> source(CGImageSourceCreateWithURL(url.get(), nullptr));
    if (!source) return std::nullopt;
    const Ref<CGImageRef> image(CGImageSourceCreateImageAtIndex(source.get(), 0, nullptr));
    if (!image) return std::nullopt;
    std::size_t width = CGImageGetWidth(image.get()), height = CGImageGetHeight(image.get());
    if (width == 0 || height == 0) return std::nullopt;
    const auto limit = static_cast<std::size_t>(std::max(max_side, 1));
    if (const std::size_t longest = std::max(width, height); longest > limit) {
        width = std::max<std::size_t>(1, width * limit / longest);
        height = std::max<std::size_t>(1, height * limit / longest);
    }

    Picture picture{static_cast<int>(width), static_cast<int>(height), std::vector<std::uint32_t>(width * height)};
    // In the image's own colours, unconverted as on Windows, when they are red, green and blue.
    const auto standard = srgb();
    CGColorSpaceRef space = CGImageGetColorSpace(image.get());
    if (!space || CGColorSpaceGetModel(space) != kCGColorSpaceModelRGB || !CGColorSpaceSupportsOutput(space)) space = standard.get();
    const auto context = context_over(picture.argb.data(), picture.width, picture.height, space, kCGImageAlphaPremultipliedFirst);
    if (!context) return std::nullopt;
    CGContextSetInterpolationQuality(context.get(), kCGInterpolationHigh);
    CGContextDrawImage(context.get(), CGRectMake(0, 0, static_cast<CGFloat>(width), static_cast<CGFloat>(height)), image.get());
    CGContextFlush(context.get());
    std::ranges::transform(picture.argb, picture.argb.begin(), straight);
    return picture;
}

bool write_png(const std::filesystem::path& path, int width, int height, std::span<const std::uint32_t> argb) {
    if (width <= 0 || height <= 0 || argb.size() != static_cast<std::size_t>(width) * static_cast<std::size_t>(height)) return false;
    std::filesystem::path tmp = path;
    tmp += ".tmp";
    std::error_code ec;
    if (!encode(tmp, width, height, argb)) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    std::filesystem::rename(tmp, path, ec);
    return !ec;
}

}  // namespace ezy::frontend
