// SPDX-License-Identifier: BSD-3-Clause
#import "rn_game_app.h"
#include <assert.h>

int main(int argc, char **argv) {
    @autoreleasepool {
        NSString *exe = @"/Applications/Example.app/Contents/MacOS/Example";
        NSDictionary *plist = @{@"CFBundlePackageType": @"APPL", @"CFBundleIdentifier": @"org.example.player",
            @"CFBundleExecutable": @"Example", @"LSApplicationCategoryType": @"public.app-category.arcade-games"};
        assert(rn_game_bundle(plist, exe));
        assert(!rn_game_bundle(plist, [exe stringByAppendingString:@" Helper"]));
        assert(!rn_game_bundle(plist, [@"/Applications/Outer.app/Contents/Helpers" stringByAppendingString:exe]));
        assert(!rn_game_bundle(plist, @"Example"));
        for (NSDictionary *override in @[@{@"LSBackgroundOnly": @YES}, @{@"LSUIElement": @"YES"},
              @{@"LSApplicationCategoryType": @"public.app-category.games.helper"},
              @{@"LSApplicationCategoryType": @"public.app-category.sports"}, @{@"LSApplicationCategoryType": @123},
              @{@"CFBundleIdentifier": @"com.roblox.RobloxPlayer"}, @{@"CFBundlePackageType": @"XPC!"}]) {
            NSMutableDictionary *bad = [plist mutableCopy];
            [bad addEntriesFromDictionary:override];
            assert(!rn_game_bundle(bad, exe));
        }
        assert(!rn_native_game_name());
        if (argc == 2) {
            NSBundle *game = [NSBundle bundleWithPath:@(argv[1])];
            assert(game.executablePath && rn_game_bundle(game.infoDictionary, game.executablePath));
            SecStaticCodeRef code = NULL;
            assert(!SecStaticCodeCreateWithPath((__bridge CFURLRef)game.bundleURL, kSecCSDefaultFlags, &code));
            SecRequirementRef req = rn_game_requirement();
            assert(req && !SecStaticCodeCheckValidity(code, kSecCSDoNotValidateResources, req));
            assert(rn_game_metadata(code, game.executablePath));
            assert(!rn_game_metadata(code, exe));
            CFRelease(req);
            CFRelease(code);
            printf("On-disk game identity verified: %s\n", game.executablePath.UTF8String);
        }
        puts("Game category and main application checks passed");
    }
}
