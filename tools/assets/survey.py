import sys, json, struct, collections, re
sys.path.insert(0, sys.argv[1]); from ext import get, dat
toc=json.load(open(sys.argv[2])); pat=re.compile(sys.argv[3])
def scrnames(b):
    n=struct.unpack('>H',b[6:8])[0]; ot=struct.unpack('>I',b[8:12])[0]
    out=[]
    for i in range(n):
        o=struct.unpack('>I',b[ot+4*i:ot+4*i+4])[0]
        mo=struct.unpack('>I',b[o:o+4])[0]; nm=b[o+4:o+4+64].split(b'\0')[0].decode('latin1')
        out.append((nm,b[o+mo:o+mo+4]))
    return out
for cpk,v in toc.items():
    for e in sorted(v['files'],key=lambda x:x['FileName']):
        if not pat.search(e['DirName']+'/'+e['FileName']): continue
        d=get(cpk,e)
        try: ents=dat(d)
        except Exception as ex: print(e['FileName'],'notdat'); continue
        ext=collections.Counter(n.rsplit('.',1)[-1] for n,_,_ in ents)
        print('##',e['DirName']+'/'+e['FileName'],e['ExtractSize']//1024,'K',dict(ext))
        for nm,o,s in ents:
            b=d[o:o+s]
            if nm.endswith('.scr'):
                ns=scrnames(b); 
                print('   ',nm,s//1024,'K models=%d'%len(ns),'magic',set(m for _,m in ns))
                print('     ',' '.join(sorted(set(re.sub(r'_[^_]*$','',x) for x,_ in ns)))[:900])
            elif nm.rsplit('.',1)[-1] in ('wmb','wtp','dat','dtt','eft') and s>200000:
                print('   ',nm,s//1024,'K',b[:4])
