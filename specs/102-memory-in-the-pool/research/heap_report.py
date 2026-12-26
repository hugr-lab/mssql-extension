import sys,subprocess,collections,re
def dem(names):
    r=subprocess.run(['c++filt','-n'],input='\n'.join(names),capture_output=True,text=True).stdout.split('\n')
    return dict(zip(names,r))
f=open(sys.argv[1],errors='replace'); top=int(sys.argv[2]) if len(sys.argv)>2 else 14; col=0 if (sys.argv[3:]or['peak'])[0]=='peak' else 2
h=f.readline().split(); peak,small,end=int(h[1]),int(h[3]),int(h[5]); rows=[]; names=set()
for l in f:
    p=l.rstrip('\n').split('\t'); a=p[0].split(); v=[int(x) for x in a[1:4]]
    if v[col]>0: rows.append((v[col],v[1],p[1:])); names.update(p[1:])
names=list(names); d=dem(names)
short=lambda s: re.sub(r'\(.*','',re.sub(r'<.*?>','',s)).replace('duckdb::','')
OURS=re.compile(r'duckdb::(mssql|tds|backup|encoding|MSSQL|Mssql|BCP|Tds)|MSSQL|mssql|BCPWriter|BCPRow|^duckdb::(Bulk|Table?Scan)')
POOL=re.compile(r'BufferManager|BlockManager|BufferPool|BufferAllocator|BlockAllocator|ExternalFileCache|CachingFile|CreateBuffer|ConstructManagedBuffer|FileBuffer')
cls=collections.Counter(); g=collections.Counter(); c=collections.Counter()
for b,n,s in rows:
    s=[d[x] for x in s]; o=[x for x in s if OURS.search(x)]
    k='pool' if any(POOL.search(x) for x in s[:14]) else ('ours' if o else 'other')
    if k=='ours' and any('Allocator::' in x for x in s[:s.index(o[0])]): k='dalloc'
    if k in('ours','dalloc'):
        i=next(i for i,x in enumerate(s) if OURS.search(x)); inner=[short(x) for x in s[:i] if not re.match(r'(std::|void |_?operator|\?|_Zn|malloc|_malloc|[a-z]{1,3}_$)',x)][-1:]
        key=' < '.join([short(x) for x in o[:3]])+('  via '+inner[0] if inner else '')
    elif k=='pool': key='(pool)'
    else: key=' < '.join([short(x) for x in s if not re.match(r'(std::|void |_?operator|_Zn|malloc|_malloc|[a-z]{1,3}_$)',x)][:3])
    cls[k]+=b; g[(k,key)]+=b; c[(k,key)]+=n
print(f"peak {peak/1e6:.1f} MB, small {small/1e6:.1f}, end {end/1e6:.1f} | "+', '.join(f"{k} {v/1e6:.1f}" for k,v in cls.most_common()))
for (k,key),b in g.most_common(top): print(f"  {b/1e6:8.2f} MB {c[(k,key)]:7d} {k:6} {key[:230]}")
