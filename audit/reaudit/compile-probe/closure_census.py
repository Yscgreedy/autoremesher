import re, collections, sys

path = sys.argv[1] if len(sys.argv) > 1 else '/tmp/consumer.d'
d = open(path, encoding='utf-8', errors='replace').read()
d = d.replace(chr(92) + chr(10), ' ')
xs = [x for x in re.split(r'\s+', d.split(':', 1)[1]) if x.strip()]
c = collections.Counter()
names = collections.Counter()
for x in xs:
    y = x.replace('E:/AI/autoremesher/', '').replace(chr(92), '/')
    if 'thirdparty/eigen' in y:
        k = 'eigen'
    elif 'thirdparty/tbb' in y:
        k = 'tbb'
    elif 'meshoptimizer' in y:
        k = 'meshopt'
    elif 'isotropicremesher' in y:
        k = 'iso'
    elif y.startswith('src/') or y.startswith('include/'):
        k = 'project'
    else:
        k = 'system'
    c[k] += 1
    if k in ('project', 'tbb', 'meshopt', 'iso'):
        names[y] += 1
print('closure of', path)
print(dict(c), 'total', sum(c.values()))
for n in sorted(names):
    print('  ', n)
