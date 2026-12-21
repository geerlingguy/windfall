# SPDX-License-Identifier: MIT
"""Feed a recording of the plug-in's commands to a Linux malum_gpud and save what it draws.
usage: replay_rec.py RECORDING OUTDIR [EVERY]   EVERY: save every Nth finished frame
WARM: seconds to wait while the daemon compiles (20). INJECT=0: the recording already asks for its frames.
EVERY 0: keep no frames, to time the daemon alone."""
import os, struct, sys, time, mmap
import numpy as np
from PIL import Image
D="/tmp/gpu/malum-gpu"; rec=open(sys.argv[1],"rb"); out=sys.argv[2]; every=int(sys.argv[3]) if len(sys.argv)>3 else 10**9
os.makedirs(out,exist_ok=True)
w=os.open(D+".req",os.O_WRONLY); r=os.open(D+".rep",os.O_RDONLY)
fb=None; frames={}; info={}; n=0; hello=False; last=0; t0=time.time(); tot=[0,0,0]; times=[]
def send(b):
    m=memoryview(b)
    while m: m=m[os.write(w,m):]
def reply():
    b=b""
    while len(b)<48: b+=os.read(r,48-len(b))
    return struct.unpack("<12I",b)[4:]
def save(i,name):
    W,H,bpp,buf=frames[i]
    if bpp==8: a=np.frombuffer(buf,np.float16).reshape(H,W,4).astype(np.float32); a=np.nan_to_num(a)
    elif bpp not in (4,): return
    else: a=np.frombuffer(buf,np.uint8).reshape(H,W,4)[...,[2,1,0,3]]/255.0
    Image.fromarray((np.clip(a[...,:3],0,1)*255).astype(np.uint8)).save(f"{out}/{name}.png")
INJECT=os.environ.get("INJECT","1")=="1"; pend=0
def present(i):
    W,H,_=info[i]; t=time.time()
    send(struct.pack("<4I",0x4d475055,5,32,0)+struct.pack("<Q6I",i,W,H,0,0,0,0)); got(i,t)
def got(i,t):
    global n,last
    st,x,y,ww,hh,dr,ok,ref=reply(); times.append(time.time()-t); n+=1
    tot[0]+=dr; tot[1]+=ok; tot[2]+=ref
    if i in info and ww and every:
        W,H,fmt=info[i]; bpp=8 if fmt==115 else 4
        if i not in frames or frames[i][:2]!=(W,H): frames[i]=(W,H,bpp,bytearray(W*H*bpp))
        b=frames[i][3]
        for yy in range(y,y+hh): b[(yy*W+x)*bpp:(yy*W+x+ww)*bpp]=fb[yy*16384+x*bpp:yy*16384+(x+ww)*bpp].tobytes()
        last=i
        if n%every==0: save(i,f"f{n:05d}")
while True:
    h=rec.read(16)
    if len(h)<16: break
    mg,ty,ln,sq=struct.unpack("<4I",h); d=rec.read(ln)
    if len(d)<ln: break
    if ty==1 and hello: continue
    if ty==2 and pend and INJECT: present(pend); pend=0
    send(h+d)
    if ty==2:
        i,W,H,fmt,pitch=struct.unpack_from("<Q4I",d); info[i]=(W,H,fmt)
        if W==1920 and H==1080: pend=i
    if ty==1:
        reply(); hello=True; fb=np.memmap(D+".fb",np.uint8,"r"); time.sleep(float(os.environ.get("WARM","20"))); t1=time.time()
    if ty==5: got(struct.unpack_from("<Q",d)[0],time.time())
if pend: present(pend)
print("replay %.2f s"%(time.time()-t1))
for k,i in enumerate(frames): save(i,f"last{k}_{info[i][0]}x{info[i][1]}_{info[i][2]}")
times.sort(); print("presents",n,"draws/ok/refused",tot,"present ms median %.1f p95 %.1f max %.1f"%tuple(1000*times[int(len(times)*q)] for q in (.5,.95,.9999)))
