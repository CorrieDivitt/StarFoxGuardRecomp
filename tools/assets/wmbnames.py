import sys, json, re, struct
sys.path.insert(0, sys.argv[1]); from ext import get, dat
toc=json.load(open(sys.argv[2]))
for want in sys.argv[3:]:
    for cpk,v in toc.items():
        for e in v['files']:
            if e['FileName']!=want: continue
            d=get(cpk,e)
            for nm,o,s in dat(d):
                b=d[o:o+s]
                if nm.endswith('.wmb'):
                    w=struct.unpack('>24I',b[:96])
                    strs=sorted(set(x.decode() for x in re.findall(rb'[A-Za-z][A-Za-z0-9_\-\.]{4,}',b)))
                    print('##',want,nm,s,'vtype=%08x nvtx=%d bones=%d mats=%d meshes=%d'%(w[2],w[3],w[12],w[17],w[20]))
                    print('   ',' '.join(strs)[:700])
                if nm.endswith('.wta'):
                    n=struct.unpack('>I',b[8:12])[0]; io=struct.unpack('>I',b[0x1c:0x20])[0]
                    fm=[hex(struct.unpack('>I',b[io+i*0xc0+0x14:io+i*0xc0+0x18])[0]) for i in range(n)]
                    sz=[struct.unpack('>II',b[io+i*0xc0+4:io+i*0xc0+12]) for i in range(n)]
                    print('   wta',nm,'n=%d'%n,'fmts',sorted(set(fm)),'max',max(sz) if sz else None)
