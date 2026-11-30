import os, re, glob, collections

def target_path(inc, owner):
    if inc.startswith('core/'):
        return 'src/' + inc
    if inc.startswith('AutoRemesher/'):
        return 'include/' + inc
    if inc.startswith('../'):
        return os.path.normpath(os.path.join(os.path.dirname(owner), inc)).replace(os.sep, '/')
    return None

def deref(path):
    """If path is a forwarding shell, return the real header it forwards to."""
    for _ in range(3):
        if not os.path.exists(path):
            return path
        lines = [l for l in open(path, encoding='utf-8', errors='replace').read().splitlines() if l.startswith('#include')]
        if not lines:
            return path
        m = re.search(r'[<"]([^>"]+)[>"]', lines[0])
        if not m:
            return path
        nxt = target_path(m.group(1), path)
        if not nxt or nxt == path:
            return path
        path = nxt
    return path

def module_of(path):
    parts = path.split('/')
    if len(parts) >= 4 and parts[0] == 'src' and parts[1] == 'core':
        return parts[2]
    return None

fanin = collections.defaultdict(set)
edges = 0
for p in glob.glob('src/**/*.cpp', recursive=True) + glob.glob('src/**/*.h', recursive=True):
    p = p.replace(os.sep, '/')
    txt = open(p, encoding='utf-8', errors='replace').read()
    for inc in re.findall(r'#include\s+[<"]([^>"]+)[>"]', txt):
        tgt = target_path(inc, p)
        if tgt and os.path.exists(tgt):
            edges += 1
            real = deref(tgt)
            mod = module_of(real)
            if mod:
                fanin[real].add(p.split('/')[2] if p.count('/') >= 3 else '?')

shared = {k: v for k, v in fanin.items() if len(v) >= 2}
print('distinct project include edges:', edges)
print('project headers included by >=2 modules:', len(shared))
for k, v in sorted(shared.items(), key=lambda kv: (-len(kv[1]), kv[0]))[:10]:
    print('   %-42s %d modules: %s' % (k, len(v), ','.join(sorted(v))))
print('all core headers:', len(glob.glob('src/core/*/*.h')))
