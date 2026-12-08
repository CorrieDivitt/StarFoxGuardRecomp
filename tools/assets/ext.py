import struct, sys, json, os
def crilayla(src):
    usz,hoff=struct.unpack('<II',src[8:16])
    res=bytearray(usz+0x100); res[0:0x100]=src[hoff+0x10:hoff+0x110]
    st={'ip':hoff+0x10-1,'pool':0,'left':0}
    def bits(n):
        o=0;p=0
        while p<n:
            if st['left']==0:
                st['pool']=src[st['ip']]; st['left']=8; st['ip']-=1
            t=min(st['left'],n-p); o=(o<<t)|((st['pool']>>(st['left']-t))&((1<<t)-1))
            st['left']-=t; p+=t
        return o
    oe=0x100+usz-1; bo=0; vl=[2,3,5,8]
    while bo<usz:
        if bits(1):
            bro=oe-bo+bits(13)+3; L=3
            for lv in vl:
                t=bits(lv); L+=t
                if t!=(1<<lv)-1: break
            else:
                while True:
                    t=bits(8); L+=t
                    if t!=255: break
            for i in range(L):
                res[oe-bo]=res[bro]; bro-=1; bo+=1
        else:
            res[oe-bo]=bits(8); bo+=1
    return bytes(res)
def get(cpk,ent):
    f=open(cpk,'rb'); f.seek(ent['abs']); d=f.read(ent['FileSize'])
    if d[:8]==b'CRILAYLA': d=crilayla(d)
    return d
def dat(d):
    assert d[:4]==b'DAT\0',d[:4]
    n,ot,et,nt,szt=struct.unpack('>5I',d[4:24])
    offs=struct.unpack('>%dI'%n,d[ot:ot+4*n]); szs=struct.unpack('>%dI'%n,d[szt:szt+4*n])
    nl=struct.unpack('>I',d[nt:nt+4])[0]
    names=[d[nt+4+i*nl:nt+4+(i+1)*nl].split(b'\0')[0].decode('latin1') for i in range(n)]
    return [(names[i],offs[i],szs[i]) for i in range(n)]
if __name__=='__main__':
    toc=json.load(open(sys.argv[1])); outd=sys.argv[2]
    for want in sys.argv[3:]:
        for cpk,v in toc.items():
            for e in v['files']:
                if e['FileName']==want:
                    d=get(cpk,e); od=os.path.join(outd,want); os.makedirs(od,exist_ok=True)
                    open(os.path.join(od,'_raw.bin'),'wb').write(d)
                    print('##',want,len(d),d[:16])
                    try:
                        for nm,o,s in dat(d):
                            b=d[o:o+s]; open(os.path.join(od,nm),'wb').write(b)
                            print('  %-32s %9d %s'%(nm,s,b[:8]))
                    except Exception as ex: print('  notdat',ex)
