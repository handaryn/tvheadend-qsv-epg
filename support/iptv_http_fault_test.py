#!/usr/bin/env python3
"""
IPTV HTTP input - fault injection test

Runs a fake CDN (302 redirect -> HTTP/1.1 200 with the chunked MPEG-TS) and
a private tvheadend instance with one mux per scenario. All scenarios run in
parallel, the faults are injected when the clients are already streaming.

  support/iptv_http_fault_test.py build.linux/tvheadend [workdir [scenario...]]

Requires ffmpeg and ffprobe. Nothing is written outside of the work directory,
ports 19981 (HTTP), 19982 (HTSP) and 19990 (CDN) must be free on the localhost.
"""
import json, os, random, re, shutil, socket, struct, subprocess, sys
import tempfile, threading, time, urllib.parse, urllib.request

HTTP, HTSP, CDN = 19981, 19982, 19990
RUN = 42            # client run time (seconds)
FAULT_AT = 8        # fault time (seconds after the clients start)

# scenario: (client profiles, mux settings)
SCEN = {
  'plain':    (['pass', 'matroska'], {}),
  # chunk-size lines split to two TCP segments
  'split':    (['pass'], {}),
  # only one line is split, the rest of the stream is regular
  'split1':   (['pass'], {}),
  # very small chunks (about 1000 per second)
  'tiny':     (['pass'], {}),
  # connection is open, no more data
  'stall':    (['pass', 'matroska'], {}),
  # last chunk / plain close / reset in the middle of the chunk
  'eof':      (['pass', 'matroska'], {}),
  'close':    (['pass'], {}),
  'reset':    (['pass'], {}),
  # EOF, the next connections are refused with 503 (3x)
  'err503':   (['pass'], {}),
  # EOF, the timestamps start from a lower / much higher value
  'ptsback':  (['pass', 'matroska'], {}),
  'ptsfwd':   (['matroska'], {}),
  # the timestamps jump by 2 hours in the working connection
  'pcrjump':  (['pass', 'matroska'], {}),
  # EOF every second, more than 10 redirects in a row
  'flap':     (['pass'], {}),
  # HLS (the reconnection is not used), the playlist URL is redirected
  'hls':      (['pass'], {}),
  # file (known length) sent at the full speed - the input is paused
  'file':     (['pass'], {}),
  # end of file, no reconnection
  'fileend':  (['pass'], {}),
  # short connections, the clients are started and stopped all the time
  'churn':    ([], {}),
}

armed_at = None
conns = {k: [] for k in SCEN}     # connection times after the fault
lock = threading.Lock()

# ---------------------------------------------------------------- MPEG-TS

def mkts(path, seconds):
  subprocess.check_call(['ffmpeg', '-v', 'error', '-y',
    '-f', 'lavfi', '-i', 'testsrc2=s=640x360:r=25',
    '-f', 'lavfi', '-i', 'sine=f=440:r=48000', '-t', str(seconds),
    '-c:v', 'libx264', '-preset', 'ultrafast', '-tune', 'zerolatency',
    '-g', '25', '-b:v', '1200k', '-minrate', '1200k', '-maxrate', '1200k',
    '-bufsize', '300k', '-pix_fmt', 'yuv420p', '-c:a', 'aac', '-b:a', '96k',
    '-output_ts_offset', '1000', '-f', 'mpegts', path])

def load(path):
  """return [(pcr time, data)] slices"""
  d = open(path, 'rb').read()
  out, start, t0 = [], 0, None
  for o in range(0, len(d), 188):
    if d[o+3] & 0x20 and d[o+4] > 5 and d[o+5] & 0x10:
      pcr = int.from_bytes(d[o+6:o+11], 'big') >> 7
      if t0 is None: t0 = pcr
      out.append(((pcr - t0) / 90000.0, d[start:o+188]))
      start = o + 188
  return out

def shift(data, ticks):
  """shift PCR/PTS/DTS"""
  b = bytearray(data)
  def ts(o):
    v = ((b[o] >> 1) & 7) << 30 | b[o+1] << 22 | (b[o+2] >> 1) << 15 | \
        b[o+3] << 7 | b[o+4] >> 1
    v = (v + ticks) & 0x1ffffffff
    b[o] = (b[o] & 0xf1) | ((v >> 30) & 7) << 1
    b[o+1] = (v >> 22) & 0xff
    b[o+2] = ((v >> 15) & 0x7f) << 1 | 1
    b[o+3] = (v >> 7) & 0xff
    b[o+4] = (v & 0x7f) << 1 | 1
  for o in range(0, len(b), 188):
    p = o + 4
    if b[o+3] & 0x20:
      if b[o+4] > 5 and b[o+5] & 0x10:
        v = int.from_bytes(b[o+6:o+11], 'big')
        pcr = ((v >> 7) + ticks) & 0x1ffffffff
        b[o+6:o+11] = (pcr << 7 | (v & 0x7f)).to_bytes(5, 'big')
      p += 1 + b[o+4]
    if b[o+1] & 0x40 and b[o+3] & 0x10 and b[p:p+3] == b'\0\0\1' and \
       b[p+3] >= 0xc0:
      if b[p+7] & 0x80: ts(p + 9)
      if b[p+7] & 0x40: ts(p + 14)
  return bytes(b)

# -------------------------------------------------------------------- CDN

class Cdn:
  def __init__(self, slices):
    self.slices, self.t0 = slices, time.monotonic()
    self.s = socket.create_server(('127.0.0.1', CDN), backlog=64)
    threading.Thread(target=self.loop, daemon=True).start()

  def loop(self):
    while True:
      c, _ = self.s.accept()
      threading.Thread(target=self.client, args=(c,), daemon=True).start()

  def client(self, c):
    try:
      self.client0(c)
    except OSError:
      pass
    finally:
      c.close()

  def client0(self, c):
    req = b''
    while b'\r\n\r\n' not in req:
      r = c.recv(4096)
      if not r: return
      req += r
    path = req.split()[1].decode()
    if path.startswith('/live/'):
      c.sendall(('HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:%d/edge/%s'
                 '?token=%d\r\nContent-Length: 0\r\n\r\n' %
                 (CDN, path[6:], random.getrandbits(32))).encode())
      return
    if path.startswith('/edge/hls'):
      n = int((time.monotonic() - self.t0) / 2)
      self.body(c, 'application/vnd.apple.mpegurl', ('#EXTM3U\n'
        '#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:2\n#EXT-X-MEDIA-SEQUENCE:%d\n'
        % max(n - 3, 0) + ''.join('#EXTINF:2.0,\nhttp://127.0.0.1:%d/seg/%d.ts\n' %
        (CDN, i) for i in range(max(n - 3, 0), n))).encode())
      return
    if path.startswith('/seg/'):
      n = int(path[5:].split('.')[0]) * 2
      self.body(c, 'video/mp2t', b''.join(d for t, d in self.slices if n <= t < n + 2))
      return
    self.edge(c, path[6:].split('?')[0])

  def body(self, c, ctype, data):
    c.sendall(('HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %d\r\n\r\n'
               % (ctype, len(data))).encode() + data)

  def edge(self, c, name):
    n, now = 0, time.monotonic()
    if armed_at and now > armed_at + FAULT_AT:
      with lock:
        conns[name].append(now - armed_at - FAULT_AT)
        n = len(conns[name])
    if name == 'err503' and 1 <= n <= 3:
      c.sendall(b'HTTP/1.1 503 Busy\r\nContent-Length: 4\r\n\r\nbusy')
      return
    if name in ('file', 'fileend'):
      self.body(c, 'video/mp2t', b''.join(d for t, d in self.slices
                                          if name == 'file' or t < 15))
      return
    c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    c.sendall(b'HTTP/1.1 200 OK\r\nContent-Type: video/mp2t\r\n'
              b'Transfer-Encoding: chunked\r\n\r\n')
    ticks = split = 0
    if n and name == 'ptsback': ticks = -900 * 90000
    if n and name == 'ptsfwd': ticks = 7200 * 90000
    pos = now - self.t0
    i = 0
    while i < len(self.slices) and self.slices[i][0] < pos - 1: i += 1
    for t, d in self.slices[i:]:
      w = self.t0 + t - time.monotonic()
      if w > 0: time.sleep(w)
      m = time.monotonic()
      if armed_at and m > armed_at + FAULT_AT and not n:
        if name == 'stall':
          c.settimeout(None)
          while c.recv(1024): pass       # wait for the close
          return
        if name in ('eof', 'err503', 'ptsback', 'ptsfwd', 'flap'):
          c.sendall(b'0\r\n\r\n')
          return
        if name == 'close':
          return
        if name == 'reset':
          c.sendall(b'1000\r\n' + d[:188])
          c.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                       struct.pack('ii', 1, 0))
          return
      if n and name == 'flap' and m > now + 1 and n < 13:
        c.sendall(b'0\r\n\r\n')
        return
      if armed_at and name == 'churn' and m > now + 0.4:
        return
      if name == 'pcrjump' and armed_at and m > armed_at + FAULT_AT:
        ticks = 7200 * 90000
      if ticks: d = shift(d, ticks)
      if name == 'tiny':
        # spread the packets to the whole PCR interval (about 1000 reads/s)
        k = len(d) // 188
        for o in range(k):
          c.sendall(b'BC\r\n' + d[o*188:o*188+188] + b'\r\n')
          w = self.t0 + t + 0.04 * o / k - time.monotonic()
          if w > 0: time.sleep(w)
        continue
      h = b'%X\r\n' % len(d)
      if not armed_at:
        k = 0
      elif name == 'split' and m > armed_at + FAULT_AT:
        k = random.randint(1, len(h) - 1)
      elif name == 'split1' and not split and m > armed_at + FAULT_AT:
        k = split = 1
      else:
        k = 0
      if k:
        c.sendall(h[:k])
        time.sleep(0.003)
        h = h[k:]
      c.sendall(h + d + b'\r\n')

# -------------------------------------------------------------- tvheadend

def api(path, **kw):
  kw = {k: json.dumps(v) if isinstance(v, (dict, list)) else v
        for k, v in kw.items()}
  r = urllib.request.urlopen('http://127.0.0.1:%d/api/%s' % (HTTP, path),
                             urllib.parse.urlencode(kw).encode(), timeout=10)
  return json.loads(r.read() or b'{}')

class Client(threading.Thread):
  def __init__(self, name, profile, svc, wd):
    super().__init__(daemon=True)
    self.scen, self.profile, self.svc = name, profile, svc
    self.out = os.path.join(wd, '%s.%s' % (name, profile))
    self.t, self.bytes, self.closed = [], 0, None

  def run(self):
    t0 = self.t0 = time.monotonic()
    try:
      r = urllib.request.urlopen(
        'http://127.0.0.1:%d/stream/service/%s?profile=%s' %
        (HTTP, self.svc, self.profile), timeout=RUN)
      with open(self.out, 'wb') as f:
        while True:
          d = r.read1(65536)
          if not d: break
          f.write(d)
          self.bytes += len(d)
          self.t.append(time.monotonic() - t0)
    except OSError:
      pass
    self.closed = time.monotonic() - t0

def churn(svc, until, count):
  """subscribe and unsubscribe at random times (in all reconnection states)"""
  rnd = random.Random(threading.get_ident())
  while time.monotonic() < until:
    try:
      r = urllib.request.urlopen('http://127.0.0.1:%d/stream/service/%s?profile=%s'
            % (HTTP, svc, rnd.choice(['pass', 'matroska'])), timeout=1.5)
      end = time.monotonic() + rnd.random() * 2
      while time.monotonic() < end and r.read1(65536): pass
      r.close()
    except OSError:
      pass
    with lock: count[0] += 1

def dts_check(path):
  """(last dts, max step back, max step forward) of all streams"""
  r = subprocess.run(['ffprobe', '-v', 'quiet', '-show_entries',
      'packet=stream_index,pts_time', '-of', 'csv=p=0', path],
      capture_output=True, text=True).stdout
  last, back, fwd = {}, 0, 0
  for l in r.splitlines():
    f = l.split(',')
    try: i, t = int(f[0]), float(f[1])
    except (ValueError, IndexError): continue
    if i in last:
      back = min(back, t - last[i])
      fwd = max(fwd, t - last[i])
    last[i] = t
  return last, back, fwd

def rss(pid):
  return int(re.search(r'VmRSS:\s+(\d+)', open('/proc/%d/status' % pid).read())[1])

def main():
  global armed_at
  binary = os.path.abspath(sys.argv[1])
  wd = sys.argv[2] if len(sys.argv) > 2 else tempfile.mkdtemp(prefix='tvh-iptv-')
  os.makedirs(wd, exist_ok=True)
  for n in sys.argv[3:] and set(SCEN) - set(sys.argv[3:]): del SCEN[n]
  ts = os.path.join(wd, 'src.ts')
  mkts(ts, RUN + 55)
  cfg = os.path.join(wd, 'config')
  shutil.rmtree(cfg, ignore_errors=True)
  os.mkdir(cfg)
  slices = load(ts)
  log = open(os.path.join(wd, 'tvh.log'), 'w')
  p = subprocess.Popen([binary, '-c', cfg, '--noacl', '--nosatipcli',
      '--http_port', str(HTTP), '--htsp_port', str(HTSP), '--stderr',
      '--debug', 'iptv,iptv-pcr'], stdout=log, stderr=log)
  fails = 0
  try:
    for _ in range(100):
      try: api('serverinfo'); break
      except OSError: time.sleep(0.1)
    cdn = Cdn(slices)
    api('mpegts/network/create', **{'class': 'iptv_network',
        'conf': {'networkname': 'T', 'skipinitscan': False}})
    net = api('mpegts/network/grid')['entries'][0]['uuid']
    for n, (_, conf) in SCEN.items():
      api('mpegts/network/mux_create', uuid=net, conf=dict(conf,
          iptv_muxname=n, enabled=1,
          iptv_url='http://127.0.0.1:%d/live/%s' % (CDN, n)))
    svc = {}
    for _ in range(40):
      time.sleep(0.5)
      svc = {e['multiplex']: e['uuid'] for e in
             api('mpegts/service/grid', limit=999)['entries']}
      scan = [e for e in api('mpegts/mux/grid', limit=999)['entries']
              if e['scan_state'] != 0]
      if len(svc) == len(SCEN) and not scan: break
    missing = set(SCEN) - set(svc)
    if missing: print('no services for', missing)
    armed_at = time.monotonic()
    cl = [Client(n, pr, svc[n], wd) for n in SCEN if n in svc
          for pr in SCEN[n][0]]
    for c in cl: c.start()
    count = [0]
    ch = [threading.Thread(target=churn, daemon=True, args=(svc.get('churn'),
          armed_at + RUN - 6, count)) for _ in range(3 if 'churn' in svc else 0)]
    for t in ch: t.start()
    time.sleep(FAULT_AT)
    m0 = rss(p.pid)
    time.sleep(RUN - FAULT_AT)
    m1 = 0
    if p.poll() is None:
      m1 = rss(p.pid)
      subs = [e.get('service', '') for e in api('status/subscriptions')['entries']]
      stuck = sum('/churn/' in x for x in subs)
      ok = (count[0] > 10 or 'churn' not in svc) and not stuck
      fails += not ok
      print('%-4s churn    %d sessions, %d reconnects, %d stuck subscriptions' %
            ('OK' if ok else 'FAIL', count[0], len(conns['churn']), stuck))
    else:
      fails += 1
    end = {c: (c.closed, list(c.t), c.bytes) for c in cl}
    print('tvheadend: %s, RSS %d -> %d MB' % ('running' if p.poll() is None
          else 'DIED %s' % p.returncode, m0 // 1024, m1 // 1024))
  finally:
    if p.poll() is None: p.terminate()
    try: p.wait(10)
    except subprocess.TimeoutExpired:
      print('FAIL tvheadend does not stop'); fails += 1; p.kill()
  for c in cl:
    closed, t, size = end[c]
    last = t[-1] if t else 0
    gap = max([b - a for a, b in zip(t, t[1:])] or [0])
    ok = closed is None and last > RUN - 4
    if c.scen == 'fileend':
      ok = closed is None and 8 < last < 20
    if c.scen in ('plain', 'tiny', 'split', 'split1', 'pcrjump', 'file', 'fileend'):
      ok = ok and not conns[c.scen]
    info = 'alive=%-5s last_data=%5.1fs max_gap=%4.1fs %5.1fMB reconnects=%s' % (
      closed is None, last, gap, size / 1e6,
      [round(x, 1) for x in conns[c.scen]])
    if c.profile == 'matroska' and t:
      l, back, fwd = dts_check(c.out)
      v = list(l.values())
      ok = ok and len(v) == 2 and abs(v[0] - v[1]) < 2 and \
           back > -0.25 and fwd < 25
      info += ' pts_end=%s back=%.2f fwd=%.2f' % (
        ['%.1f' % x for x in v], back, fwd)
    fails += not ok
    print('%-4s %-8s %-8s %s' % ('OK' if ok else 'FAIL', c.scen, c.profile, info))
  print('%d failed, logs in %s' % (fails, wd))
  return fails > 0

if __name__ == '__main__':
  sys.exit(main())
