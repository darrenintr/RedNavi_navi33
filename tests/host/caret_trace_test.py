# SPDX-License-Identifier: BSD-3-Clause
"""Compare the normal and offscreen builds of the same mock GPU workload."""
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import tempfile


def run(binary, output=None):
    env = os.environ.copy()
    env.pop('RN_PROFILE_PIPELINE', None)
    env.pop('RN_CARET_TRACE_FILE', None)
    if output is not None:
        env['RN_CARET_TRACE_FILE'] = str(output)
    result = subprocess.run([binary], env=env, capture_output=True, text=True)
    assert result.returncode == 0, result.stderr
    return result.stderr


normal, diagnostic = sys.argv[1:]
with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / 'params.log'
    run(normal, path)
    assert not path.exists(), 'normal build must not implement this switch'
    assert 'rn_caret:' not in run(diagnostic)
    run(diagnostic, path)
    assert stat.S_IMODE(path.stat().st_mode) & 0o077 == 0
    text = path.read_text()
    assert 'cannot create new trace file' in run(diagnostic, path)
    assert path.read_text() == text, 'never append to or replace an existing file'

lines = text.splitlines()
assert 0 < len(lines) <= 4096 and not re.search(r'\b0x[0-9a-fA-F]+', text)
passes = {}
for line in lines:
    key, event, *fields = line.split()
    assert key.startswith('pass=') and key[5:].isdigit()
    info = dict(field.split('=', 1) for field in fields)
    passes.setdefault(key, []).append((event, info))

refreshes = set()
precleared = set()
descriptors = set()
for events in passes.values():
    assert events[0][0] == 'begin' and events[-1][0] == 'end'
    copies = [item for kind, item in events if kind == 'snapshot']
    if copies:
        target = next(item for kind, item in events if kind == 'target')
        physical = next(item for kind, item in events if kind == 'attachment')
        assert target['image'] == physical['image'] and physical['scratch'] == '0'
        assert physical['begin_load'] == 'load' and target['load'] in ('load', 'clear')
        assert physical['preclear'] == ('1' if target['load'] == 'clear' else '0')
        assert len({copy['image'] for copy in copies}) == 1
        assert any(kind == 'plan' and item['snapshot_eligible'] == '1' for kind, item in events)
        descriptors.update(item['descriptors'] for kind, item in events if kind == 'draw' and item['feedback'] == '1')
        for copy in copies:
            assert copy['source'] == target['image'] and copy['image'] not in ('0', target['image'])
            assert any(kind == 'draw' and item['d'] == copy['d'] and item['feedback'] == '1'
                       for kind, item in events)
            assert any(kind == 'binding' and item['d'] == copy['d'] and item['kind'] == '1'
                       and item['image'] == target['image'] and item['gen'] == target['gen'] for kind, item in events)
        sequence = tuple(int(copy['d']) for copy in copies)
        if target['load'] == 'clear':
            precleared.add(sequence)
        else:
            refreshes.add(sequence)
    assert not any(kind == 'attachment' and item['scratch'] == '1' for kind, item in events), \
        'clear-scratch redirect is disabled; clear+sample passes must pre-clear and snapshot'
assert {(0, 1, 2), (1, 3), (1,)} <= refreshes, refreshes
assert {(0,), (0, 1), (1,)} <= precleared, precleared
assert {'sets', 'push_fragment', 'buffer'} <= descriptors, descriptors
assert ' clear_only ' in text and 'begin_load=load begin_store=store preclear=1' in text
assert 'viewport=0,30,24,-30,0,1 scissor=10,12,14,18' in text
assert 'face=front ref=0 compare=2 read=85 write=170' in text
assert 'gen=1 size=64x64' in text and 'restart=1 feedback=1' in text
assert ' blend d=0 slot=0 ' in text
assert 'command d=0 op=vkCmdDraw count=3 instances=1' in text
assert 'op=vkCmdDrawIndexedIndirect' in text
assert all('count=' not in line for line in lines if ' command ' in line and 'Indirect' in line)
print('Offscreen-only caret trace: exclusive file, pass state, clips, stencil, scratch and image reuse: PASS')
