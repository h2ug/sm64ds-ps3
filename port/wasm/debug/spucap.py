# gdb: count the bottom screen's jobs by kind of work, and save some of each kind with the memory they read (SUBCAP=folder)
# file: "SUBJ", number of words, the words, number of pieces, then for each piece: address, length, bytes (module order)
import gdb, struct, collections, os
OUT=os.environ["SUBCAP"]; os.makedirs(OUT,exist_ok=True)
K=["off","text","affine","ext-affine","bmp256","bmp-direct"]
count=collections.Counter(); order=[]; total=0; WANT=(1,20,60,150,400,900)
BG,NB=55,17
class B(gdb.Breakpoint):
    def stop(self):
        global total
        at=int(gdb.parse_and_eval("$esi"))&0xffffffff; n=int(gdb.parse_and_eval("$edx"))&0xffffffff
        base=int(gdb.parse_and_eval("(unsigned long)g_inst.w2c_memory.data")); inf=gdb.selected_inferior()
        w=struct.unpack("<%dI"%n,inf.read_memory(base+at,4*n).tobytes()); total+=1
        lay=[]
        for i in range(4):
            g=w[BG+NB*i:BG+NB*i+NB]
            if g[0]==0: continue
            s="%s%s%s"%(K[g[0]],"8" if g[4] else "4","+extpal" if g[16] else "")
            if g[0]>=2: s+="(plain)" if (g[10]==256 and g[12]==0) else "(turned/scaled)"
            lay.append(s)
        key=("simple" if w[8] else "general","win" if w[29] else "-","winrows" if w[45] else "-","blend%d"%w[21] if not w[20] else "noblend","bright%d"%w[19] if w[19] and w[18] in(1,2) else "-","obj" if w[46]>>12&1 else "noobj","objext" if w[50] else "-"," ".join(lay))
        if key not in count: order.append((total,key))
        count[key]+=1
        if count[key] in WANT:
            seg=[(0x06200000,0x20000),(w[1],1024),(w[47],1024),(w[48],0x40000),(w[49],512)]
            if w[50]: seg.append((w[50],8192))
            if w[45]: seg+=[(w[4],384),(w[5],384),(w[6],384)]
            for i in range(4):
                g=w[BG+NB*i:BG+NB*i+NB]
                if g[0] and g[16]: seg.append((g[16],8192))
            k=[x[1] for x in order].index(key)
            with open("%s/kind%02d_%04d.job"%(OUT,k,count[key]),"wb") as f:
                f.write(b"SUBJ"+struct.pack("<I",n)+struct.pack("<%dI"%n,*w)+struct.pack("<I",len(seg)))
                for a,l in seg: f.write(struct.pack("<II",a,l)+inf.read_memory(base+a,l).tobytes())
        return False
gdb.execute("set pagination off"); gdb.execute("handle SIGSEGV nostop noprint pass"); gdb.execute("set breakpoint pending on")
B("w2c_port_spu_sub"); B("w2c_port_spu_sub_start")
gdb.execute("run")
print("jobs",total)
for i,(first,k) in enumerate(order): print("kind%02d %6d x  first at job %-6d %s"%(i,count[k],first," | ".join(k)))
