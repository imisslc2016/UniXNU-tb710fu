// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build once on macOS and run the same binary and HEIC on both machines.
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <CoreGraphics/CoreGraphics.h>
#include <CommonCrypto/CommonDigest.h>
#include <unistd.h>

static NSString *digest(const void *bytes, size_t n) {
    unsigned char sha[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(bytes, (CC_LONG)n, sha);
    NSMutableString *hex = [NSMutableString string];
    for (size_t i = 0; i < sizeof sha; i++) [hex appendFormat:@"%02x", sha[i]];
    return hex;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if ((argc != 3 && argc != 4) || (strcmp(argv[1], "full") && strcmp(argv[1], "thumb"))) {
            fprintf(stderr, "usage: %s full|thumb local.heic [fresh.rgba]\n", argv[0]);
            return 2;
        }
        const bool thumb = !strcmp(argv[1], "thumb");
        alarm(30);
        NSData *input = [NSData dataWithContentsOfFile:@(argv[2])];
        if (!input.length || input.length > UINT32_MAX) return 2;
        NSString *sha = digest(input.bytes, input.length);
        double start = NSProcessInfo.processInfo.systemUptime;
        CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)input, NULL);
        if (!src) return 2;
        size_t index = CGImageSourceGetPrimaryImageIndex(src);
        double sourceReady = NSProcessInfo.processInfo.systemUptime;
        NSDictionary *opts = @{
            (__bridge NSString *)kCGImageSourceShouldCacheImmediately: @YES,
            (__bridge NSString *)kCGImageSourceCreateThumbnailFromImageAlways: @YES,
            (__bridge NSString *)kCGImageSourceCreateThumbnailWithTransform: @YES,
            (__bridge NSString *)kCGImageSourceThumbnailMaxPixelSize: @512
        };
        CGImageRef image = thumb
            ? CGImageSourceCreateThumbnailAtIndex(src, index, (__bridge CFDictionaryRef)opts)
            : CGImageSourceCreateImageAtIndex(src, index, NULL);
        CFRelease(src);
        if (!image) return 2;
        double imageReady = NSProcessInfo.processInfo.systemUptime;
        size_t w = CGImageGetWidth(image), h = CGImageGetHeight(image);
        size_t limit = thumb ? 512 : 8192;
        if (!w || !h || w > limit || h > limit) return 2;
        CGColorSpaceRef rgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        if (!rgb) return 2;
        CGContextRef ctx = CGBitmapContextCreate(NULL, w, h, 8, 4*w, rgb,
            (CGBitmapInfo)kCGImageAlphaPremultipliedLast | (CGBitmapInfo)kCGBitmapByteOrder32Big);
        CGColorSpaceRelease(rgb);
        if (!ctx) return 2;
        CGContextSetBlendMode(ctx, kCGBlendModeCopy);
        CGContextClearRect(ctx, CGRectMake(0, 0, w, h));
        // A lazy ImageIO decode may occur inside DrawImage.
        double contextReady = NSProcessInfo.processInfo.systemUptime;
        CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), image);
        double drawn = NSProcessInfo.processInfo.systemUptime;
        CGImageRelease(image);
        unsigned char *data = CGBitmapContextGetData(ctx);
        double ms = (NSProcessInfo.processInfo.systemUptime - start) * 1000;
        if (!data) return 2;
        size_t i = 1;
        while (i < w*h && !memcmp(data, data+4*i, 4)) ++i;
        if (i == w*h) return 3; // Require a nonuniform test picture.
        NSString *rgba = digest(data, 4*w*h);
        // Optional capture for numeric comparison. Save only after timing the draw.
        if (argc == 4) {
            NSData *raw = [NSData dataWithBytesNoCopy:data length:4*w*h freeWhenDone:NO];
            if (![raw writeToFile:@(argv[3]) options:NSDataWritingWithoutOverwriting error:NULL]) {
                CGContextRelease(ctx);
                return 4;
            }
        }
        CGContextRelease(ctx);
        printf("{\"mode\":\"%s\",\"input\":\"%s\",\"index\":%zu,\"width\":%zu,\"height\":%zu,"
               "\"rgba\":\"%s\",\"render_ms\":%.3f,\"source_ms\":%.3f,\"image_ms\":%.3f,"
               "\"context_ms\":%.3f,\"draw_ms\":%.3f}\n", argv[1], sha.UTF8String, index, w, h,
               rgba.UTF8String, ms, (sourceReady-start)*1000, (imageReady-sourceReady)*1000,
               (contextReady-imageReady)*1000, (drawn-contextReady)*1000);
        return 0;
    }
}
