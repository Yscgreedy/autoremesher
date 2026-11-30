import os, re, glob, collections

MODS = ['base', 'geom', 'numeric', 'field', 'cover', 'param', 'extract', 'pipeline']
rank = {m: i for i, m in enumerate(MODS)}

files = [p.replace(os.sep, '/') for p in glob.glob('src/core/*/*.h') + glob.glob('src/core/*/*.cpp')]
M = collections.Counter()
edges = collections.defaultdict(set)


def shell_target(inc):
    shell = 'include/' + inc
    if not os.path.exists(shell):
        return None
    for line in open(shell, encoding='utf-8', errors='replace').read().splitlines():
        if line.startswith('#include'):
            m = re.search(r'[<"]([^>"]+)[>"]', line)
            if m and 'core/' in m.group(1):
                return m.group(1).split('core/')[1].split('/')[0]
    return None


for p in files:
    parts = p.split('/')
    if len(parts) < 4:
        continue
    fm = parts[2]
    txt = open(p, encoding='utf-8', errors='replace').read()
    for inc in re.findall(r'#include\s+[<"]([^>"]+)[>"]', txt):
        tm = None
        if inc.startswith('core/') and inc.count('/') >= 2:
            tm = inc.split('/')[1]
        elif inc.startswith('AutoRemesher/'):
            tm = shell_target(inc)
        if tm and tm != fm and tm in MODS:
            M[(fm, tm)] += 1
            edges[(fm, tm)].add(os.path.basename(p) + ' -> ' + inc)

print('files scanned:', len(files))
print('direct module->module header edges:')
for fm in MODS:
    d = sorted([(tm, c) for (a, tm), c in M.items() if a == fm], key=lambda x: rank[x[0]])
    print('  %-8s -> %s' % (fm, ', '.join('%s(%d)' % (k, v) for k, v in d) or '(none)'))
print()
print('up-layer edges (module includes a later module):')
ups = [(a, b) for (a, b) in M if rank[b] > rank[a]]
for a, b in sorted(ups, key=lambda ab: (rank[ab[0]], rank[ab[1]])):
    print('  %s -> %s x%d  e.g. %s' % (a, b, M[(a, b)], sorted(edges[(a, b)])[0]))
print('total cross-module edges:', sum(M.values()), '| up-layer:', len(ups))
