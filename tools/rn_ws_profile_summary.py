#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
"""Summarize a call-tree report of a process that hosts the RedNavi Metal plug-in.

Reads the heavy report of spindump(8) or the report of sample(1) and says where the
samples of each thread ended: running or waiting, and under which RedNavi frame.
A sample is one stack of one thread, so a thread that waits is counted as much as
one that runs; the figures are shares of wall time per thread, not processor time.

    python3 tools/rn_ws_profile_summary.py REPORT [--top N] [--pacing pacing.jsonl]

spindump marks a leaf "(running)" or "(runnable)" when the thread was on a processor
or ready; every other leaf is counted as waiting. sample(1) has no such mark, so
waiting is recognised there from the name of the leaf frame. Both formats were
checked against live reports (sample of a render client, spindump of WindowServer
on 2026-12-20). Kernel and kext frames are often unsymbolicated; the attribution
uses the user frames above them.
"""
import argparse
import collections
import json
import re
import sys

SPINDUMP_FRAME = re.compile(r'^(\s*\*?)(\d+)\s+(.+?) \+ \d+ \((.+?) \+ \d+\) \[0x[0-9a-fA-F]+\](.*)$')
SPINDUMP_NOSYM = re.compile(r'^(\s*\*?)(\d+)\s+\?\?\?(?: \((.+?) \+ \d+\))? \[0x[0-9a-fA-F]+\](.*)$')
SPINDUMP_THREAD = re.compile(r'^\s*Thread (0x[0-9a-fA-F]+)(.*?)\s+(\d+) samples?')
SAMPLE_FRAME = re.compile(r'^([\s+!:|]*?)(\d+) (.+?)  \(in (.+?)\)(?: \+ [\d,.]+)?\s+\[')
SAMPLE_THREAD = re.compile(r'^\s+(\d+) (Thread_\w+)(.*)$')

WAIT_LEAVES = (
    'mach_msg', 'semaphore_wait', 'semaphore_timedwait', '__psynch_cvwait', '__psynch_mutexwait',
    '__psynch_rw', 'kevent', '__workq_kernreturn', '__ulock_wait', 'ulock_wait', '__select',
    '__semwait_signal', 'read', '__sigsuspend', 'thread_block', 'lck_mtx_sleep', 'IOLockSleep',
    'ipc_mqueue_receive', 'waitq_', 'psynch_cvcontinue', 'ksyn_wait', 'workq_park',
    'thread_continue', 'thread_call_thread', 'IOWorkLoop', 'semaphore_wait_continue', 'usleep', 'nanosleep',
    'sleep', 'swtch_pri', 'thread_switch', 'machine_switch_context', 'thread_invoke',
)


def is_driver(binary):
    b = binary.lower()
    return 'rednavi' in b or 'libvulkan_radeon' in b or 'librn_air2spirv' in b or b.startswith('libvulkan.1')


def is_wait(symbol, tail, fmt):
    if 'running' in tail or 'runnable' in tail:
        return False
    if fmt == 'spindump' or 'blocked' in tail or 'suspended' in tail:
        return True
    name = symbol.lstrip('*_ ')
    return any(name.startswith(w.lstrip('_')) for w in WAIT_LEAVES)


def parse(path):
    """Yield (thread label, samples, [frames]) where a frame is (depth, count, symbol, binary, tail)."""
    threads = []
    current = None
    fmt = None
    with open(path, errors='replace') as handle:
        for raw in handle:
            line = raw.rstrip('\n')
            if fmt != 'sample':
                m = SPINDUMP_THREAD.match(line)
                if m:
                    fmt = 'spindump'
                    label = ('Thread %s %s' % (m.group(1), ' '.join(m.group(2).split())))[:110]
                    current = [label, int(m.group(3)), []]
                    threads.append(current)
                    continue
            if fmt != 'spindump':
                m = SAMPLE_THREAD.match(line)
                if m and '(in ' not in line:
                    fmt = 'sample'
                    current = [('%s %s' % (m.group(2), ' '.join(m.group(3).split())))[:110], int(m.group(1)), []]
                    threads.append(current)
                    continue
            if current is None:
                continue
            if fmt == 'spindump':
                if line.startswith('Process:') or line.startswith('  Binary Images:'):
                    current = None
                    continue
                m = SPINDUMP_FRAME.match(line)
                if m:
                    current[2].append((len(m.group(1)), int(m.group(2)), m.group(3), m.group(4), m.group(5)))
                    continue
                m = SPINDUMP_NOSYM.match(line)
                if m:
                    current[2].append((len(m.group(1)), int(m.group(2)), '???', m.group(3) or 'unknown', m.group(4)))
            else:
                if line.startswith('Total number in stack') or line.startswith('Sort by top of stack'):
                    current = None
                    continue
                m = SAMPLE_FRAME.match(line)
                if m:
                    current[2].append((len(m.group(1)), int(m.group(2)), m.group(3), m.group(4), ''))
    return fmt, threads


def leaves(frames):
    """Yield (self samples, stack) for every frame with samples of its own. The stack is root first."""
    stack = []          # [depth, count, symbol, binary, tail, children]
    done = []

    def close(node):
        own = node[1] - node[5]
        if own > 0:
            done.append((own, [(s[2], s[3], s[4]) for s in stack] + [(node[2], node[3], node[4])]))

    for depth, count, symbol, binary, tail in frames:
        while stack and stack[-1][0] >= depth:
            node = stack.pop()
            close(node)
        if stack:
            stack[-1][5] += count
        stack.append([depth, count, symbol, binary, tail, 0])
    while stack:
        node = stack.pop()
        close(node)
    return done


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('report')
    ap.add_argument('--top', type=int, default=25)
    ap.add_argument('--pacing')
    args = ap.parse_args()

    fmt, threads = parse(args.report)
    if not threads:
        print('no thread call trees found in %s' % args.report)
        return 1
    print('%s report, %d threads with call trees' % (fmt, len(threads)))

    under = collections.Counter()           # (state, nearest RedNavi frame or leaf binary)
    inclusive = collections.Counter()       # RedNavi symbol -> samples in which it is on the stack
    total = 0
    rows = []
    for label, samples, frames in threads:
        run = wait = drv_run = drv_wait = 0
        for own, stack in leaves(frames):
            symbol, binary, tail = stack[-1]
            waiting = is_wait(symbol, tail, fmt)
            nearest = None
            seen = set()
            for sym, bin_, _ in stack:
                if is_driver(bin_):
                    nearest = '%s (%s)' % (sym, bin_)
                    if (sym, bin_) not in seen:
                        seen.add((sym, bin_))
                        inclusive[nearest] += own
            if waiting:
                wait += own
                drv_wait += own if nearest else 0
            else:
                run += own
                drv_run += own if nearest else 0
            key = nearest if nearest else ('%s (%s)' % (symbol, binary) if waiting else '[%s]' % binary)
            under[('wait' if waiting else 'run', key)] += own
            total += own
        rows.append((run + wait, run, wait, drv_run, drv_wait, label))

    print('\nTHREADS (samples; "RedNavi" = a RedNavi, RADV or translator frame is on the stack)')
    print('%8s %8s %8s %12s %12s  %s' % ('samples', 'running', 'waiting', 'run:RedNavi', 'wait:RedNavi', 'thread'))
    for n, run, wait, drv_run, drv_wait, label in sorted(rows, reverse=True)[:args.top]:
        if n:
            print('%8d %7.0f%% %7.0f%% %11.0f%% %11.0f%%  %s' % (n, 100.0 * run / n, 100.0 * wait / n,
                                                               100.0 * drv_run / n, 100.0 * drv_wait / n, label))

    for state, title in (('run', 'RUNNING, by nearest RedNavi frame (or [binary] when none is on the stack)'),
                         ('wait', 'WAITING, by nearest RedNavi frame (or the leaf when none is on the stack)')):
        part = [(n, key) for (st, key), n in under.items() if st == state]
        subtotal = sum(n for n, _ in part) or 1
        print('\n%s: %d samples, %.0f%% of all' % (title, subtotal, 100.0 * subtotal / max(1, total)))
        for n, key in sorted(part, reverse=True)[:args.top]:
            print('%8d %5.1f%%  %s' % (n, 100.0 * n / subtotal, key[:150]))

    print('\nREDNAVI FRAMES BY INCLUSIVE SAMPLES (on the stack, running or waiting)')
    for key, n in inclusive.most_common(args.top):
        print('%8d %5.1f%%  %s' % (n, 100.0 * n / max(1, total), key[:150]))

    if args.pacing:
        samples = [json.loads(line) for line in open(args.pacing) if line.strip()]
        if len(samples) > 1:
            first, last = samples[0], samples[-1]
            hist = [last['h'][i] - first['h'][i] for i in range(5)]
            tot = sum(hist) or 1
            frames = last['frames'] - first['frames']
            vbl = last['vbl'] - first['vbl']
            print('\nPACING over the same %.1f s: new frame on %d of %d refreshes (%.0f%%); intervals on time %.0f%%, '
                  '2 refreshes %.0f%%, 3+ refreshes %.0f%%; display-path misses %d; soft max seen %s MHz' % (
                      last['t'] - first['t'], frames, vbl, 100.0 * frames / max(1, vbl),
                      100.0 * (hist[0] + hist[1]) / tot, 100.0 * hist[3] / tot, 100.0 * hist[4] / tot,
                      last['bad'] - first['bad'], sorted({s['mhz'] for s in samples if s.get('mhz')})))
    return 0


if __name__ == '__main__':
    sys.exit(main())
