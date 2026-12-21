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
        if (argc != 3 || (strcmp(argv[1], "full") && strcmp(argv[1], "thumb"))) {
            fprintf(stderr, "usage: %s full|thumb local.heic\n", argv[0]);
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
        CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), image);
        CGImageRelease(image);
        unsigned char *data = CGBitmapContextGetData(ctx);
        double ms = (NSProcessInfo.processInfo.systemUptime - start) * 1000;
        if (!data) return 2;
        size_t i = 1;
        while (i < w*h && !memcmp(data, data+4*i, 4)) ++i;
        if (i == w*h) return 3; // Require a nonuniform test picture.
        NSString *rgba = digest(data, 4*w*h);
        CGContextRelease(ctx);
        printf("{\"mode\":\"%s\",\"input\":\"%s\",\"index\":%zu,\"width\":%zu,\"height\":%zu,"
               "\"rgba\":\"%s\",\"render_ms\":%.3f}\n", argv[1], sha.UTF8String, index, w, h, rgba.UTF8String, ms);
        return 0;
    }
}
