// SPDX-License-Identifier: MIT
// move.js [SECS [HZ]]: moves a window of its own back and forth, pausing 1/HZ s after each move (default 60, as in
// the first runs), and says how many moves WindowServer let through: the "scripted window move" rate in
// docs/METRICS.md. setFrameOrigin itself waits for WindowServer, so at 60 a move takes two frames; HZ 1000 does not
// cap the rate. Run as the logged-in user: osascript -l JavaScript move.js 10 1000
ObjC.import('AppKit');
function run(argv) {
  var secs = Number(argv[0] || 10), hz = Number(argv[1] || 60);
  $.NSApplication.sharedApplication.setActivationPolicy($.NSApplicationActivationPolicyAccessory);
  var w = $.NSWindow.alloc.initWithContentRectStyleMaskBackingDefer($.NSMakeRect(300, 300, 700, 450), 15, 2, false);
  w.title = 'move test'; w.makeKeyAndOrderFront(null); $.NSApp.activateIgnoringOtherApps(true);
  $.NSRunLoop.currentRunLoop.runUntilDate($.NSDate.dateWithTimeIntervalSinceNow(2));
  var t0 = $.NSDate.date, n = 0, last = 0, longest = 0, slow = 0;
  while (-t0.timeIntervalSinceNow < secs) {
    n++;
    var x = hz == 60 ? 300 + 300 * Math.sin(n / 20) : 300 + 300 * Math.sin(-t0.timeIntervalSinceNow * 1.5);
    w.setFrameOrigin($.NSMakePoint(x, 300));
    $.NSRunLoop.currentRunLoop.runUntilDate($.NSDate.dateWithTimeIntervalSinceNow(1 / hz));
    // the script's own stalls (such as garbage collection) look like the renderer's gaps
    var t = -t0.timeIntervalSinceNow, d = (t - last) * 1000; last = t;
    longest = Math.max(longest, d); slow += d > 50;
  }
  w.close;
  return 'moves ' + n + ' in ' + (-t0.timeIntervalSinceNow).toFixed(1) + ' s; steps over 50 ms ' + slow +
    ', longest ' + longest.toFixed(1) + ' ms';
}
