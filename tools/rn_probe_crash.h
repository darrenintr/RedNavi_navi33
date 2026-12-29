// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
#pragma once

#include <execinfo.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

static void rn_probe_crash(int sig, siginfo_t *info, void *context) {
    (void)context;
    char message[128];
    int n = snprintf(message, sizeof(message), "\nSIGNAL %d at address %p\n", sig, info->si_addr);
    write(2, message, n);
    void *frames[30];
    int count = backtrace(frames, 30);
    backtrace_symbols_fd(frames, count, 2);
    _exit(139);
}

static inline void rn_probe_install_crash_handler(void) {
    static char stack[65536];
    stack_t alternate = {stack, sizeof(stack), 0};
    sigaltstack(&alternate, NULL);
    struct sigaction action = {0};
    action.sa_sigaction = rn_probe_crash;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &action, NULL);
    sigaction(SIGBUS, &action, NULL);
    sigaction(SIGABRT, &action, NULL);
}
