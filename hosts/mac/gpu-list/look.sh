#!/bin/bash
# SPDX-License-Identifier: MIT
# What Metal's GPU search looks like on this Mac. Only reads.
set -u
sw_vers; uname -a; csrutil status; xcodebuild -version
echo "== accelerators"; ioreg -r -c IOAccelerator -l -w0 -d1
echo "== classes"; ioclasscount | grep -E 'IOAccel|IOGPU|IOGraphics|AGX|IOUserService|IOUserResources|IOPCIDevice|AppleUser' 
echo "== kexts"; kmutil showloaded 2>/dev/null | grep -iE 'graphics|gpu|accel|driverkit|paravirt|pci' 
echo "== PCI"; ioreg -r -c IOPCIDevice -l -w0 -d1 | grep -E 'class|"IOName"|IOPCIMatch|IOServiceDEXT|vendor-id|device-id'
echo "== bundles"; ls -la /Library/GPUBundles /System/Library/Extensions 2>&1 | grep -iE 'metal|gpubun|No such|total'
echo "== IOGraphicsFamily"; plutil -p /System/Library/Extensions/IOGraphicsFamily.kext/Contents/Info.plist
echo "== personalities naming a Metal plug-in"; grep -rl MetalPlugin /System/Library/Extensions --include=Info.plist
echo "== extensions"; systemextensionsctl list; ls -la /Library/SystemExtensions /Library/SystemExtensions/db.plist
plutil -p /Library/SystemExtensions/db.plist | head -60
echo "== TCC"; sudo sqlite3 "/Library/Application Support/com.apple.TCC/TCC.db" "select service,client,auth_value from access" | head -40
F=/System/Library/Frameworks/Metal.framework/Metal
xcrun dyld_info -exports $F >exports.log 2>&1
cat >t.m <<'M'
#import <Metal/Metal.h>
int main(){ for (id<MTLDevice> d in MTLCopyAllDevices()) NSLog(@"%@ %@", d.name, [d class]); }
M
xcrun clang -g t.m -framework Metal -framework Foundation -o t && ./t
cat >cmds <<'M'
b main
run
image lookup -r -s "Plugin|PlugIn|GPUBundle|Accelerator|CopyAllDevices|DeviceArray|DevicesArray"  Metal
disassemble -n MTLCopyAllDevices
M
xcrun lldb -b -s cmds ./t >lldb.log 2>&1; grep -c . lldb.log
# all of Metal's code, by symbol, and its strings
xcrun dyld_info -disassemble $F >metal-disasm.log 2>&1; wc metal-disasm.log
xcrun dyld_info -section __TEXT __cstring $F >metal-strings.log 2>&1; wc metal-strings.log
grep -iE 'plugin|GPUBundle|/System/Lib|/Library|validat|signature' metal-strings.log | head -80
