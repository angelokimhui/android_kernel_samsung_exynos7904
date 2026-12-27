#!/usr/bin/env python3
"""Prepare source mtimes so an out-of-tree kernel build can reuse cached objects.

Cached files under out/ are touched to the current time by the workflow (after
apt installed system headers). Unchanged tracked source files get 2000-01-01
(older than cached objects and system headers, so make skips them); changed/new
files get the current time after the out/ touch (newer than cached objects, so
make rebuilds them). A manifest of git blob hashes is saved as build-meta.json.
"""
import json
import os
import subprocess
import time

OUT = 'out'
META = 'build-meta.json'
T_UNCHANGED = 946684800   # 2000-01-01 UTC
T_CHANGED = time.time() + 1

incremental = os.path.isdir(OUT) and os.path.exists(META)
if os.path.isdir(OUT) and not os.path.exists(META):
    print('out/ exists without build-meta.json; clearing out/')
    subprocess.check_call(['rm', '-rf', OUT])

old = {}
if incremental:
    with open(META) as f:
        data = json.load(f)
    old = {x['path']: x['sha'] for x in data.get('files', [])}

raw = subprocess.check_output(['git', 'ls-files', '-s', '-z'])
cur = {}
for rec in raw.split(b'\0'):
    if not rec:
        continue
    info, path = rec.split(b'\t', 1)
    parts = info.split()
    if len(parts) < 2:
        continue
    sha = parts[1].decode()
    p = path.decode()
    cur[p] = sha
    if os.path.exists(p):
        t = T_UNCHANGED if (incremental and old.get(p) == sha) else T_CHANGED
        os.utime(p, (t, t))

unchanged = sum(1 for p, s in cur.items() if incremental and old.get(p) == s)
print('mtime manifest: incremental=%s tracked=%d unchanged=%d changed/new=%d' %
      (incremental, len(cur), unchanged, len(cur) - unchanged))

with open(META, 'w') as f:
    json.dump({'files': [{'path': p, 'sha': s} for p, s in cur.items()]}, f)
