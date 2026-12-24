# dcn.py regs OFFSETS.h DEBUGFS_DIR DMU_BASE_FILE LABEL...   |  dcn.py trace OFFSETS.h TRACE.gz DMU_BASE_FILE
import re,sys,struct,gzip,json,os
off,seg={},{}
for l in open(sys.argv[2]):
    m=re.match(r'#define reg(\w+?)(_BASE_IDX)?\s+(\w+)',l)
    if m: (seg if m[2] else off)[m[1]]=int(m[3],0)
base=[int(x,16) for x in open(sys.argv[4]).read().split()]
KEEP=re.compile(r'''^(OTG0_|ODM0_|VTG0_|FMT0_|DPG0_|OPP_PIPE0|MPCC0_|MPC_OUT0|MPCC_MCM0_MPCC_MCM_(SHAPER_CONTROL|1DLUT_CONTROL|3DLUT_MODE)|MPCC_OGAM0_MPCC_(OGAM_CONTROL|GAMUT_REMAP_MODE)|CNVC_CFG0|CM0_CM_(CONTROL|POST_CSC_CONTROL|GAMCOR_CONTROL|HDR_MULT)|CM_CUR0_CURSOR0|DSCL0_(?!.*(COEF|ISHARP|EASF))|DPP_TOP0_DPP_CONTROL|HUBP0_|HUBPREQ0_|HUBPRET0_|CURSOR0_0_|DCHUBBUB_|DCN_VM_|HPD\d_DC_HPD_(CONTROL|INT_STATUS)|DIG\d_DIG_(FE|BE)|DIG0_|STREAM_MAPPER|DP0_|DP\d_DP_(CONFIG|LINK_CNTL|DPHY_CNTL|LINK_FRAMING|DPHY_SCRAM|DPHY_INTERNAL)|SYMCLK|PHY.SYMCLK|DTBCLK|DPPCLK|DPSTREAMCLK_CNTL|DENTIST|DP_DTO|OTG\d?_PIXEL_RATE|DCCG_GATE|DCFCLK_CNTL|DISPCLK_FREQ|DMCUB_(CNTL|SEC_CNTL|SCRATCH(0|14|15)$|INBOX|OUTBOX|REGION)|DC_GPIO_(HPD|DDC\d|AUX)|PHY_AUX|DOMAIN\d+_PG|DC_IP_REQUEST|DIO_|MMHUBBUB_SOFT|HPO_TOP)''')
SKIP=re.compile(r'(CRC|DEBUG_DATA|DEBUG_INDEX|_DATA$|_SW_DATA|FIFO_STATUS_CLEAR|HDCP|AFMT|METADATA_|PERFMON|PERFCOUNTER|INTERRUPT|SCRATCH[1-9]$|SNAPSHOT|STEREO|TRIG|LUT_|_STATUS_FRAME|_POSITION)')
regs={n:base[seg[n]]+o for n,o in off.items() if n in seg and KEEP.match(n) and not (SKIP.search(n) and not re.match(r'CURSOR0|HUBPREQ',n))}
if sys.argv[1]=='regs':
    fd=os.open(sys.argv[3]+'/amdgpu_regs',os.O_RDONLY); cur={}
    for n,a in regs.items():
        try: cur[n]=struct.unpack('<I',os.pread(fd,4,a*4))[0]
        except OSError: pass
    json.dump(cur,sys.stdout)
else: # every write to the clock, link and front end registers, in order
    names={a:n for n,a in regs.items()}; last=None
    for l in gzip.open(sys.argv[3],'rt',errors='replace'):
        m=re.search(r'amdgpu_device_wreg: 0x\w+, 0x(\w+), 0x(\w+)',l) or re.search(r'amdgpu_device_wreg.*?(?:reg[ =:]*)0x(\w+).*?(?:value[ =:]*)0x(\w+)',l)
        if not m: continue
        n=names.get(int(m[1],16))
        if n: print(n,m[2])
