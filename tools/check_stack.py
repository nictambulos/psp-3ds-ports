import re,glob,sys
G=(sys.argv[1] if len(sys.argv)>1 else 'build/gen/ULES01372_fast').rstrip('/')+'/'
tot=0
for f in sorted(glob.glob(G+'code_*.c')+glob.glob(G+'prx_*/prx_*_[0-9]*.c')):
    L=open(f).read().split('\n'); i=0
    while i<len(L):
        m=re.match(r'^\w+ (\w+)\(.*\{$',L[i])
        if not m: i+=1; continue
        j=i+1
        while L[j]!='}': j+=1
        B=L[i+1:j]; name=m[1]; s0=i+2; i=j+1
        if not any('r29 = r29 +' in l for l in B): continue
        tot+=1; lab={}
        for n,l in enumerate(B):
            q=re.match(r'^(L_\w+):;',l)
            if q: lab[q[1]]=n
        st={}; w=[(0,0)]; bad=set()
        while w:
            n,o=w.pop()
            while n<len(B):
                if n in st:
                    if st[n]!=o: bad.add(('mezcla',s0+n,st[n],o))
                    break
                st[n]=o; l=B[n]
                q=re.search(r'\br29 = r29 \+ 0x([0-9A-F]+)u',l)
                if q:
                    d=int(q[1],16); o+=d-(1<<32) if d>>31 else d
                elif re.search(r'\br29 = ',l) and 'uint32_t r29' not in l and 'r29 = c->r[29]' not in l: bad.add(('otro',s0+n,l.strip()[:80],0))
                if re.search(r'\breturn\b',l) and not re.search(r'\bif \(',l):
                    if o: bad.add(('retorno',s0+n,o,0))
                    break
                for g in re.findall(r'goto (L_\w+)',l):
                    if g in lab: w.append((lab[g],o))
                if re.match(r'\s*goto L_\w+;',l): break
                n+=1
        if bad: print(f[len(G):],name,sorted(bad,key=str)[:4])
print(tot)
