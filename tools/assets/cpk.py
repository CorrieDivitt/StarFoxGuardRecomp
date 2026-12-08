import struct, sys, json
def dec_utf(b):
    if b[:4]==b'@UTF': return b
    out=bytearray(b); m=0x655f
    for i in range(len(out)):
        out[i]^=m&0xff; m=(m*0x4115)&0xffffffff
    return bytes(out)
def parse_utf(b):
    b=dec_utf(b)
    assert b[:4]==b'@UTF', b[:4]
    size=struct.unpack('>I',b[4:8])[0]; d=b[8:8+size]
    _,rows_off,str_off,data_off,name_off,ncol,rowlen,nrows=struct.unpack('>HHIIIHHI',d[:24])
    def s(o):
        e=d.index(b'\0',str_off+o); return d[str_off+o:e].decode('latin1')
    fmt={0:'>B',1:'>b',2:'>H',3:'>h',4:'>I',5:'>i',6:'>Q',7:'>q',8:'>f',9:'>d'}
    def rd(p,t):
        if t in fmt: n=struct.calcsize(fmt[t]); return struct.unpack(fmt[t],d[p:p+n])[0],n
        if t==0xA: return s(struct.unpack('>I',d[p:p+4])[0]),4
        if t==0xB: o,l=struct.unpack('>II',d[p:p+8]); return d[data_off+o:data_off+o+l],8
        raise Exception('type %x'%t)
    cols=[];p=24
    for i in range(ncol):
        fl=d[p]; nm=s(struct.unpack('>I',d[p+1:p+5])[0]); p+=5
        st=fl&0xf0; t=fl&0xf; const=None
        if st==0x30: const,n=rd(p,t); p+=n
        cols.append((nm,st,t,const))
    rows=[]
    for r in range(nrows):
        p=rows_off+r*rowlen; row={}
        for nm,st,t,const in cols:
            if st==0x30: row[nm]=const
            elif st==0x50: v,n=rd(p,t); p+=n; row[nm]=v
            else: row[nm]=None
        rows.append(row)
    return s(name_off),rows
def toc(path):
    f=open(path,'rb'); h=f.read(16); assert h[:4]==b'CPK '
    sz=struct.unpack('<Q',h[8:16])[0]; _,hdr=parse_utf(f.read(sz)); hdr=hdr[0]
    out={'hdr':{k:(v if not isinstance(v,bytes) else len(v)) for k,v in hdr.items()}}
    to=hdr['TocOffset']; f.seek(to); th=f.read(16); assert th[:4]==b'TOC ',th
    tsz=struct.unpack('<Q',th[8:16])[0]; _,files=parse_utf(f.read(tsz))
    base=min(to, hdr['ContentOffset']) if hdr.get('ContentOffset') else to
    for x in files: x['abs']=base+x['FileOffset']
    out['files']=[{k:v for k,v in x.items() if not isinstance(v,bytes)} for x in files]
    return out
if __name__=='__main__':
    for p in sys.argv[1:-1]:
        pass
    res={p:toc(p) for p in sys.argv[1:-1]}
    json.dump(res,open(sys.argv[-1],'w'),indent=0)
    for p,r in res.items():
        print(p,r['hdr']); print(len(r['files']),'files'); print(r['files'][:3])
