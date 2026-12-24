// SPDX-License-Identifier: BSD-3-Clause
// Called once at module load, before installing any WebRTC overrides. Check
// the current CPU each time, since a macOS installation can move between hosts.
function supportsNativeKrisp() {
    if (process.platform !== 'darwin' || process.arch !== 'x64') return false;
    try {
        // Some boot configurations report an Intel vendor on a Ryzen system.
        const model = require('os').cpus()[0]?.model || '';
        if (/\b(?:AMD|Ryzen|EPYC)\b/i.test(model)) return false;
        const cpu = require('child_process').execFileSync('/usr/sbin/sysctl', [
            '-n', 'machdep.cpu.vendor', 'hw.optional.sse4_1', 'hw.optional.avx2_0',
        ], { encoding: 'utf8', timeout: 1000, stdio: ['ignore', 'pipe', 'ignore'] });
        return cpu.trim() === 'GenuineIntel\n1\n1';
    } catch {
        // A restricted renderer or a missing feature must not reintroduce the loop.
        return false;
    }
}
