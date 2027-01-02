// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdbool.h>
#include <string.h>

// Shared by legacy admission, the paired desktop adapter and native Vulkan discovery.
static inline bool rn_game_category(const char *category) {
    static const char prefix[] = "public.app-category.";
    static const char *const games[] = {
        "games", "action-games", "adventure-games", "arcade-games", "board-games",
        "card-games", "casino-games", "dice-games", "educational-games", "family-games",
        "kids-games", "music-games", "puzzle-games", "racing-games", "role-playing-games",
        "simulation-games", "sports-games", "strategy-games", "trivia-games", "word-games",
    };
    if (!category || strncmp(category, prefix, sizeof(prefix) - 1)) return false;
    for (size_t i = 0; i < sizeof(games) / sizeof(games[0]); ++i)
        if (!strcmp(category + sizeof(prefix) - 1, games[i])) return true;
    return false;
}

#ifdef __OBJC__
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <mach-o/dyld.h>
#include <unistd.h>

static inline bool rn_game_bundle(NSDictionary *plist, NSString *exe) {
    if (![plist isKindOfClass:NSDictionary.class] || ![exe isAbsolutePath] ||
        ![plist[@"CFBundlePackageType"] isEqual:@"APPL"] ||
        ![plist[@"CFBundleExecutable"] isEqual:exe.lastPathComponent] ||
        ![plist[@"LSApplicationCategoryType"] isKindOfClass:NSString.class] ||
        !rn_game_category([plist[@"LSApplicationCategoryType"] UTF8String])) return false;
    NSString *bundleID = plist[@"CFBundleIdentifier"];
    if (![bundleID isKindOfClass:NSString.class] || !bundleID.length ||
        [bundleID hasPrefix:@"com.apple."] || [bundleID hasPrefix:@"com.roblox."] ||
        [exe.lastPathComponent isEqual:@"RobloxPlayer"] || [exe hasPrefix:@"/System/"]) return false;
    for (NSString *key in @[@"LSUIElement", @"LSBackgroundOnly"]) {
        id flag = plist[key];
        if (flag && (![flag respondsToSelector:@selector(boolValue)] || [flag boolValue])) return false;
    }
    NSString *dir = exe.stringByDeletingLastPathComponent;
    if (![dir hasSuffix:@".app/Contents/MacOS"]) return false;
    NSString *parent = dir.stringByDeletingLastPathComponent.stringByDeletingLastPathComponent.stringByDeletingLastPathComponent;
    return ![parent.pathExtension.lowercaseString isEqual:@"app"] &&
        ![parent.lowercaseString containsString:@".app/"] && ![parent.pathComponents containsObject:@".."];
}

static inline SecRequirementRef rn_game_requirement(void) {
    SecRequirementRef requirement = NULL;
    if (SecRequirementCreateWithString(CFSTR("anchor apple generic"), kSecCSDefaultFlags, &requirement))
        return NULL;
    return requirement;
}

// Consult the sealed Info.plist and executable from the same code object.
// The caller must validate the signature before accepting this metadata.
static inline bool rn_game_metadata(SecStaticCodeRef code, NSString *exe) {
    CFDictionaryRef data = NULL;
    if (SecCodeCopySigningInformation(code, kSecCSSigningInformation, &data)) return false;
    NSDictionary *info = CFBridgingRelease(data);
    NSDictionary *plist = info[(__bridge NSString *)kSecCodeInfoPList];
    NSString *team = info[(__bridge NSString *)kSecCodeInfoTeamIdentifier];
    NSURL *main = info[(__bridge NSString *)kSecCodeInfoMainExecutable];
    return [main isKindOfClass:NSURL.class] && [main.path isEqual:exe] &&
        [team isKindOfClass:NSString.class] && team.length &&
        rn_game_bundle(plist, exe) &&
        [info[(__bridge NSString *)kSecCodeInfoIdentifier] isEqual:plist[@"CFBundleIdentifier"]];
}

static inline NSString *rn_native_game_name(void) {
    if (getuid() < 501 || geteuid() != getuid() || issetugid()) return nil;
    static dispatch_once_t once;
    static NSString *name;
    dispatch_once(&once, ^{
        char path[PATH_MAX], resolved[PATH_MAX];
        uint32_t size = sizeof path;
        if (_NSGetExecutablePath(path, &size) || !strstr(path, ".app/Contents/MacOS/") ||
            !realpath(path, resolved)) return;
        NSString *exe = @(resolved);
        // Cheap rejection for non-games. Only signed metadata can grant access.
        if (!rn_game_bundle(NSBundle.mainBundle.infoDictionary, exe)) return;
        SecCodeRef selfCode = NULL;
        if (SecCodeCopySelf(kSecCSDefaultFlags, &selfCode)) return;
        SecRequirementRef requirement = rn_game_requirement();
        SecStaticCodeRef code = NULL;
        if (requirement && !SecCodeCheckValidity(selfCode, kSecCSDefaultFlags, requirement) &&
            !SecCodeCopyStaticCode(selfCode, kSecCSDefaultFlags, &code) && rn_game_metadata(code, exe))
            name = exe.lastPathComponent;
        if (code) CFRelease(code);
        if (requirement) CFRelease(requirement);
        CFRelease(selfCode);
    });
    return name;
}
#endif
