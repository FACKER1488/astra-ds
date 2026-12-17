import json, sys

def walk(layers, depth):
    for l in layers:
        ty = l.get('ty')
        nm = l.get('nm')
        print('  ' * depth + 'layer ty=%s nm=%s' % (ty, nm))
        ks = l.get('ks')
        if ks:
            print('  ' * (depth + 1) + 'ks: ' + json.dumps(ks, ensure_ascii=False))
        sub = l.get('shapes')
        if sub:
            print('  ' * (depth + 1) + 'shapes: ' + json.dumps(sub, ensure_ascii=False)[:400])
        cl = l.get('c') or (l.get('items') if ty == 4 else None)
        if cl:
            for c in cl:
                if isinstance(c, dict) and 'layers' in c:
                    walk(c['layers'], depth + 2)

p = sys.argv[1]
d = json.load(open(p, encoding='utf-8'))
print('fr:', d.get('fr'), 'ip:', d.get('ip'), 'op:', d.get('op'))
walk(d['layers'], 1)
