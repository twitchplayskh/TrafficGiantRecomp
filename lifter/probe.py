import sys,time,collections
sys.path.insert(0,'.')
from analysis import Image,Analyzer
t=time.time()
img=Image(sys.argv[1]); an=Analyzer(img); fs=an.run()
print("funcs",len(fs),"time",time.time()-t)
mn=collections.Counter(); bad=0; terms=collections.Counter(); land=0
n=0
for f in fs.values():
    bad+=f.bad; land+=f.landing
    for b in f.blocks.values():
        terms[b.term]+=1
        for i in b.insns: mn[i.mn]+=1; n+=1
print("insns(dup)",n,"bad",bad,"landing",len(an.interior_entries), land)
print(terms)
print(len(mn), sorted(mn.items(), key=lambda x:-x[1]))
