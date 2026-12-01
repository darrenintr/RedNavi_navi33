// SPDX-License-Identifier: BSD-3-Clause
#include "rn_admission.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// Both admission files use the same bounded line format.
rn_shared_on_state rn_read_shared_on_state(const char *path, const char *name) {
    if (!path || !*path) return RN_SHARED_ON_MISSING;
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT || errno == ENOTDIR) return RN_SHARED_ON_MISSING;
        if (errno == EACCES || errno == EPERM) return RN_SHARED_ON_DENIED;
        return RN_SHARED_ON_INVALID;
    }
    enum { maxBytes = 32 * 1024 };
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > maxBytes) {
        close(fd);
        return RN_SHARED_ON_INVALID;
    }
    FILE *f = fdopen(fd, "r");
    if (!f) {
        close(fd);
        return RN_SHARED_ON_INVALID;
    }
    char line[128];
    size_t length = 0, bytes = 0;
    bool listed = false, any = false, valid = true;
    for (;;) {
        const int c = fgetc(f);
        if (c == 0 || (c != EOF && ++bytes > maxBytes)) { valid = false; break; }
        if (c != EOF && c != '\n') {
            if (length == sizeof(line) - 1) { valid = false; break; }
            line[length++] = (char)c;
            continue;
        }
        if (length && line[length - 1] == '\r') length--;
        line[length] = 0;
        if (strchr(line, '\r')) { valid = false; break; }
        if (length && line[0] != '#') {
            any = true;
            if (name && !strcmp(line, name)) listed = true;
        }
        length = 0;
        if (c == EOF) { valid = !ferror(f); break; }
    }
    fclose(f);
    if (!valid) return RN_SHARED_ON_INVALID;
    if (listed) return RN_SHARED_ON_LISTED;
    return any ? RN_SHARED_ON_UNLISTED : RN_SHARED_ON_EMPTY;
}

int rn_parse_boot_arg_gate(const char *bootargs) {
    if (!bootargs) return -1;
    static const char kPrefix[] = "rednavi_mtl_gate=";
    const size_t plen = sizeof(kPrefix) - 1;
    int found = -1;
    for (const char *p = bootargs; *p;) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (!*p) break;
        const char *tok = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
        const size_t tlen = (size_t)(p - tok);
        if (tlen == plen + 1 && strncmp(tok, kPrefix, plen) == 0) {
            const char v = tok[plen];
            if (v >= '0' && v <= '2') found = v - '0';
        }
    }
    return found;
}

bool rn_gate_eval(bool offFilePresent, bool envCompute, int bootGate, bool inAllowlist, rn_shared_on_state sharedOn) {
    if (offFilePresent) return false;
    if (bootGate == 0) return false;
    if (bootGate == 2) return true;
    if (envCompute) return true;
    if (bootGate == 1) return inAllowlist || sharedOn == RN_SHARED_ON_LISTED;
    if (inAllowlist) return true;
    return sharedOn == RN_SHARED_ON_EMPTY || sharedOn == RN_SHARED_ON_LISTED;
}
