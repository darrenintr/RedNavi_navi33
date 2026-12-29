// SPDX-License-Identifier: BSD-3-Clause
// Optional object for a client executable that the developer builds. Publish
// the installed native factories before main, without enumerating Metal or VT.
// Only the current process participates. Leave VideoToolbox calls untouched.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../RedNaviMTL/rn_video_client.h"

static BOOL stopFileAbsent(const char *path) {
    struct stat st;
    return lstat(path, &st) && errno == ENOENT;
}

static BOOL excluded(NSString *file, NSString *name) {
    struct stat st;
    if (lstat(file.fileSystemRepresentation, &st)) return errno != ENOENT;
    if (!S_ISREG(st.st_mode) || st.st_size > 32768) return YES;
    NSString *list = [NSString stringWithContentsOfFile:file encoding:NSUTF8StringEncoding error:NULL];
    if (!list) return YES;
    for (NSString *line in [list componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet]) {
        NSString *entry = [[line componentsSeparatedByString:@"#"].firstObject
                           stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        if ([name isEqualToString:entry]) return YES;
    }
    return NO;
}

// Only consume the provider inside the installed driver. Ignore user search
// paths and reject redirects or writable components in the installation.
static BOOL installedFile(NSString *file) {
    NSString *p = file;
    while (p.length > 1) {
        struct stat st;
        if (lstat(p.fileSystemRepresentation, &st) || st.st_uid != 0 || (st.st_mode & 0022) ||
            (p == file ? !S_ISREG(st.st_mode) : !S_ISDIR(st.st_mode))) return NO;
        p = p.stringByDeletingLastPathComponent;
    }
    return YES;
}

__attribute__((constructor))
static void rnRegisterInstalledVideoEncoders(void) {
    const char *prog = getprogname();
    const char *enabled = getenv("RN_VT_ENCODE_ENABLE");
    if (!rn_video_client_allowed_by_name(prog) || issetugid() || getuid() < 501 ||
        getuid() != geteuid() || getgid() != getegid() || getenv("RN_VIDEO_DISABLE") ||
        getenv("RN_VT_NATIVE_DISABLE") || getenv("RN_VT_ENCODE_DISABLE") ||
        (enabled && !strcmp(enabled, "0")) || !stopFileAbsent("/Users/Shared/rednavi-off") ||
        !stopFileAbsent("/Users/Shared/rednavi-vt-encoder-off") ||
        !stopFileAbsent("/Users/Shared/rednavi-vt-native-off")) return;
    @autoreleasepool {
        NSString *name = [NSString stringWithUTF8String:prog];
        if (!name || excluded(@"/Users/Shared/rednavi-deny", name) ||
            excluded(@"/Users/Shared/rednavi-on", [@"!" stringByAppendingString:name])) return;
        NSString *resources = @"/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources";
        NSString *provider = [resources stringByAppendingPathComponent:
            @"RedNaviVCNEncoder.bundle/Contents/MacOS/RedNaviVCNEncoder"];
        if (!installedFile(provider) ||
            !installedFile([resources stringByAppendingPathComponent:@"vk/libvulkan_radeon.dylib"])) return;
        // VT retains a factory pointer. Keep the image loaded for process lifetime.
        void *image = dlopen(provider.fileSystemRepresentation, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
        OSStatus (*start)(void) = image ? dlsym(image, "RedNaviVTRegisterEncoders") : NULL;
        if (start) {
            OSStatus rc = start();
            if (rc && getenv("RN_M2V_DIAGNOSTICS"))
                fprintf(stderr, "RedNavi native encoder registration failed (%d)\n", (int)rc);
        } else if (getenv("RN_M2V_DIAGNOSTICS")) {
            fprintf(stderr, "RedNavi native encoder unavailable\n");
        }
    }
}
