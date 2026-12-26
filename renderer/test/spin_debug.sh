#!/bin/bash
# temporary: what a spinning renderer thread runs
command -v gdb > /dev/null || sudo apt-get install -y gdb > /dev/null 2>&1
pid=$1; t=$(for d in /proc/"$pid"/task/*; do echo "$(cut -d' ' -f14 "$d/stat") ${d##*/}"; done | sort -n | tail -1 | cut -d' ' -f2)
S=; [ "$(id -u)" = 0 ] || S=sudo
cat > dbg.gdb <<G
set pagination off
set height 0
set width 0
python
import gdb,base64,zlib,re
tid=$t
for th in gdb.selected_inferior().threads():
    if th.ptid[1]==tid: th.switch()
gdb.execute('bt 6')
gdb.execute('set scheduler-locking on')
inf=gdb.selected_inferior()
def reg(n): return int(gdb.parse_and_eval('\$'+n).cast(gdb.lookup_type('unsigned long')))
maps=[(int(l.split()[0].split('-')[0],16),int(l.split()[0].split('-')[1],16),l) for l in open('/proc/%d/maps'%$pid)]
def dump(name,a,b):
    d=zlib.compress(bytes(inf.read_memory(a,b-a)),9); e=base64.b85encode(d).decode()
    print('DUMP',name,hex(a),b-a,len(e))
    for i in range(0,len(e),4000): print('D85',e[i:i+4000])
pc,sp=reg('rip'),reg('rsp')
print('PC',hex(pc),'SP',hex(sp))
for a,b,l in maps:
    if a<=pc<b: print(l); dump('code',max(a,pc-150000),min(b,pc+250000))
for a,b,l in maps:
    if a<=sp<b: dump('stack',max(a,sp-512),min(b,sp+60000))
gdb.execute('info registers')
for i in range(32): 
    try: gdb.execute('p/x \$ymm%d.v8_int32'%i)
    except Exception as e: print(e)
for i in range(8):
    try: gdb.execute('p/x \$k%d'%i)
    except Exception as e: print(e)
tr=[]
for i in range(6000):
    gdb.execute('stepi',to_string=True); tr.append(reg('rip')-pc)
print('TRACE',' '.join(map(str,tr[:6000])))
end
detach
quit
G
$S timeout 200 gdb -batch -p "$pid" -x dbg.gdb 2>&1 | grep -v '^\[New\|debuginfod'
