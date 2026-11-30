import os, re, glob, json

mods = ['base','geom','numeric','field','cover','param','extract','pipeline']
print('module   cpp  headers  LOC(cpp)  LOC(h)  public shells')
tot = [0,0,0,0]
for m in mods:
    cpps = glob.glob('src/core/%s/*.cpp' % m)
    hs = glob.glob('src/core/%s/*.h' % m)
    lc = sum(len(open(p, encoding='utf-8', errors='replace').read().splitlines()) for p in cpps)
    lh = sum(len(open(p, encoding='utf-8', errors='replace').read().splitlines()) for p in hs)
    shells = []
    for s in glob.glob('include/AutoRemesher/*'):
        txt = open(s, encoding='utf-8', errors='replace').read()
        if '/src/core/%s/' % m in txt or 'core/%s/' % m in txt:
            shells.append(os.path.basename(s))
    print('%-8s %3d  %7d  %8d  %6d  %s' % (m, len(cpps), len(hs), lc, lh, ','.join(shells)))
    tot[0]+=len(cpps); tot[1]+=len(hs); tot[2]+=lc; tot[3]+=lh
print('TOTAL    %3d  %7d  %8d  %6d' % tuple(tot))

# closure of the public entry TU
d = open('build/reaudit-consumer/deps/src_cli_main.cpp.d', encoding='utf-8', errors='replace').read().replace('\\\n',' ')
deps = [x for x in re.split(r'\s+', d.split(':',1)[1]) if x.strip()]
roots = {'include/AutoRemesher':0, 'src/core':0, 'thirdparty/eigen':0, 'thirdparty/tbb':0,
         'thirdparty/meshoptimizer':0, 'thirdparty/isotropicremesher':0, 'system':0}
for x in deps:
    y = x.replace('E:/AI/autoremesher/','').replace('E:\\AI\\autoremesher\\','')
    for k in roots:
        if k in y:
            roots[k]+=1
            break
    else:
        roots['system']+=1
print()
print('closure of src/cli/main.cpp (the TU that includes <AutoRemesher/AutoRemesher>):')
for k,v in roots.items():
    print('  %-32s %d' % (k, v))
print('  total headers:', sum(roots.values()))
