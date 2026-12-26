// SPDX-License-Identifier: BSD-2-Clause-Patent
// Carbon Text Input Sources operations for the two IDs in OPDInputMethod.app.
#import <Foundation/Foundation.h>
#import <Carbon/Carbon.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/stat.h>

static NSString *const parentID = @"org.unixnu.inputmethod.OPDRime";
static NSString *const modeID = @"org.unixnu.inputmethod.OPDRime.Pinyin";

static id property(TISInputSourceRef source, CFStringRef key)
{
    return (__bridge id)TISGetInputSourceProperty(source, key);
}

static BOOL target(NSString *sid)
{
    return [parentID isEqualToString:sid] || [modeID isEqualToString:sid];
}

// Refresh after each TIS mutation. Enabling the parent can also enable its
// default child, and disabling the last child can already disable its parent.
static NSDictionary *sources(void)
{
    NSArray *list = CFBridgingRelease(TISCreateInputSourceList(NULL, true));
    if (!list.count) return nil;
    NSMutableDictionary *result = [NSMutableDictionary dictionary];
    for (id item in list) {
        TISInputSourceRef src = (__bridge TISInputSourceRef)item;
        NSString *sid = property(src, kTISPropertyInputSourceID);
        NSString *bid = property(src, kTISPropertyBundleID);
        if (!target(sid) && ![parentID isEqualToString:bid]) continue;
        if (!target(sid) || (bid.length && ![parentID isEqualToString:bid]) || result[sid]) {
            fprintf(stderr, "Conflicting OPDRime source. Leave existing registration intact.\n");
            return nil;
        }
        result[sid] = item;
    }
    return result;
}

static BOOL enabled(id item)
{
    return item && [property((__bridge TISInputSourceRef)item, kTISPropertyInputSourceIsEnabled) boolValue];
}

static BOOL selectable(id item)
{
    return item && [property((__bridge TISInputSourceRef)item, kTISPropertyInputSourceIsSelectCapable) boolValue];
}

static BOOL canRemove(void)
{
    TISInputSourceRef current = TISCopyCurrentKeyboardInputSource();
    if (!current) return NO;
    BOOL inUse = target(property(current, kTISPropertyInputSourceID)) ||
                 [parentID isEqualToString:property(current, kTISPropertyBundleID)];
    CFRelease(current);
    if (inUse) fprintf(stderr, "Select a different keyboard input source before removal.\n");
    return !inUse;
}

static int changeSources(BOOL enable)
{
    if (!enable && !canRemove()) return 1;
    NSArray *order = enable ? @[parentID, modeID] : @[modeID, parentID];
    for (NSString *sid in order) {
        NSDictionary *list = sources();
        if (!list) return 1;
        id item = list[sid];
        if (!item || enabled(item) == enable) continue;
        TISInputSourceRef src = (__bridge TISInputSourceRef)item;
        if (![property(src, kTISPropertyInputSourceIsEnableCapable) boolValue]) continue;
        OSStatus err = enable ? TISEnableInputSource(src) : TISDisableInputSource(src);
        if (err != noErr) fprintf(stderr, "%s returned %d for %s\n",
            enable ? "TISEnableInputSource" : "TISDisableInputSource", (int)err, sid.UTF8String);
    }
    NSDictionary *list = sources();
    if (!list) return 1;
    if (enable) return enabled(list[modeID]) && selectable(list[modeID]) ? 0 : 1;
    return !enabled(list[modeID]) && !enabled(list[parentID]) ? 0 : 1;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        struct stat console;
        if (argc != 2 || getuid() < 500 || geteuid() != getuid() ||
            stat("/dev/console", &console) || console.st_uid != getuid()) return 2;
        NSString *home = NSHomeDirectory();
        if (![[NSProcessInfo processInfo].environment[@"HOME"] isEqualToString:home]) return 2;
        NSString *cmd = [NSString stringWithUTF8String:argv[1]];
        NSString *app = [home stringByAppendingPathComponent:@"Library/Input Methods/OPDInputMethod.app"];
        NSURL *url = [NSURL fileURLWithPath:app isDirectory:YES];
        NSDictionary *list = sources();
        if (!list) return 1;
        if ([cmd isEqualToString:@"preflight"]) return list.count ? 1 : 0;
        if ([cmd isEqualToString:@"status"]) {
            printf("parent=%s pinyin=%s selectable=%d\n",
                   enabled(list[parentID]) ? "enabled" : (list[parentID] ? "disabled" : "absent"),
                   enabled(list[modeID]) ? "enabled" : (list[modeID] ? "disabled" : "absent"),
                   (int)selectable(list[modeID]));
            return 0;
        }
        NSString *receipt = [home stringByAppendingPathComponent:
            @"Library/Application Support/TB710FU-OPDInputMethod"];
        NSString *staged = [receipt stringByAppendingPathComponent:@"staged.app"];
        BOOL publishing = [cmd isEqualToString:@"publish"];
        NSString *bundle = publishing ? staged : app;
        NSString *identity = [NSString stringWithContentsOfFile:[receipt stringByAppendingPathComponent:@"identity"]
                                                     encoding:NSUTF8StringEncoding error:NULL];
        struct stat st;
        if (lstat(bundle.fileSystemRepresentation, &st) || !S_ISDIR(st.st_mode) || st.st_uid != getuid() ||
            ![identity hasPrefix:[NSString stringWithFormat:@"%d:%llu:%u ",
                (int)st.st_dev, (unsigned long long)st.st_ino, (unsigned)st.st_uid]]) return 1;
        if (publishing) {
            if (list.count) return 1;
            // No merge, replacement or cross-volume fallback.
            if (renamex_np(staged.fileSystemRepresentation, app.fileSystemRepresentation, RENAME_EXCL)) {
                perror("publish");
                return 1;
            }
            return 0;
        }
        if ([cmd isEqualToString:@"trash"]) {
            if (!canRemove() || enabled(list[modeID]) || enabled(list[parentID])) return 1;
            NSError *error = nil;
            if (![[NSFileManager defaultManager] trashItemAtURL:url resultingItemURL:NULL error:&error]) {
                fprintf(stderr, "%s\n", error.localizedDescription.UTF8String);
                return 1;
            }
            return 0;
        }
        if ([cmd isEqualToString:@"check-remove"]) return canRemove() ? 0 : 1;
        if ([cmd isEqualToString:@"disable"]) return changeSources(NO);
        if ([cmd isEqualToString:@"enable"]) {
            if (!list[modeID]) {
                OSStatus err = TISRegisterInputSource((__bridge CFURLRef)url);
                if (err != noErr) fprintf(stderr, "TISRegisterInputSource returned %d\n", (int)err);
                // A directory watcher may have registered the same URL first.
                for (unsigned i = 0; i < 20 && !sources()[modeID]; ++i)
                    [NSThread sleepForTimeInterval:0.1];
            }
            return changeSources(YES);
        }
        return 2;
    }
}
