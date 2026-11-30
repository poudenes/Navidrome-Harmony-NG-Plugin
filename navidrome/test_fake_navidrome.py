#!/usr/bin/env python3
"""Host test of the navidrome plugin: a fake Navidrome (Subsonic API with token authentication
and a jukebox) on 127.0.0.1:18085, a fake Yamaha MusicCast receiver on 127.0.0.1:18082 (build the
plugin with -DYAMAHA_PORT=18082), the Hub's datagrams, and the now-playing page on port 18790.
Usage: test_fake_navidrome.py <binary> <work dir>"""
import hashlib, http.server, json, os, sys, threading, time, urllib.parse, urllib.request
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
ND_PORT, Y_PORT, WEB_PORT = 18085, 18082, 18790
USER, PASS = 'pi', 's3cr&t pässword'
SONGS = {'s%d' % i: {'id': 's%d' % i, 'title': 'Song "%d"' % i, 'artist': 'Artist %d' % i, 'album': 'Album',
                     'coverArt': 'al-%d' % i, 'duration': 200} for i in range(1, 61)}
PNG = b'\x89PNG\r\n\x1a\n' + b'\0' * 64
lock = threading.Lock()
jb = {'queue': [], 'index': -1, 'playing': False, 'gain': 0.5, 'position': 0}
calls = []
ys = {'power': 'standby', 'volume': 40, 'mute': False, 'input': 'net_radio'}
ycalls = []


class Navidrome(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def answer(self, body, chunked=False, ctype='application/json'):
        data = body if isinstance(body, bytes) else json.dumps(body).encode()
        self.send_response(200)
        self.send_header('Content-Type', ctype)
        self.send_header('Connection', 'close')
        if chunked:  # the plugin must decode a chunked answer too
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            for i in range(0, len(data), 700):
                part = data[i:i + 700]
                self.wfile.write(b'%x\r\n%s\r\n' % (len(part), part))
            self.wfile.write(b'0\r\n\r\n')
        else:
            self.send_header('Content-Length', str(len(data)))
            self.end_headers()
            self.wfile.write(data)
        self.close_connection = True

    def sub(self, extra=None, status='ok', error=None):
        r = {'status': status, 'version': '1.16.1', 'type': 'navidrome'}
        if extra:
            r.update(extra)
        if error:
            r['error'] = error
        return {'subsonic-response': r}

    def do_GET(self):
        u = urllib.parse.urlparse(self.path)
        q = urllib.parse.parse_qs(u.query)
        one = lambda k, d='': q.get(k, [d])[0]
        method = u.path.rsplit('/', 1)[-1]
        if not u.path.startswith('/music/rest/'):
            return self.answer(b'not found')
        if one('u') != USER or one('t') != hashlib.md5((PASS + one('s')).encode()).hexdigest() or len(one('s')) < 6:
            return self.answer(self.sub(status='failed', error={'code': 40, 'message': 'Wrong username or password'}))
        with lock:
            calls.append((method, one('action'), q))
            if method == 'jukeboxControl':
                a = one('action')
                if a == 'set':
                    jb.update(queue=q.get('id', []), index=0, position=0)
                elif a == 'start':
                    jb['playing'] = True
                elif a == 'stop':
                    jb['playing'] = False
                elif a == 'skip':
                    jb.update(index=int(one('index')), position=int(one('offset', '0')))
                elif a == 'shuffle':
                    jb['queue'] = list(reversed(jb['queue']))
                elif a == 'clear':
                    jb.update(queue=[], index=-1, playing=False)
                elif a == 'setGain':
                    jb['gain'] = float(one('gain'))
                pl = {'currentIndex': jb['index'], 'playing': jb['playing'], 'gain': jb['gain'],
                      'position': jb['position']}
                if a == 'get':
                    pl['entry'] = [SONGS[i] for i in jb['queue']]
                    return self.answer(self.sub({'jukeboxPlaylist': pl}), chunked=len(jb['queue']) > 20)
                return self.answer(self.sub({'jukeboxStatus': pl}))
            if method == 'getRandomSongs':
                n = int(one('size', '10'))
                return self.answer(self.sub({'randomSongs': {'song': list(SONGS.values())[:n]}}), chunked=True)
            if method == 'getStarred2':
                return self.answer(self.sub({'starred2': {'song': [SONGS['s7'], SONGS['s8']]}}))
            if method == 'getPlaylists':
                return self.answer(self.sub({'playlists': {'playlist': [{'id': 'pl1', 'name': 'Chill Mix'}]}}))
            if method == 'getPlaylist':
                if one('id') != 'pl1':
                    return self.answer(self.sub(status='failed', error={'code': 70, 'message': 'not found'}))
                return self.answer(self.sub({'playlist': {'id': 'pl1', 'entry': [SONGS['s3'], SONGS['s4'], SONGS['s5']]}}))
            if method == 'getCoverArt':
                return self.answer(PNG, ctype='image/png')
        return self.answer(self.sub(status='failed', error={'code': 0, 'message': 'unknown'}))

    def log_message(self, *a):
        pass


class Yamaha(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        u = urllib.parse.urlparse(self.path)
        q = {k: v[0] for k, v in urllib.parse.parse_qs(u.query).items()}
        parts = u.path.split('/')  # /YamahaExtendedControl/v1/<zone or system>/<call>
        call = parts[-1]
        ycalls.append((parts[-2], call, q))
        r = {'response_code': 0}
        if call == 'getStatus':
            r.update(power=ys['power'], volume=ys['volume'], mute=ys['mute'], input=ys['input'])
        elif call == 'getFeatures':
            r['zone'] = [{'id': 'main', 'range_step': [{'id': 'volume', 'min': 0, 'max': 160, 'step': 1}]}]
        elif call == 'setVolume':
            v = q['volume']
            ys['volume'] += int(q.get('step', 1)) if v == 'up' else -int(q.get('step', 1)) if v == 'down' else int(v) - ys['volume']
        elif call == 'setMute':
            ys['mute'] = q['enable'] == 'true'
        elif call == 'setPower':
            ys['power'] = q['power']
        elif call == 'setInput':
            ys['input'] = q['input']
        data = json.dumps(r).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, *a):
        pass


def serve(port, handler):
    s = http.server.ThreadingHTTPServer(('127.0.0.1', port), handler)
    threading.Thread(target=s.serve_forever, daemon=True).start()


def wait(cond, timeout=3.0):
    end = time.time() + timeout
    while time.time() < end:
        if cond():
            return True
        time.sleep(0.05)
    return False


def web(path, method='GET'):
    req = urllib.request.Request('http://127.0.0.1:%d%s' % (WEB_PORT, path), method=method, data=b'' if method == 'POST' else None)
    with urllib.request.urlopen(req, timeout=5) as r:
        return r.status, r.headers.get('Content-Type'), r.read()


serve(ND_PORT, Navidrome)
serve(Y_PORT, Yamaha)
cfg = {'url': 'http://127.0.0.1:%d/music/app/' % ND_PORT, 'username': USER, 'password': PASS,
       'yamaha_host': '', 'yamaha_zone': 'main', 'volume_step': 5, 'random_count': 25, 'web_port': WEB_PORT,
       'tls_any': False}
p = Plugin(BIN, WORK, 'navidrome')
try:
    # Play with an empty queue: random songs, then start
    p.send('Play', config=cfg)
    check('Play on an empty queue -> 25 random songs playing',
          wait(lambda: jb['playing'] and len(jb['queue']) == 25))
    check('token auth accepted, base path from ".../music/app/"', not p.logged('Wrong username'))
    check('settings kept for a restart', os.path.exists(os.path.join(p.data, 'config.json')))

    p.send('SkipForward', config=cfg)
    check('SkipForward -> index 1', wait(lambda: jb['index'] == 1))
    for a in ('press', 'repeat', 'release'):
        p.send('SkipForward', a, config=cfg)
    check('held SkipForward -> skips once', wait(lambda: jb['index'] == 2) and not wait(lambda: jb['index'] == 3, 0.6))
    jb['position'] = 30
    p.send('SkipBackward', config=cfg)
    check('SkipBackward after 30 s -> start of the same song', wait(lambda: jb['index'] == 2 and jb['position'] == 0 and
                                                                 calls[-1][1] == 'skip'))
    p.send('SkipBackward', config=cfg)
    check('SkipBackward at the start -> previous song', wait(lambda: jb['index'] == 1))

    p.send('PlayPause', config=cfg)
    check('PlayPause while playing -> stop', wait(lambda: not jb['playing']))
    p.send('PlayPause', config=cfg)
    check('PlayPause while paused -> start', wait(lambda: jb['playing']))
    p.send('Pause', config=cfg)
    check('Pause -> stop', wait(lambda: not jb['playing']))

    # Jukebox volume (no Yamaha set)
    p.send('VolumeUp', 'press', config=cfg)
    p.send('VolumeUp', 'repeat', config=cfg)
    p.send('VolumeUp', 'release', config=cfg)
    check('VolumeUp press + repeat -> jukebox gain 0.60', wait(lambda: abs(jb['gain'] - 0.60) < 0.001))
    p.send('Mute', config=cfg)
    check('Mute -> gain 0', wait(lambda: jb['gain'] == 0))
    p.send('Mute', config=cfg)
    check('Mute again -> gain back to 0.60', wait(lambda: abs(jb['gain'] - 0.60) < 0.001))
    p.send('Volume', value=25, config=cfg)
    check('Volume 25 -> gain 0.25', wait(lambda: abs(jb['gain'] - 0.25) < 0.001))

    p.send('playlist:Chill Mix', config=cfg)
    check('playlist by name -> its 3 songs', wait(lambda: jb['queue'] == ['s3', 's4', 's5'] and jb['playing']))
    p.send('PlayFavorites', config=cfg)
    check('PlayFavorites -> starred songs', wait(lambda: jb['queue'] == ['s7', 's8']))
    p.send('Shuffle', config=cfg)
    check('Shuffle', wait(lambda: jb['queue'] == ['s8', 's7']))

    # The now-playing page
    st, ct, body = web('/')
    check('page served', st == 200 and ct.startswith('text/html') and b'api/status' in body)
    st, ct, body = web('/api/status')
    s = json.loads(body)
    check('status: song, cover, volume', s['title'] == 'Song "8"' and s['artist'] == 'Artist 8' and s['cover'] == 'al-8'
          and s['count'] == 2 and s['playing'] and s['volume'] == 25 and s['volume_on'] == 'jukebox')
    st, ct, body = web('/cover?id=al-8')
    check('cover proxied from getCoverArt', st == 200 and ct == 'image/png' and body == PNG)
    st, ct, body = web('/api/cmd?c=SkipForward', 'POST')
    check('page command SkipForward', json.loads(body)['ok'] and wait(lambda: jb['index'] == 1))

    # A long queue: a chunked answer of action=get
    p.send('PlayRandom', config=cfg)
    wait(lambda: len(jb['queue']) == 25)
    st, ct, body = web('/api/status')
    check('status of a 25-song queue (chunked answer)', json.loads(body)['count'] == 25)

    # Volume on the Yamaha
    ycfg = dict(cfg, yamaha_host='127.0.0.1', yamaha_input='optical1', volume_step=3)
    p.send('PowerOn', config=ycfg)
    check('PowerOn -> Yamaha on, input optical1', wait(lambda: ys['power'] == 'on' and ys['input'] == 'optical1'))
    p.send('VolumeUp', config=ycfg)
    check('VolumeUp -> Yamaha volume +3', wait(lambda: ys['volume'] == 43))
    p.send('VolumeDown', config=ycfg)
    check('VolumeDown -> Yamaha volume -3', wait(lambda: ys['volume'] == 40))
    p.send('Volume', value=50, config=ycfg)
    check('Volume 50% -> 80 of 160 (max from getFeatures)', wait(lambda: ys['volume'] == 80))
    p.send('Mute', config=ycfg)
    check('Mute -> Yamaha muted', wait(lambda: ys['mute']))
    st, ct, body = web('/api/status')
    s = json.loads(body)
    check('status: Yamaha volume 50%, muted', s['volume'] == 50 and s['muted'] and s['volume_on'] == 'yamaha')
    p.send('PowerOff', config=ycfg)
    check('PowerOff -> jukebox stopped, Yamaha standby', wait(lambda: ys['power'] == 'standby' and not jb['playing']))

    # Wrong password: logged with a hint, nothing played
    bad = dict(cfg, password='nope')
    p.send('Play', config=bad)
    check('wrong password reported', wait(lambda: p.logged('wrong username or password')))
    st, ct, body = web('/api/status')
    check('page shows the error', 'wrong username or password' in json.loads(body)['error'])
finally:
    rc = p.stop()
check('stops on SIGTERM', rc == 0)

# Restart: the page works from the saved settings before any key press
cfg_ok = dict(cfg)
p = Plugin(BIN, WORK, 'navidrome')
try:
    p.send('Stop', config=cfg_ok)  # puts the good password back in the saved settings
    wait(lambda: not jb['playing'])
finally:
    p.stop()
p = Plugin(BIN, WORK, 'navidrome')
try:
    ok = wait(lambda: p.logged('now-playing page'), 3)
    st, ct, body = web('/api/status')
    check('after a restart: page up from config.json', ok and json.loads(body)['configured'] and json.loads(body)['count'] == 25)
finally:
    p.stop()
print('navidrome: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
