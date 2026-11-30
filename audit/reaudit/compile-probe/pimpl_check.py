import re, collections
txt = open('src/core/pipeline/autoremesher.h', encoding='utf-8', errors='replace').read()
body = txt[txt.index('class AutoRemesher {'):]
priv = body[body.index('private:'):]
priv = priv[:priv.index('\n};')]
lines = [l.strip() for l in priv.splitlines()]
fields = [l for l in lines if l.endswith(';') and '(' not in l]
named = [l for l in fields if re.search(r'\bm_\w+', l)]
print('private section statements ending in ";":', len(fields))
print('  of which m_-prefixed data members:', len(named))
print('  nested struct members (DecimationStats/StageTime):', len(fields)-len(named))
print('public method declarations/definitions:', len([l for l in body[body.index('public:'):body.index('private:')].splitlines() if '(' in l and not l.strip().startswith('//')]))
print()
# which project value types are stored inline as members -> which modules the public header must include
mods = {}
for m in ['geom','cover','extract','param','field','base','numeric','pipeline']:
    import glob, os
    for h in glob.glob('src/core/%s/*.h' % m):
        for name in re.findall(r'^(?:struct|class)\s+(\w+)', open(h, encoding='utf-8', errors='replace').read(), re.M):
            mods.setdefault(name, m)
used = collections.Counter()
for l in fields:
    for name, m in mods.items():
        if re.search(r'\b%s\b' % re.escape(name), l):
            used[m] += 1
            break
print('member statements by owning module of the first matched type:', dict(used))
print()
print('direct #include of project headers in autoremesher.h:')
for l in txt.splitlines():
    if l.startswith('#include'):
        print('  ', l)
print()
print('lines:', len(txt.splitlines()))
print('PIMPL markers (unique_ptr<Impl>, struct Impl, pImpl):', len(re.findall(r'unique_ptr<\s*\w*Impl|struct Impl|pImpl|d_ptr', txt)))
