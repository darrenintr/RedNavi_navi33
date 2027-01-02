// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

// A failed policy read is not permission to change device selection.
// Keep the same comment and wildcard syntax as the Vulkan shim.
static inline bool rn_game_clear(const char *path) {
    struct stat st;
    return lstat(path, &st) && errno == ENOENT;
}

static inline bool rn_game_list_allows(const char *path, NSString *name, bool exclusionsOnly) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT;
    struct stat st;
    char bytes[32769];
    bool valid = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size >= 0 &&
        st.st_size < (off_t)sizeof bytes && read(fd, bytes, sizeof bytes) == st.st_size;
    close(fd);
    if (!valid || memchr(bytes, 0, (size_t)st.st_size)) return false;
    NSString *list = [[NSString alloc] initWithBytes:bytes length:st.st_size encoding:NSUTF8StringEncoding];
    if (!list) return false;
    for (NSString *line in [list componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet]) {
        NSString *value = [[line componentsSeparatedByString:@"#"].firstObject
            stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        if ([value hasPrefix:@"!"]) value = [value substringFromIndex:1];
        else if (exclusionsOnly) continue;
        if ([value isEqualToString:@"*"] || [value isEqualToString:name]) return false;
    }
    return true;
}

static inline bool rn_game_user_allows(NSString *name) {
    return getuid() >= 501 && getuid() == geteuid() && !issetugid() && name.length &&
        rn_game_clear("/Users/Shared/rednavi-off") && rn_game_clear("/Users/Shared/rednavi-games-off") &&
        rn_game_list_allows("/Users/Shared/rednavi-deny", name, false) &&
        rn_game_list_allows("/Users/Shared/rednavi-on", name, true);
}
