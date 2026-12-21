#!/usr/bin/env python3
"""ps3_stalls.py DISASSEMBLY [WINDOW [FUNCTION]]  (ppu-objdump -d --no-show-raw-insn build-wasm/ps3/obj/sm64ds.elf > DISASSEMBLY)
store -> load of the same address within a window (Cell PPU: a stall of ~40 cycles), and microcoded instructions, per function of an objdump."""
import re,sys,collections
dis,W=sys.argv[1],int(sys.argv[2]) if len(sys.argv)>2 else 25
want=[('vertex_hot','vertex_hot'),('hot_tri','hot_tri'),('hot_vtx','hot_vtx'),('hot_texcoord','hot_texcoord'),('ip_blend_words','blend_words'),('exec_pre','exec_pre'),('hot_begin','hot_begin'),('0x3Aexec0x28','exec'),('ip_push','ip_push'),('exec_body','exec_body'),('project_into','project_into'),('emit_tri_near','emit_tri_near'),('emit_tri0x28','emit_tri'),('push_vertex_tail','tail'),('0x3Avertex0x28','vertex'),('gx_interp_begin','interp_begin'),('mtx_gen_update','mtx_gen')]
show=sys.argv[3] if len(sys.argv)>3 else None
MIC=re.compile(r'^(lwa|lwax|lwaux|lhau|lhaux|lha|lhax|slw|srw|sraw|sld|srd|srad|mtcrf|mfcr|.*\.)$')
fn=None;res=collections.OrderedDict()
def flush():
    if not fn: return
    st={};out=[];mic=collections.Counter()
    for i,(a,op,args) in enumerate(body):
        if MIC.match(op) and op not in('andi.','rlwinm.','clrlwi.','clrldi.','or.','and.','andis.'): mic[op]+=1
        m=re.match(r'^(\w+),(-?\d+)\((r?\d+)\)',args); x=re.match(r'^(\w+),(r?\d+),(r?\d+)$',args)
        key=None
        if m and re.match(r'^(st|l)',op): key=(m.group(3),int(m.group(2))&~7)
        elif x and re.match(r'^(st|l).*x$',op): key=(x.group(2),x.group(3))
        if key:
            if op.startswith('st'): st[key]=(i,op)
            elif key in st and i-st[key][0]<=W: out.append((i,st[key][0],op,key))
    res[fn]=(len(body)*4,len(out),mic)
    if show==fn:
        for i,j,op,k in out: print('%5d<-%5d (%2d) %-5s %s'%(i,j,i-j,op,k), ' '.join(body[j][1:]),'|',' '.join(body[i][1:]))
body=[]
for l in open(dis,errors='replace'):
    if l[0:1].isalnum() and l.rstrip().endswith('>:'):
        flush(); body=[]; fn=None
        if '<.' in l:
            for p,n in want:
                if p in l: fn=n;break
    elif fn and '\t' in l:
        p=l.rstrip().split('\t'); q=p[1].split(None,1)
        body.append((p[0].strip(),q[0],q[1] if len(q)>1 else ''))
flush()
for f,(n,c,m) in res.items(): print('%-15s %6d bytes, %3d store->load, microcoded %s'%(f,n,c,dict(m)))
