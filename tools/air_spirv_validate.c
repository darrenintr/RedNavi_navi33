// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 RedNavi contributors
#define _POSIX_C_SOURCE 200809L
#include "air_spirv_validate.h"
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static void diagnostic(char *err, size_t len, const char *fmt, ...) {
    if (!err || !len) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, len, fmt, ap);
    va_end(ap);
}

static const char *validator_path(const char *dir, char path[1024]) {
    const char *override = getenv("METAL2VULKAN_SPIRV_VAL");
    if (override && *override) return override;
    if (dir && *dir && snprintf(path, 1024, "%s/spirv-val", dir) < 1024 &&
        access(path, X_OK) == 0) return path;
    return "spirv-val"; // PATH fallback, as used by the translator.
}

int rn_air_validate_spirv(const char *dir, const void *spv, size_t bytes,
                          char *err, size_t errlen) {
    if (err && errlen) err[0] = '\0';
    if (!spv || bytes == 0) {
        diagnostic(err, errlen, "spirv-val: translator returned an empty SPIR-V module");
        return 1;
    }

    // Do not hand a shell untrusted shader names or binary data. The validator
    // receives a private temporary file and a fixed argument vector.
    char tmp[] = "/tmp/rednavi-air-spv.XXXXXX";
    int fd = mkstemp(tmp);
    if (fd < 0) {
        diagnostic(err, errlen, "spirv-val: mkstemp: %s", strerror(errno));
        return 1;
    }
    size_t off = 0;
    while (off < bytes) {
        ssize_t n = write(fd, (const char *)spv + off, bytes - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        off += (size_t)n;
    }
    int closed = close(fd);
    if (off != bytes || closed != 0) {
        diagnostic(err, errlen, "spirv-val: cannot write temporary SPIR-V file");
        unlink(tmp);
        return 1;
    }

    char path[1024];
    const char *tool = validator_path(dir, path);
    // The device this plug-in runs on has uniformBufferStandardLayout; the flag is added where the environment says so.
    const char *ubs = getenv("RN_SPIRV_UNIFORM_BUFFER_STANDARD_LAYOUT");
    char *argv_default[] = {(char *)tool, "--target-env", "vulkan1.3", "--scalar-block-layout", tmp, NULL};
    char *argv_ubs[] = {(char *)tool, "--target-env", "vulkan1.3", "--scalar-block-layout", "--uniform-buffer-standard-layout", tmp, NULL};
    char **argv = ubs && !strcmp(ubs, "1") ? argv_ubs : argv_default;
    int fds[2];
    if (pipe(fds) != 0) {
        diagnostic(err, errlen, "spirv-val: pipe: %s", strerror(errno));
        unlink(tmp);
        return 1;
    }
    posix_spawn_file_actions_t actions;
    int setup = posix_spawn_file_actions_init(&actions);
    if (!setup) setup = posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
    if (!setup) setup = posix_spawn_file_actions_adddup2(&actions, fds[1], STDERR_FILENO);
    if (!setup) setup = posix_spawn_file_actions_addclose(&actions, fds[0]);
    if (!setup) setup = posix_spawn_file_actions_addclose(&actions, fds[1]);
    pid_t pid = -1;
    int spawned = setup ? setup : posix_spawnp(&pid, tool, &actions, NULL, argv, environ);
    if (!setup) posix_spawn_file_actions_destroy(&actions);
    close(fds[1]);

    char output[320] = {0};
    size_t used = 0;
    if (!spawned) {
        char buf[256];
        ssize_t n;
        while ((n = read(fds[0], buf, sizeof(buf))) != 0) {
            if (n < 0) { if (errno == EINTR) continue; break; }
            size_t take = (size_t)n;
            if (take > sizeof(output) - 1 - used) take = sizeof(output) - 1 - used;
            memcpy(output + used, buf, take);
            used += take;
        }
        output[used] = '\0';
        for (size_t i = 0; i < used; i++)
            if (output[i] == '\n' || output[i] == '\r') output[i] = ' ';
    }
    close(fds[0]);
    unlink(tmp);
    if (spawned) {
        diagnostic(err, errlen, "spirv-val: cannot launch %s: %s", tool, strerror(spawned));
        return 1;
    }
    int status = 0;
    pid_t waited;
    do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    if (waited < 0) {
        diagnostic(err, errlen, "spirv-val: waitpid: %s", strerror(errno));
        return 1;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return 0;
    if (WIFEXITED(status))
        diagnostic(err, errlen, "spirv-val failed (exit %d): %s", WEXITSTATUS(status), output);
    else if (WIFSIGNALED(status))
        diagnostic(err, errlen, "spirv-val terminated by signal %d: %s", WTERMSIG(status), output);
    else diagnostic(err, errlen, "spirv-val did not complete: %s", output);
    return 1;
}
