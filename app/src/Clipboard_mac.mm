// Native macOS image clipboard via NSPasteboard. Replaces shelling out to
// osascript/temp files and also handles TIFF/NSImage pasteboards from
// Preview, Safari, Photos, and macOS Screenshots.
#include "Clipboard.h"

#import <Cocoa/Cocoa.h>
#include <algorithm>
#include <cstdint>
#include <vector>

#include "firn/io.h"

namespace clipboard {

bool write_image(const firn::Image& img) {
    if (img.empty()) return false;
    const std::vector<uint8_t> png = firn::io::encode_png(img);
    if (png.empty()) return false;
    @autoreleasepool {
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        if (!pb) return false;
        [pb clearContents];
        NSData* data = [NSData dataWithBytes:png.data() length:png.size()];
        return [pb setData:data forType:NSPasteboardTypePNG] == YES;
    }
}

std::optional<firn::Image> read_image() {
    @autoreleasepool {
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        if (!pb) return std::nullopt;

        // Fast lossless path: PNG already on the pasteboard (keeps straight alpha exact).
        if (NSData* png = [pb dataForType:NSPasteboardTypePNG]; png && png.length > 0) {
            if (auto img = firn::io::load_memory(static_cast<const uint8_t*>(png.bytes), png.length))
                return img;
        }

        // General path: TIFF, JPEG, HEIC, PDF, or any image representation macOS apps provide.
        NSImage* nsimg = [[NSImage alloc] initWithPasteboard:pb];
        if (!nsimg) return std::nullopt;
        CGImageRef cg = [nsimg CGImageForProposedRect:nil context:nil hints:nil];
        if (!cg) return std::nullopt;

        const size_t w = CGImageGetWidth(cg);
        const size_t h = CGImageGetHeight(cg);
        if (w == 0 || h == 0 || w > 30000 || h > 30000) return std::nullopt;

        firn::Image out(static_cast<int>(w), static_cast<int>(h));
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        if (!cs) cs = CGColorSpaceCreateDeviceRGB();
        if (!cs) return std::nullopt;

        const CGBitmapInfo info = static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedLast) | kCGBitmapByteOrder32Big;
        CGContextRef ctx = CGBitmapContextCreate(out.data(), w, h, 8, w * 4, cs, info);
        CGColorSpaceRelease(cs);
        if (!ctx) return std::nullopt;

        CGContextClearRect(ctx, CGRectMake(0, 0, static_cast<CGFloat>(w), static_cast<CGFloat>(h)));
        CGContextDrawImage(ctx, CGRectMake(0, 0, static_cast<CGFloat>(w), static_cast<CGFloat>(h)), cg);
        CGContextRelease(ctx);

        // Convert premultiplied RGBA8 back to Firn's straight-alpha RGBA8.
        uint8_t* px = out.data();
        const size_t n = out.size_bytes();
        for (size_t i = 0; i < n; i += 4) {
            const uint32_t a = px[i + 3];
            if (a == 0u) {
                px[i] = px[i + 1] = px[i + 2] = 0;
            } else if (a < 255u) {
                const uint32_t half = a / 2u;
                px[i + 0] = static_cast<uint8_t>(std::min(255u, (static_cast<uint32_t>(px[i + 0]) * 255u + half) / a));
                px[i + 1] = static_cast<uint8_t>(std::min(255u, (static_cast<uint32_t>(px[i + 1]) * 255u + half) / a));
                px[i + 2] = static_cast<uint8_t>(std::min(255u, (static_cast<uint32_t>(px[i + 2]) * 255u + half) / a));
            }
        }
        return out;
    }
}

const char* unavailable_reason() { return "the macOS pasteboard could not be accessed"; }

}  // namespace clipboard
