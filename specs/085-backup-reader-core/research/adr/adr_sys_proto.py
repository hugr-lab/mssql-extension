import struct,sys,collections,subprocess
v=sys.argv[1]; R="work/af%s/"%v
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

npg=collections.Counter(); tags=collections.defaultdict(collections.Counter); err=collections.Counter()
W={34:'sysschobjs',41:'syscolpars',5:'sysrowsets',7:'sysallocunits',3:'sysrscols',54:'sysidxstats',55:'sysiscols',60:'sysobjvalues'}
now=collections.defaultdict(dict); fixed=collections.defaultdict(dict)
def key(ob,r):
    e,st,vs=body_end(r); nm=r[st:vs[0]].decode('utf-16le','replace') if vs else ''
    if ob==34: return struct.unpack_from("<i",r,4)[0],nm
    return struct.unpack_from("<ihi",r,4),(nm,r[14])
for pid,ps in pages.items():
    p=ps[0]; ob=struct.unpack_from("<I",raw,p+24)[0]
    if ob not in W: continue
    if raw[p+3]!=0: continue   # leaf only
    npg[ob]+=1
    if len(ps)>1: err['dup page']+=1
    for i in range(struct.unpack_from("<H",raw,p+22)[0]):
        o=struct.unpack_from("<H",raw,p+8192-2*(i+1))[0]
        if not o: continue
        r=raw[p+o:p+8192]; ty=(r[0]>>1)&7
        if ty not in(0,1,5,6,7) or ty==3: continue
        if not r[0]&0x40: tags[ob]['no tag']+=1
        else:
            t=1 if ty==7 else body_end(r)[0]; pg,f,sl=struct.unpack_from("<IHH",r,t); x=int.from_bytes(r[t+8:t+14],"little")
            tags[ob]["kind %d %s%s"%(f&15,"aborted" if x in ab else "nested" if x in nested else "other"," ghost" if ty in(5,6,7) else "")]+=1
        try: q=resolve(r)
        except Exception as e: err[W[ob]+": "+type(e).__name__+" "+str(e)[:60]]+=1; continue
        if ob in(34,41):
            if ty in(0,1): k,n=key(ob,r); now[ob][k]=n
            if q is not None: k,n=key(ob,q); fixed[ob][k]=n
print("nested count",len(nested),"aborted",len(ab))
for ob in W: print(W[ob],"pages",npg[ob],dict(tags[ob]))
print("errors",dict(err))
T={'add_col','drop_col','alter_col','trunc','trunc_load','rebuild','cci','drop_tab','rename'}; T|={t+'_s' for t in T}; T|={'big'}
def tabs(d): return {n:i for i,n in d[34].items() if n in T or n in('ghost_tab','rename_new','rename_s_new')}
print("listed as stored: missing",sorted(T-set(tabs(now))),"extra",sorted(set(tabs(now))-T))
print("resolved:         missing",sorted(T-set(tabs(fixed))),"extra",sorted(set(tabs(fixed))-T))
want=[('id',56),('v',56),('s',167)]
for nm,d in(('as stored',now),('resolved',fixed)):
    bad=[]
    for n,i in tabs(d).items():
        c=[v for k,v in sorted(d[41].items()) if k[0]==i and k[1]==0]
        if c!=want: bad.append((n,c))
    print(nm,"wrong columns:",bad)

print('steps',dict(stat))
