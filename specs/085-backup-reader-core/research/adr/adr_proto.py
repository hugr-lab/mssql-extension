import struct,sys,collections,subprocess
v=sys.argv[1]; R="work/ae%s/"%v
B=R+"table_kinds_full.bak"; raw=open(B,"rb").read()
out=subprocess.run(["build/release/duckdb","-no-agent","-csv","-noheader","-c","SET memory_limit='16GB'; SELECT context, hex(record) FROM mssql_backup_transaction_records('%s') WHERE operation='LOP_XACT_CKPT' ORDER BY lsn;"%B],capture_output=True,text=True).stdout
ab=set(); nested={}
for l in out.splitlines():
    c,_,h=l.partition(','); b=bytes.fromhex(h)
    if c=="LCX_0x16": ab={int.from_bytes(b[i:i+8],'little') for i in range(28,len(b)-79,80)}
    if c=="LCX_0x26":
        nested={int.from_bytes(b[i:i+8],'little'):b[i:i+80].hex() for i in range(28,len(b)-79,80)}
print("aborted",sorted(ab)); print("nested",nested)
pages={}
for p in range(0,len(raw)-8191,512):
    if raw[p]!=1 or raw[p+1]!=1: continue
    pid,f=struct.unpack_from("<IH",raw,p+32); sl=struct.unpack_from("<H",raw,p+22)[0]; fr=struct.unpack_from("<H",raw,p+30)[0]
    if f==1 and 0<sl<1000 and fr<=8192: pages.setdefault(pid,[]).append(p)
def body_end(r):
    nf=struct.unpack_from("<H",r,2)[0]; nc=struct.unpack_from("<H",r,nf)[0]; e=nf+2+(nc+7)//8; vs=[]
    if r[0]&0x20:
        nv=struct.unpack_from("<H",r,e)[0]; vs=[struct.unpack_from("<H",r,e+2+2*i)[0]&0x7fff for i in range(nv)]; st=e+2+2*nv
        return (vs[-1] if vs else st),st,vs
    return e,e,vs
stat=collections.Counter(); subs=collections.Counter()
def pvs(pid,slot):
    for p in pages.get(pid,[]):
        o=struct.unpack_from("<H",raw,p+8192-2*(slot+1))[0]; r=raw[p+o:p+8192]
        e,st,vs=body_end(r); return r[4:struct.unpack_from("<H",r,2)[0]],r[st:vs[-1]]
    raise KeyError((pid,slot))
def nested_aborted(xid,sub):
    if xid not in nested: return False
    b=bytes.fromhex(nested[xid]); lo,hi=NR(b); return lo<=sub<=hi
def NR(b):
    w=struct.unpack("<20I",b); i=[k for k in range(len(w)) if w[k]==3 and w[k+1]==6]; return (w[i[0]],w[i[0]+1])
def resolve(r,depth=0):
    if not r[0]&0x40: return r
    if (r[0]>>1)&7==7: t=1; ghost=True
    else: t=body_end(r)[0]; ghost=(r[0]>>1)&7 in(5,6)
    pg,f,sl=struct.unpack_from("<IHH",r,t); xid=int.from_bytes(r[t+8:t+14],"little"); kind=f&0xf
    fx=None
    if kind==1 and sl==0xfffc: fx=0; sub=pg; stat['in-row delete F=%s'%hex(f)]+=1
    elif kind==1:
        fx,old=pvs(pg&0x7fffffff,sl); push,tran,subp=struct.unpack_from("<qqi",fx,0); subs[(xid,push,subp)]+=1; sub=subp
    else: sub=pg
    if not(xid in ab or nested_aborted(xid,sub)): return None if ghost else r
    stat[(depth,kind)]+=1
    if kind==3: return None
    if kind==1 and fx==0: return bytes([r[0]&~0x4e&0xff])+r[1:t]
    if kind==1: return resolve(old,depth+1)
    if kind==2:
        n,nl,ol,no,oo=struct.unpack_from("<IIIHH",r,t+14); assert n==1,n
        old=r[t+34:t+34+ol]; assert no==oo
        return bytes([r[0]&~0x4e&0xff])+(r[:no]+old+r[no+nl:t])[1:]
    raise Exception(kind)
names=['a_small','a_key','a_heap','a_multi','a_save','a_after','a_wide']
npg=collections.Counter(struct.unpack_from("<I",raw,ps[0]+24)[0] for ps in pages.values())
starts=[o for o in npg if all(npg[o+k]>=40 for k in range(7))]; print("object id starts",starts)
tabs={starts[0]+k:n for k,n in enumerate(names)}
objs=collections.Counter()
res=collections.defaultdict(lambda:[0,0,0,0])
for pid,ps in pages.items():
    p=ps[0]; ob=struct.unpack_from("<I",raw,p+24)[0]
    if ob not in tabs: continue
    if len(ps)>1: stat["dup page"]+=1
    for s in range(struct.unpack_from("<H",raw,p+22)[0]):
        o=struct.unpack_from("<H",raw,p+8192-2*(s+1))[0]
        if not o: continue
        r=raw[p+o:p+8192]
        if (r[0]>>1)&7 in(2,): continue
        q=resolve(r)
        if q is None: continue
        i,val=struct.unpack_from("<ii",q,4); e,st,vs=body_end(q); a=res[tabs[ob]]; ln=(vs[0]-st) if vs else 0
        a[0]+=1;a[1]+=val;a[2]+=ln;a[3]+=i
srv={}
for l in open("work/ae_gen_%s.log"%v):
    f=l.strip().split("|")
    if f[0]=="SRV" and f[1]=="full": srv[f[2]]=[int(x) for x in f[3:7]]
for t in tabs.values(): print(t,"OK" if res[t]==srv[t] else "DIFF",res[t],srv[t])
print("steps (depth,kind):",dict(stat)); print("subids:",dict(subs.most_common(8)))
