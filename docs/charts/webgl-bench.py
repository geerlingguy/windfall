#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Frame times of the WebGL Aquarium (github.com/WebGLSamples/WebGLSamples.github.io) in a browser, and the CPU time it takes.
Usage: webgl-bench.py SAMPLES_DIR OUT_DIR [--fish 500,5000] [--secs 20] [--app Safari] [--size 1024x1024] [--page PATH?QUERY]
Writes OUT_DIR/NAME.json (every frame's length) and NAME.png (the last frame)."""
import argparse, base64, http.server, json, os, subprocess, threading, time

HARNESS = r"""
<script>(function () {
  const q = new URLSearchParams(location.search), secs = +q.get('secs') || 20, warm = +q.get('warm') || 8;
  const send = (what, o) => fetch('/bench/' + what, {method: 'POST', body: JSON.stringify(o)});
  let at = [], from = 0, state = 0;
  window.addEventListener('error', e => send('error', {error: String(e.message)}));
  function loaded() {
    if (typeof g_scenes === 'undefined') return true;
    const s = Object.values(g_scenes);
    return s.length > 0 && s.every(x => x.loaded || x.bad);
  }
  function tick() {
    const now = performance.now();
    if (state === 0 && loaded()) {
      /* the page turns these on by itself above 40 fps: on from the start, so that all runs draw the same */
      if (typeof g !== 'undefined' && g.options)
        for (const k of ['normalMaps', 'reflection']) if (g.options[k] && !g.options[k].enabled) g.options[k].toggle();
      state = 1, from = now;
    } else if (state === 1 && now - from > warm * 1000) {
      state = 2, from = now, at = [now], send('start', {});
    } else if (state === 2) {
      at.push(now);
      if (now - from > secs * 1000) {
        state = 3;
        const c = document.querySelector('canvas');
        const gl = c.getContext('webgl2') || c.getContext('webgl');
        const d = gl && gl.getExtension('WEBGL_debug_renderer_info');
        send('done', {at, width: c.width, height: c.height, renderer: gl && gl.getParameter(d ? d.UNMASKED_RENDERER_WEBGL : gl.RENDERER),
                      error: gl && gl.getError(), ratio: devicePixelRatio, window: [innerWidth, innerHeight], picture: c.toDataURL()});
        return;
      }
    }
    requestAnimationFrame(tick);
  }
  window.addEventListener('load', () => requestAnimationFrame(tick));
})();</script>
"""
got, event, cpu0 = {}, threading.Event(), {}


def cpu():
    """CPU seconds so far, by process"""
    out = {}
    for line in subprocess.run(["ps", "-axo", "pid=,time=,comm="], capture_output=True, text=True).stdout.splitlines():
        pid, t, name = line.split(None, 2)
        s = 0.0
        for part in t.replace("-", ":").split(":"):
            s = s * 60 + float(part)
        out[int(pid)] = (os.path.basename(name), s)
    return out


class Handler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def end_headers(self):
        self.send_header("Cache-Control", "no-store")
        super().end_headers()

    def do_GET(self):
        path = self.translate_path(self.path)
        if not path.endswith(".html") or not os.path.isfile(path):
            return super().do_GET()
        page = open(path, encoding="utf-8").read()
        k = page.lower().rfind("</body>")
        page = (page[:k] + HARNESS + page[k:] if k >= 0 else page + HARNESS).encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(page)))
        self.end_headers()
        self.wfile.write(page)

    def do_POST(self):
        o = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.send_response(204)
        self.end_headers()
        if self.path == "/bench/start":
            cpu0.clear()
            cpu0.update(cpu(), when=time.monotonic())
        elif self.path == "/bench/error":
            print("the page says:", o["error"], flush=True)
        elif self.path == "/bench/done" and cpu0:
            now, wall = cpu(), time.monotonic() - cpu0["when"]
            used = [(100 * (s - cpu0[p][1]) / wall, n, p) for p, (n, s) in now.items() if p in cpu0]
            o["cpu"] = [[round(c, 1), n, p] for c, n, p in sorted(used, reverse=True)[:8]]
            got.update(o)
            event.set()


def at_share(v, share):
    return v[min(len(v) - 1, int(share * len(v)))]


a = argparse.ArgumentParser()
a.add_argument("samples"), a.add_argument("out")
a.add_argument("--fish", default="500,1000,2000,5000,10000"), a.add_argument("--secs", type=int, default=20)
a.add_argument("--app", default="Safari"), a.add_argument("--size", default="1024x1024"), a.add_argument("--page")
a.add_argument("--port", type=int, default=8123)
a = a.parse_args()
os.makedirs(a.out, exist_ok=True)
server = http.server.ThreadingHTTPServer(("127.0.0.1", a.port), lambda *x: Handler(*x, directory=a.samples))
threading.Thread(target=server.serve_forever, daemon=True).start()
w, h = a.size.split("x")
pages = [(f"page-{i}", p) for i, p in enumerate([a.page])] if a.page else [
    (f"fish-{n}", f"aquarium/aquarium.html?numFish={n}&canvasWidth={w}&canvasHeight={h}") for n in a.fish.split(",")]
print("| page | fps | median | p95 | p99 | longest | over 25 ms | over 50 ms | CPU % of a core |\n|---|---|---|---|---|---|---|---|---|")
for name, page in pages:
    event.clear(), got.clear(), cpu0.clear()
    url = f"http://127.0.0.1:{a.port}/{page}{'&' if '?' in page else '?'}secs={a.secs}"
    subprocess.run(["open", "-a", a.app, url], check=True)
    if not event.wait(a.secs + 120):
        print(f"| {name} | no result |", flush=True)
        continue
    open(f"{a.out}/{name}.png", "wb").write(base64.b64decode(got.pop("picture").split(",", 1)[1]))
    json.dump(dict(got), open(f"{a.out}/{name}.json", "w"))
    t = got["at"]
    gaps = sorted(y - x for x, y in zip(t, t[1:]))
    load = ", ".join(f"{n} {c:.0f}" for c, n, _ in got["cpu"][:6])
    print(f"| {name} | {1000 * len(gaps) / (t[-1] - t[0]):.1f} | {at_share(gaps, .5):.0f} | {at_share(gaps, .95):.0f} | {at_share(gaps, .99):.0f} | "
          f"{gaps[-1]:.0f} | {sum(x > 25 for x in gaps)} | {sum(x > 50 for x in gaps)} | {load} |", flush=True)
print(f"{got.get('renderer')}, {got.get('width')}x{got.get('height')}, GL error {got.get('error')}")
