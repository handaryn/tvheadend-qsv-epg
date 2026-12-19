#!/usr/bin/env python3
"""
M3U manager API test - parse (Live TV only), EPG auto-match, save round-trip

Runs a private tvheadend instance with a XMLTV source and a small HTTP server
with a generated supplier playlist.

  support/m3umanager_test.py build.linux/tvheadend [workdir]

Nothing is written outside of the work directory, ports 19981 (HTTP), 19982
(HTSP) and 19990 (playlists) must be free on the localhost.
"""
import http.server, json, os, subprocess, sys, tempfile, threading, time
import urllib.parse, urllib.request
from xml.sax.saxutils import escape

HTTP, HTSP, WEB = 19981, 19982, 19990

# id, names, has logo
EPG = [
  ('SkySpMainEvent.uk',   ['Sky Sports Main Event', '401'], 1),
  ('SkySpMainEventHD.uk', ['Sky Sports Main Event HD', '801'], 1),
  ('SkySpPL.uk',          ['Sky Sports Premier League'], 1),
  ('SkySpFootball.uk',    ['Sky Sports Football'], 1),
  ('SkySpF1.uk',          ['Sky Sports F1'], 1),
  ('SkySpGolf.uk',        ['Sky Sports Golf'], 1),
  ('SkySpNews.uk',        ['Sky Sports News'], 1),
  ('SkySpPlus.uk',        ['Sky Sports+'], 1),
  ('SkySpPlus1.uk',       ['Sky Sports+ Event 1'], 1),
  ('SkySpPlus2.uk',       ['Sky Sports Plus Event 2'], 1),
  ('SkySpPlus12.uk',      ['Sky Sports Plus 12'], 1),
  ('SkyAtlantic.uk',      ['Sky Atlantic HD'], 1),
  ('SkyCinPremiere.uk',   ['Sky Cinema Premiere'], 0),
  ('SkyNews.uk',          ['Sky News'], 1),
  ('SkyCrime.uk',         ['Sky Crime'], 1),
  ('TNTSports1.uk',       ['TNT Sports 1'], 1),
  ('TNTSports2.uk',       ['TNT Sports 2'], 1),
  ('BBCOneLondon.uk',     ['BBC One London'], 1),
  ('BBCOne.uk',           ['BBC One'], 1),
  ('BBCTwo.uk',           ['BBC Two'], 1),
  ('ITV2.uk',             ['ITV2'], 1),
  ('ITV2p1.uk',           ['ITV2 +1'], 1),
  ('Channel4.uk',         ['Channel 4'], 1),
  ('Five.uk',             ['5'], 1),
  ('Film4.uk',            ['Film4'], 1),
  ('Dave.uk',             ['Dave'], 1),
  ('ComedyCentral.us',    ['Comedy Central'], 1),
  ('ComedyCentral.uk',    ['Comedy Central'], 1),
  ('Discovery.uk',        ['Discovery Channel'], 1),
  ('ESPN.us',             ['ESPN'], 1),
  ('RTEOne.ie',           ['RTÉ One'], 1),
  ('A&amp;E.us',          ['A&E'], 1), # the XMLTV IDs are not decoded
]

# supplier name, expected EPG ID (None = must stay unmatched)
MATCH = [
  ('UK: Sky Sports Main Event',              'SkySpMainEvent.uk'),
  ('UK: Sky Sports Main Event FHD',          'SkySpMainEventHD.uk'),
  ('U.K - Sky Sports Main Event 4K',         'SkySpMainEvent.uk'),
  ('UK | SKY SPORTS MAIN EVENT RAW 50FPS',   'SkySpMainEvent.uk'),
  ('UK| Sky Sports Premier League ᴴᴰ ◉',     'SkySpPL.uk'),
  ('[UK] Sky Sports Football UHD (Source 1)', 'SkySpFootball.uk'),
  ('|UK| Sky Sport Football HEVC',           'SkySpFootball.uk'),
  ('UK: Sky Sports F1 HD (Source 2)',        'SkySpF1.uk'),
  ('U.K. : SKY SPORTS F1 ᵁᴴᴰ ³⁸⁴⁰ᴾ',         'SkySpF1.uk'),
  ('UK - SkySports Golf SD',                 'SkySpGolf.uk'),
  ('GB: Sky Sports News H.265',              'SkySpNews.uk'),
  ('UK VIP: Sky Sports News FHD 60fps',      'SkySpNews.uk'),
  ('UK: Sky Sports+ HD',                     'SkySpPlus.uk'),
  ('UK: Sky Sports Plus 1 HD',               'SkySpPlus1.uk'),
  ('UK: Sky Sports+ 01 RAW',                 'SkySpPlus1.uk'),
  ('UK | Sky Sports Plus Event 2 (Source 1)', 'SkySpPlus2.uk'),
  ('U.K - Sky Sports +2 50FPS',              'SkySpPlus2.uk'),
  ('UK: Sky Sports Plus Event 12 FHD',       'SkySpPlus12.uk'),
  ('UK: Sky Sports Plus Event 3 FHD',        None),
  ('UK: Sky Atlantic FHD',                   'SkyAtlantic.uk'),
  ('UK: Sky Atlantik HD',                    'SkyAtlantic.uk'),
  ('UK: Sky Cinema Premiere 4K HDR',         'SkyCinPremiere.uk'),
  ('UK: Sky News UK',                        'SkyNews.uk'),
  ('UK: Sky Prime',                          None),
  ('UK: TNT Sports 1 HD',                    'TNTSports1.uk'),
  ('UK: TNT SPORT 2 UHD',                    'TNTSports2.uk'),
  ('UK: TNT Sports 3 HD',                    None),
  ('UK: TNT Sports 12 HD',                   None),
  ('UK: BBC 1 HD',                           'BBCOne.uk'),
  ('UK: BBC One (London) FHD',               'BBCOneLondon.uk'),
  ('UK: BBC One Wales',                      None),
  ('UK: BBC2',                               'BBCTwo.uk'),
  ('UK: ITV 2 HD',                           'ITV2.uk'),
  ('UK: ITV2+1',                             'ITV2p1.uk'),
  ('UK: ITV 2 +1 SD',                        'ITV2p1.uk'),
  ('UK: ITV 3',                              None),
  ('UK: Channel 4 HD',                       'Channel4.uk'),
  ('UK: Channel 4 +1',                       None),
  ('UK: Channel 5 HD',                       'Five.uk'),
  ('UK: Film Four HD',                       'Film4.uk'),
  ('UK: Dave TV HD',                         'Dave.uk'),
  ('UK: Comedy Central HD',                  'ComedyCentral.uk'),
  ('US: Comedy Central HD',                  'ComedyCentral.us'),
  ('USA | ESPN FHD',                         'ESPN.us'),
  ('UK: ESPN',                               None),
  ('DE: Sky News',                           None),
  ('UK: Discovery HD',                       'Discovery.uk'),
  ('IE: RTE One HD',                         'RTEOne.ie'),
  ('US: A&E HD',                             'A&amp;E.us'),
  ('UK: 4K',                                 None),
  ('UK: 401',                                None),
  ('#### UK SPORTS ####',                    None),
  ('Al Jazeera English',                     None),
  ('',                                       None),
]

fails = 0
playlists = {}

def check(ok, what):
  global fails
  if not ok:
    fails += 1
  print('%s %s' % ('ok  ' if ok else 'FAIL', what))

class Web(http.server.BaseHTTPRequestHandler):
  def do_GET(self):
    data = playlists.get(self.path)
    self.send_response(200 if data else 404)
    self.send_header('Content-Length', str(len(data or b'')))
    self.end_headers()
    self.wfile.write(data or b'')
  def log_message(self, *a): pass

def api(path, timeout=60, **kw):
  kw = {k: json.dumps(v) if isinstance(v, (dict, list)) else v
        for k, v in kw.items()}
  r = urllib.request.urlopen('http://127.0.0.1:%d/api/%s' % (HTTP, path),
                             urllib.parse.urlencode(kw).encode(), timeout=timeout)
  return json.loads(r.read().decode() or '{}')

def m3um(method, **kw):
  rq = urllib.request.Request('http://127.0.0.1:%d/api/m3umanager/%s' % (HTTP, method),
                              json.dumps(kw).encode(),
                              {'Content-Type': 'application/json'})
  return json.loads(urllib.request.urlopen(rq, timeout=120).read().decode())

def wait(fcn, timeout=20):
  end = time.time() + timeout
  while time.time() < end:
    r = fcn()
    if r: return r
    time.sleep(0.2)
  return fcn()

def xmltv(path):
  with open(path, 'w') as f:
    f.write('<?xml version="1.0" encoding="UTF-8"?>\n<tv>\n')
    for cid, names, logo in EPG:
      f.write('<channel id="%s">' % cid)
      for n in names:
        f.write('<display-name>%s</display-name>' % escape(n))
      if logo:
        f.write('<icon src="http://logo.test/%d.png"/>' % EPG.index((cid, names, logo)))
      f.write('</channel>\n')
    now = time.time()
    for cid, _, _ in EPG:
      f.write('<programme start="%s" stop="%s" channel="%s"><title>X</title></programme>\n' % (
              time.strftime('%Y%m%d%H%M%S +0000', time.gmtime(now)),
              time.strftime('%Y%m%d%H%M%S +0000', time.gmtime(now + 3600)),
              cid))
    f.write('</tv>\n')

def entry(name, url, group='UK', attrs=''):
  return '#EXTINF:-1 tvg-id="" tvg-name="%s" tvg-logo="" group-title="%s"%s,%s\n%s\n' % (
         name, group, attrs, name, url)

def supplier(total, live, pad):
  l = ['#EXTM3U\n']
  for i in range(live):
    l.append(entry('%s #%d' % (MATCH[i % 10][0], i),
                   'http://cdn.test:80/user/pass/%d' % i, 'UK | LIVE ' + 'x' * pad))
  for i in range(total - live):
    kind, ext = (('movie', 'mkv'), ('series', 'mp4'), ('movie', 'avi'))[i % 3]
    l.append(entry('Film %d (2020)' % i, 'http://cdn.test:80/%s/user/pass/%d.%s' % (
                   kind, i, ext), 'VOD ' + 'x' * pad))
  return ''.join(l).encode()

# ---------------------------------------------------------------- tests

def test_parse():
  live = ['http://h/u/p/1', 'http://h/live/u/p/2.ts', 'http://h/u/p/3.m3u8?x=/movie/a.mp4',
          'http://movie.test/u/p/4', 'https://h/movies/5.ts']
  vod  = ['http://h/movie/u/p/1.ts', 'http://h/series/u/p/2', 'http://h/x/3.mp4',
          'http://h/x/4.MKV?token=1', 'http://h/x/5.avi', 'https://h/Series/u/p/6.ts']
  text = '#EXTM3U\n' + ''.join(entry('C%d' % i, u, 'G%d' % (u in vod))
                               for i, u in enumerate(live + vod))
  r = m3um('parse', content=text)
  check(r['total'] == 11 and r['vod'] == 0, 'parse: all entries without the filter')
  r = m3um('parse', content=text, live_only=1)
  check([c['url'] for c in r['channels']] == live and r['vod'] == len(vod) and
        [g['name'] for g in r['groups']] == ['G0'], 'parse: Live TV only')

  total, live = 166867, 12000
  playlists['/big.m3u'] = data = supplier(total, live, 270) # over 64 MB
  for only in (1, 0):
    t = time.time()
    r = m3um('parse', url='http://127.0.0.1:%d/big.m3u' % WEB, live_only=only)
    check(r.get('total') == (live if only else total) and
          r['vod'] == (total - live if only else 0),
          'parse: %d MB with %d entries, live_only=%d: %s channels in %.1fs' % (
          len(data) >> 20, total, only, r.get('total'), time.time() - t))
  playlists['/big.m3u'] = None

def test_epg_channels():
  r = api('m3umanager/epg_channels')
  check(r['total'] == len(EPG) and {e['id'] for e in r['entries']} == {e[0] for e in EPG},
        'epg_channels: all channels')
  r = api('m3umanager/epg_channels', query='sports plus', start=0, limit=1)
  check(r['total'] == 4 and len(r['entries']) == 1, 'epg_channels: query and limit')
  r = api('m3umanager/epg_channels', query='skynews.UK')
  check([(e['id'], e['name'], e['icon'][:16]) for e in r['entries']] ==
        [('SkyNews.uk', 'Sky News', 'http://logo.test')], 'epg_channels: query by ID')

def test_automatch():
  r = m3um('automatch_epg', channels=[{'idx': i * 10, 'name': n}
                                      for i, (n, _) in enumerate(MATCH)])
  got = {m['idx'] // 10: m for m in r['matches']}
  good = 0
  for i, (n, exp) in enumerate(MATCH):
    res = got.get(i, {}).get('tvg_id')
    good += res == exp
    if res != exp:
      check(False, 'automatch: %r -> %s, expected %s' % (n, res, exp))
  check(good == len(MATCH), 'automatch: %d of %d names' % (good, len(MATCH)))

  r = m3um('automatch_epg', channels=[
        {'name': 'Comedy Central', 'group': 'US | Entertainment'},
        {'name': 'Comedy Central', 'group': 'UK Entertainment', 'tvg_logo': 'http://my/logo.png'},
        {'name': 'UK: Dave', 'tvg_id': 'custom'},
        {'name': 'UK: Sky Cinema Premiere'}])
  m = {e['idx']: e for e in r['matches']}
  check(m[0]['tvg_id'] == 'ComedyCentral.us' and m[1]['tvg_id'] == 'ComedyCentral.uk',
        'automatch: country from the group')
  check('tvg_logo' in m[0] and 'tvg_logo' not in m[1] and 'tvg_logo' not in m[3],
        'automatch: only a blank logo is filled')
  check(2 not in m, 'automatch: existing ID is kept')
  r = m3um('automatch_epg', overwrite=1, channels=[{'name': 'UK: Dave', 'tvg_id': 'custom'}])
  check(r['matched'] == 1, 'automatch: overwrite')

  t = time.time()
  r = m3um('automatch_epg', channels=[{'name': 'UK: Unknown Station %d HD' % i}
                                      for i in range(50000)])
  check(r['matched'] == 0, 'automatch: 50000 names in %.1fs' % (time.time() - t))

def test_save(folder):
  text = '#EXTM3U\n' + ''.join(entry(n, 'http://h/u/p/%d' % i, 'UK', ' tvg-rec="3"')
                               for i, (n, _) in enumerate(MATCH))
  chans = m3um('parse', content=text)['channels']
  for m in m3um('automatch_epg', channels=[dict(c, idx=i) for i, c in enumerate(chans)])['matches']:
    c = chans[m['idx']]
    c['tvg_id'] = m['tvg_id']
    if 'tvg_logo' in m: c['tvg_logo'] = m['tvg_logo']
  chans[-1]['tvg_id'] = ' my "custom"\n id '
  keys = ('name', 'group', 'tvg_id', 'tvg_logo', 'url')
  want = [tuple(c.get(k) for k in keys) for c in chans]
  want[-1] = want[-1][:2] + ("my 'custom'  id",) + want[-1][3:]
  for tpl in ('raw', 'ffmpeg_copy'):
    name = tpl + '.m3u'
    r = m3um('save', folder=folder, filename=name, pipe_template=tpl, channels=chans)
    check(r['success'] and r['channel_count'] == len(chans), 'save: ' + tpl)
    r = m3um('parse', folder=folder, filename=name)
    check([tuple(c.get(k) for k in keys) for c in r['channels']] == want and
          all(c['attrs']['tvg-rec'] == '3' for c in r['channels']) and not r['ota_epg'],
          'round-trip: ' + tpl)
    # save again, the file must not change
    old = open(os.path.join(folder, name)).read()
    m3um('save', folder=folder, filename=name, pipe_template=tpl, overwrite=1,
         channels=r['channels'])
    check(open(os.path.join(folder, name)).read() == old, 'round-trip: %s is stable' % tpl)
    lines = [l for l in old.split('\n') if l.startswith('#EXTINF')]
    check(all(l.count(' tvg-id="') <= 1 and l.count(' tvg-logo="') <= 1 and
              l.count(' tvh-epg="disable"') == 1 and ' tvg-id=""' not in l
              for l in lines), 'attributes: ' + tpl)

def test_network(folder):
  """ The automatic network must create (and update) muxes without the OTA EPG """
  chans = [{'name': 'A', 'url': 'http://127.0.0.1:%d/none1' % WEB, 'tvg_id': 'ITV2.uk'},
           {'name': 'B', 'url': 'http://127.0.0.1:%d/none2' % WEB,
            'attrs': {'tvh-epg': 'force'}}]
  save = lambda **kw: m3um('save', folder=folder, filename='net.m3u', overwrite=1,
                           channels=chans, **kw)
  muxes = lambda: {m['iptv_url'][-5:]: m for m in api('mpegts/mux/grid')['entries']}
  def create(name, url):
    return api('mpegts/network/create', **{'class': 'iptv_auto_network', 'conf': {
               'networkname': name, 'url': url, 'scan_create': 0}})
  url = save()['file_url']
  create('M3U', url)
  m = wait(lambda: len(muxes()) == 2 and muxes()) or {}
  check(len(m) == 2 and all(x['epg'] == 0 for x in m.values()),
        'network: OTA EPG is disabled in the new muxes')
  check(m['none1']['iptv_epgid'] == 'ITV2.uk', 'network: EPG ID is passed')
  # existing muxes follow the playlist
  save(ota_epg=1)
  check(m3um('parse', folder=folder, filename='net.m3u')['ota_epg'],
        'parse: the OTA EPG option is restored')
  uuid = api('mpegts/network/grid')['entries'][0]['uuid']
  # the playlist is fetched again when the URL is changed
  for n in ('a', 'b'):
    os.symlink('net.m3u', os.path.join(folder, n + '.m3u'))
  refetch = lambda n: api('idnode/save', node={'uuid': uuid,
                          'url': 'file://%s/%s.m3u' % (folder, n)})
  refetch('a')
  check(wait(lambda: [muxes()[k]['epg'] for k in ('none1', 'none2')] == [1, 2]),
        'network: OTA EPG allowed, "force" is kept')
  save()
  refetch('b')
  check(wait(lambda: [x['epg'] for x in muxes().values()] == [0, 0]),
        'network: OTA EPG is disabled in the existing muxes')

def main():
  binary = os.path.abspath(sys.argv[1])
  wd = sys.argv[2] if len(sys.argv) > 2 else tempfile.mkdtemp(prefix='tvh-m3um-')
  cfg, lists = os.path.join(wd, 'cfg'), os.path.join(wd, 'list')
  os.makedirs(cfg, exist_ok=True)
  xmltv(os.path.join(wd, 'epg.xml'))
  web = http.server.ThreadingHTTPServer(('127.0.0.1', WEB), Web)
  threading.Thread(target=web.serve_forever, daemon=True).start()
  log = open(os.path.join(wd, 'tvh.log'), 'w')
  p = subprocess.Popen([binary, '-c', cfg, '--noacl', '--nosatipcli',
      '--http_port', str(HTTP), '--htsp_port', str(HTSP), '--stderr'],
      stdout=log, stderr=log)
  try:
    for _ in range(100):
      try: api('serverinfo'); break
      except OSError: time.sleep(0.1)
    r = m3um('automatch_epg', channels=[{'name': 'X'}])
    check(not r['success'] and r['error'], 'automatch: error without EPG channels')
    api('epggrab/source/create', conf={'enabled': True, 'name': 'T', 'kind': 1,
        'target': os.path.join(wd, 'epg.xml')})
    src = api('epggrab/source/grid')['entries'][0]['uuid']
    api('epggrab/source/run', uuid=src)
    check(wait(lambda: api('m3umanager/epg_channels')['total'] == len(EPG)), 'EPG is loaded')
    test_parse()
    test_epg_channels()
    test_automatch()
    test_save(lists)
    test_network(lists)
    check(p.poll() is None, 'tvheadend is running')
  finally:
    p.terminate()
    try: p.wait(15)
    except subprocess.TimeoutExpired: p.kill()
  print('%s, %d failure(s), log in %s' % ('FAILED' if fails else 'PASSED', fails, wd))
  return 1 if fails else 0

if __name__ == '__main__':
  sys.exit(main())
