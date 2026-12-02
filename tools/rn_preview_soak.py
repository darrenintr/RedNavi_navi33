#!/usr/bin/env python3
"""Run the RX 7600 mixed-client Preview acceptance workload on a running boot."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import filecmp
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import subprocess
import tempfile
import threading
import time


SYSTEM_BUNDLE = Path('/Library/GPUBundles/RedNaviMTLDriver.bundle')
CODECS = ('h264', 'hevc', 'av1', 'vp9')
NO_RECLAIM = ('close_quarantined_bos', 'vmid_tainted', 'fail')


def output(*command):
    return subprocess.check_output(command, text=True).strip()


def digest(path):
    sha = hashlib.sha256()
    with path.open('rb') as source:
        for block in iter(lambda: source.read(1024 * 1024), b''):
            sha.update(block)
    return sha.hexdigest()


def registry(*match):
    data = subprocess.check_output(('/usr/sbin/ioreg', '-a', '-r', '-d', '1', *match), timeout=10)
    entries = plistlib.loads(data)
    if len(entries) != 1:
        raise ValueError(f'expected one IORegistry entry for {match}, got {len(entries)}')
    return entries[0]


def sample(smu_reader):
    probe = registry('-n', 'RedNaviProbe')
    accel = registry('-c', 'RedNaviAccel2')
    names = ('navi33-vm', 'navi33-smu-gov', 'navi33-gart-pool', 'navi33-display')
    result = {name: probe[name] for name in names}
    result['display'] = {name: value for name, value in accel.items()
                         if name.startswith('rednavi-accel2-')}
    result['windowserver'] = output('/usr/bin/pgrep', '-x', 'WindowServer')
    result['boot_session'] = output('/usr/sbin/sysctl', '-n', 'kern.bootsessionuuid')
    # The IORegistry metrics property is a boot snapshot. The control client
    # queries the SMU afresh without creating a GPU VM or changing clocks.
    metrics = subprocess.check_output([smu_reader], text=True, timeout=10)
    fields = (('counter', r'\(ok\) metrics_cnt=(\d+) valid=0x[0-9a-f]+ rc=\(0,'),
              ('edge_c', r'edge=(\d+) hotspot='), ('hotspot_c', r'hotspot=(\d+) mem='),
              ('socket_w', r'Power\(W\): socket=(\d+) board='), ('board_w', r'board=(\d+) \| Volt'))
    result['smu'] = {}
    for name, pattern in fields:
        match = re.search(pattern, metrics)
        if not match:
            raise ValueError(f'cannot read live SMU {name}: {metrics}')
        result['smu'][name] = int(match[1])
    return result


def check_sample(current, initial, max_hotspot):
    vm = current['navi33-vm']
    smu = current['smu']
    gov = current['navi33-smu-gov']
    display = current['display']
    mode = current['navi33-display']
    for key in ('boot_session', 'windowserver'):
        if current[key] != initial[key]:
            raise ValueError(f'{key} changed during the run')
    if vm['ack_ok'] != 1 or any(vm[name] for name in NO_RECLAIM):
        raise ValueError('VM invalidation, taint or quarantine invariant failed')
    if gov['smu_errors']:
        raise ValueError('SMU governor reported an error')
    if smu['hotspot_c'] >= max_hotspot:
        raise ValueError(f"hotspot reached {smu['hotspot_c']} C (limit {max_hotspot} C)")
    if (mode['width'], mode['height'], mode['transport']) != (1920, 1080, 'HDMI') or \
            not mode['timing_valid'] or not 59500 <= mode['refresh_millihz'] <= 60500:
        raise ValueError('scanout left the 1920 x 1080 HDMI 60 Hz Preview mode')
    flips = 'rednavi-accel2-dcn-flips'
    if not display['rednavi-accel2-display-ready'] or display[flips] < initial['display'][flips]:
        raise ValueError('display lost readiness or reset its direct scanout counter')


def run_client(log, args, env, dest=None):
    with log.open('wb') as stderr:
        stdout = dest if dest is not None else stderr
        subprocess.run(args, env=env, stdout=stdout, stderr=stderr, check=True, timeout=60)


def workload(args, source, bundle, live_vk, env, stop, kind):
    log = args.out / f'{kind}.log'
    iteration = 0
    while not stop.is_set():
        started = time.monotonic()
        if kind == 'graphics':
            if iteration % 2:
                command = [args.build_dir / 'mtl_init_harness', bundle]
                settings = {'RN_HAZARD_GRAPH_TEST': '1', 'RN_MTL_ASYNC_FRAMES': '1'}
            else:
                command = [args.build_dir / 'ca_renderer_test', bundle, args.out / 'composite.png']
                settings = {'RN_COMPOSITE_FRAMES': '120', 'RN_COMPOSITE_ASSET_LAYERS': '16'}
            run_client(log, command, env | settings)
            label = 'hazard-graph' if iteration % 2 else 'composite'
        else:
            codec = CODECS[iteration % len(CODECS)]
            mode = ['--cpu-output'] if iteration // len(CODECS) % 2 else []
            path = args.out / 'decode.yuv'
            with path.open('wb') as dest:
                run_client(log, [args.decoder, *mode, live_vk, source[codec]],
                           env | {'RN_VK_DIR': str(live_vk)}, dest)
            if not path.stat().st_size or not filecmp.cmp(path, args.vectors / f'{codec}.reference.yuv', shallow=False):
                raise ValueError(f'{codec} decoded bytes differ from the software reference')
            label = f'{codec}:{"cpu" if mode else "direct"}'
        elapsed = time.monotonic() - started
        iteration += 1
        with (args.out / f'{kind}.jsonl').open('a') as progress:
            print(json.dumps({'test': label, 'start': started, 'end': started + elapsed}), file=progress)
        if kind == 'video':
            # Keep the clients overlapping while leaving room for the desktop.
            stop.wait(max(0, 1 - elapsed))
    return iteration


def measure_overlap(graphics_log, video_log):
    graphics, video = ([json.loads(line) for line in log.read_text().splitlines()]
                       for log in (graphics_log, video_log))
    if not graphics or not video:
        raise ValueError('both clients must complete work')
    start = max(graphics[0]['start'], video[0]['start'])
    end = min(graphics[-1]['end'], video[-1]['end'])
    simultaneous = 0.0
    gfx, vid = iter(graphics), iter(video)
    a, b = next(gfx), next(vid)
    while a and b:
        simultaneous += max(0, min(a['end'], b['end']) - max(a['start'], b['start']))
        if a['end'] <= b['end']:
            a = next(gfx, None)
        else:
            b = next(vid, None)
    if simultaneous == 0:
        raise ValueError('graphics and video never ran concurrently')
    return end - start, simultaneous


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('build-dir', 'decoder', 'smu-metrics', 'vectors', 'out'):
        parser.add_argument(f'--{name}', type=lambda p: Path(p).resolve(), required=True)
    parser.add_argument('--seconds', type=int, default=3600)
    parser.add_argument('--max-hotspot', type=int, required=True, help='stop at this hotspot temperature in C')
    args = parser.parse_args()
    if args.seconds < 1 or args.max_hotspot < 1:
        parser.error('seconds and max-hotspot must be positive')
    args.out.mkdir(parents=True, exist_ok=False)
    bundle = args.build_dir / 'Offscreen' / 'RedNaviMTLDriver.bundle'
    live_vk = SYSTEM_BUNDLE / 'Contents/Resources/vk'
    test_vk = bundle / 'Contents/Resources/vk'
    vectors = {codec: args.vectors / f'{codec}.mp4' for codec in CODECS}

    artifacts = [args.build_dir / 'mtl_init_harness', args.build_dir / 'ca_renderer_test',
                 args.decoder, args.smu_metrics]
    for plugin in (SYSTEM_BUNDLE, bundle):
        subprocess.run(['/usr/bin/codesign', '--verify', '--deep', '--strict', plugin], check=True)
        artifacts.append(plugin / 'Contents/MacOS/RedNaviMTLDriver')
    libraries = ('libvulkan_radeon.dylib', 'librn_air2spirv.dylib')
    for library in libraries:
        artifacts.extend((live_vk / library, test_vk / library))
        if digest(live_vk / library) != digest(test_vk / library):
            raise ValueError(f'installed and offscreen {library} differ')
    artifacts.extend(vectors.values())
    artifacts.extend(args.vectors / f'{codec}.reference.yuv' for codec in CODECS)
    loaded = output('/usr/bin/kmutil', 'showloaded', '--list-only')
    identity = {
        'git_commit': output('git', 'rev-parse', 'HEAD'),
        'macos_build': output('/usr/bin/sw_vers', '-buildVersion'),
        'boot_args': output('/usr/sbin/sysctl', '-n', 'kern.bootargs'),
        'kexts': [line.strip() for line in loaded.splitlines() if re.search(r'org\.rednavi\.', line)],
        'sha256': {str(path): digest(path) for path in artifacts},
    }
    (args.out / 'identity.json').write_text(json.dumps(identity, indent=2) + '\n')
    initial = sample(args.smu_metrics)
    check_sample(initial, initial, args.max_hotspot)
    stop = threading.Event()
    with tempfile.TemporaryDirectory(prefix='rn-preview-cache-') as cache:
        env = {key: value for key, value in os.environ.items()
               if not key.startswith(('RN_', 'DYLD_', 'VK_', 'MESA_', 'RADV_'))}
        env.update(RN_METAL_COMPUTE='1', RN_VK_DIR=str(test_vk), RN_AIR_CACHE_DIR=cache)
        with ThreadPoolExecutor(max_workers=2) as pool, (args.out / 'telemetry.jsonl').open('w') as log:
            clients = [pool.submit(workload, args, vectors, bundle, live_vk, env, stop, kind)
                       for kind in ('graphics', 'video')]
            started = time.monotonic()
            try:
                while True:
                    elapsed = time.monotonic() - started
                    current = sample(args.smu_metrics)
                    print(json.dumps({'seconds': elapsed, **current}), file=log, flush=True)
                    check_sample(current, initial, args.max_hotspot)
                    for client in clients:
                        if client.done():
                            client.result()
                    # Allow each client to complete a checked iteration beyond the target.
                    if elapsed >= args.seconds + 20:
                        break
                    time.sleep(min(10, args.seconds + 20 - elapsed))
            finally:
                stop.set()
            graphics, video = (client.result() for client in clients)
    duration, simultaneous = measure_overlap(args.out / 'graphics.jsonl', args.out / 'video.jsonl')
    if duration < args.seconds:
        raise ValueError(f'overlap {duration:.1f}s below {args.seconds}s target')
    report = {'mixed_window_seconds': round(duration, 2), 'simultaneous_client_seconds': round(simultaneous, 2),
              'graphics_iterations': graphics, 'video_vectors': video}
    (args.out / 'result.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report))


if __name__ == '__main__':
    main()
