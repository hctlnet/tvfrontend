# SPDX-License-Identifier: GPL-3.0-or-later
# A made-up tvheadend (the calls of the page for reception and scan) and a
# made-up dish positioner for the PC test: scans, a blind scan, the live view,
# an LNB alignment and a dish that turns, without a tuner or a dish in use.
# Networks, transponders and services are invented.
#   python3 -I faketvh.py [port]        listens on 127.0.0.1 (default 19981)
#   UITEST_TVH=127.0.0.1:19981 UITEST_DISH=127.0.0.1:19981 ./build/uitest ... server shot
# Variants, by the environment: FAKE_PLAIN=1 a tvheadend without blind scan,
# alignment and ways; FAKE_USER=1 one that refuses every call of the API;
# FAKE_LOGIN=user:password asks for a login (digest); FAKE_BUSY=0 nobody receives;
# FAKE_UNICABLE=1 the live view only gets a user band of Unicable, 45 MHz wide;
# FAKE_HOLD=8 the second tuner of a live view becomes free after 8 seconds only;
# FAKE_STUCK=1 some transponders wait for a scan that no tuner can do, the
# others of the network "Vela 30W" as well when a scan of it is started;
# FAKE_LOST=1 the positioner is not sure of its position; FAKE_FAIL=create|copy|store
# that step of setting up a satellite is refused. There is one more satellite in
# the sky than in the networks, at 47.5W: the live view shows what the dish sees.
import hashlib, json, math, os, random, re, select, socket, sys, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

PLAIN = os.environ.get('FAKE_PLAIN') == '1'
REFUSE = os.environ.get('FAKE_USER') == '1'
LOGIN = os.environ.get('FAKE_LOGIN', '')
BUSY = os.environ.get('FAKE_BUSY', '1') == '1'
HOLD = float(os.environ.get('FAKE_HOLD', '0'))
SPAN_MAX = 45000 if os.environ.get('FAKE_UNICABLE') == '1' else 200000
STUCK = os.environ.get('FAKE_STUCK') == '1'
FAIL = os.environ.get('FAKE_FAIL', '')
SPEED = float(os.environ.get('FAKE_SPEED', '18.4'))
T0 = time.time()
lock = threading.RLock()
rnd = random.Random(7)


def uid(*a):
    return hashlib.md5(repr(a).encode()).hexdigest()


# ---- networks, transponders, services ----

SATS = [('30.0W', -30.0, 'Vela 30W', 'rotor'), ('5.0W', -5.0, 'Pavo 5W', 'rotor'), ('9.0E', 9.0, 'Lyra 9E', 'rotor'),
        ('13.0E', 13.0, 'Corvus 13E', 'fixed rotor'), ('19.2E', 19.2, 'Aquila 19.2E', 'fixed rotor'),
        ('28.2E', 28.2, 'Cygnus 28.2E', 'rotor'), ('42.0E', 42.0, 'Orion 42E', 'rotor')]
WORDS = ['Alpen', 'Nord', 'Metro', 'Studio', 'Planet', 'Arena', 'Casa', 'Panorama', 'Echo', 'Prisma', 'Delta', 'Largo']
KINDS = ['TV', 'Kultur', 'Sport', 'Kino', 'Musik', 'Info', 'Radio', 'Shop', 'Kids', 'Doku']
nets, muxes, services = [], {}, {}


def make():
    for pos, lon, name, ways in SATS:
        net = {'uuid': uid('net', name), 'networkname': name, 'pnetworkname': '', 'enabled': True, 'class': 'dvb_network_dvbs',
               'orbital_pos': pos, 'lon': lon}
        if not PLAIN:
            net['ways'] = ways
        nets.append(net)
        ml = muxes[net['uuid']] = []
        f = 10714000
        while f < 12740000:
            for pol in 'HV':
                if rnd.random() < 0.25:
                    continue
                s2 = rnd.random() < 0.6
                sr = rnd.choice([27500, 22000, 29500, 30000, 6200, 2400] if s2 else [27500, 22000]) * 1000
                ff = f + rnd.randrange(-900, 900) + (9000 if pol == 'V' else 0)
                r = rnd.random()
                ok = r < 0.72
                cn = rnd.uniform(7.5, 16.5)
                nm = '%g%s' % (round(ff / 1000), pol)
                m = {'uuid': uid('mux', name, ff, pol), 'name': nm, 'network': name, 'network_uuid': net['uuid'],
                     'delsys': 'DVB-S2' if s2 else 'DVB-S', 'frequency': ff, 'symbolrate': sr, 'polarisation': pol,
                     'modulation': rnd.choice(['PSK/8', 'QPSK', '16APSK']) if s2 else 'QPSK', 'fec': rnd.choice(['2/3', '3/4', '5/6', 'AUTO']),
                     'enabled': 1 if r < 0.95 else -1, 'scan_state': 0, 'scan_result': 1 if ok else 2,
                     'scan_lock': 2 if ok or r > 0.9 else 0, 'num_svc': 0, 'num_chn': 0, 'onid': 40 + len(ml), 'tsid': 1000 + len(ml) * 7,
                     'pnetwork_name': '', 'created': T0 - 8e6, 'scan_tried': T0 - 9000 - rnd.random() * 1e5, 'scan_last': T0 - 9000 if ok else T0 - 9e5,
                     'cn': cn}
                if not PLAIN:
                    a, b = 'l' if ok else 'n', cn + rnd.uniform(0.5, 2.5)
                    m['cn_scan'] = 'f:%s:%d r:l:%d' % (a, cn * 100, b * 100) if ways == 'fixed rotor' and ok else 'r:l:%d' % (b * 100) if ok else 'r:n:%d' % 210
                    m['cn_need'] = round(rnd.uniform(5.2, 9.8), 1)
                    if ways == 'fixed rotor' and ok:
                        m['cn_fixed_saved'] = '%d:1:%d:%d:%d' % (cn * 100, T0 - 9000, cn * 100 + 40, T0 - 9e5)
                    m['cn_rotor_saved'] = '%d:1:%d:%d:%d' % (b * 100, T0 - 9000, b * 100, T0 - 9000) if ok else '0:2:%d:0:0' % (T0 - 9000)
                ml.append(m)
                sl = services[m['uuid']] = []
                for k in range(rnd.randrange(1, 14) if ok and sr > 7000000 else 1 if ok else 0):
                    kind = rnd.choice(KINDS)
                    enc = rnd.random() < 0.4
                    sl.append({'uuid': uid('svc', m['uuid'], k), 'svcname': '%s %s%s' % (rnd.choice(WORDS), kind, ' HD' if s2 and kind != 'Radio' else ''),
                               'provider': rnd.choice(['MEDIA ONE', 'Kanalverbund', 'SKYLINE']), 'sid': 4000 + len(ml) * 20 + k,
                               'dvb_servicetype': 2 if kind == 'Radio' else 25 if s2 else 1, 'enabled': True, 'encrypted': enc,
                               'caid': '0500:040600' if enc else '', 'channel': [uid('ch', k)] if rnd.random() < 0.4 else [], 'last_seen': T0 - 9000})
                m['num_svc'] = len(sl)
                m['num_chn'] = sum(1 for s in sl if s['channel'])
            f += rnd.choice([19500, 29500, 39000, 58500])
    ip = {'uuid': uid('net', 'IPTV'), 'networkname': 'IPTV', 'pnetworkname': '', 'enabled': True, 'class': 'iptv_auto_network',
          'orbital_pos': '', 'lon': None, 'max_streams': 0}
    nets.append(ip)
    muxes[ip['uuid']] = [{'uuid': uid('mux', 'iptv', i), 'name': 'Stream %d' % (i + 1), 'network': 'IPTV', 'network_uuid': ip['uuid'], 'enabled': 1,
                          'scan_state': 0, 'scan_result': 1, 'num_svc': 1, 'num_chn': 1, 'onid': 65536, 'tsid': 65536} for i in range(8)]
    for m in muxes[ip['uuid']]:
        services[m['uuid']] = [{'uuid': uid('svc', m['uuid']), 'svcname': m['name'], 'provider': '', 'sid': 1, 'dvb_servicetype': 1,
                                'enabled': True, 'encrypted': False, 'channel': [uid('c')]}]


make()
NET = {n['uuid']: n for n in nets}


def find_mux(u):
    for l in muxes.values():
        for m in l:
            if m['uuid'] == u:
                return m


# ---- the dish ----

class Dish:
    """turns 23 counts (a degree) in 1.25 seconds, or FAKE_SPEED counts a second"""
    sats = [('%g%s' % (abs(l), 'W' if l < 0 else 'E'), l) for l in
            (-58, -45, -37.5, -30, -24.5, -15, -8, -5, -0.8, 3.1, 4.8, 7, 9, 10, 13, 16, 19.2, 21.6, 23.5, 26, 28.2, 31.5, 36, 39, 42, 46, 52.5, 62, 68.5, 75, 80.1)]

    def __init__(self):
        # numbered from the east, every second number is free
        self.places = {2 + 2 * i: {'name': n, 'lon': l, 'x': self.x(l), 'y': self.y(l), 'pol_hv': 90, 'pol_lr': 45}
                       for i, (n, l) in enumerate(sorted(self.sats, key=lambda s: -s[1]))}
        self.a = self.b = (float(self.x(9.0)), float(self.y(9.0)))
        self.t = 0

    @staticmethod
    def x(lon):
        return int(37143 + lon * 23)

    @staticmethod
    def y(lon):
        return int(33200 - lon * lon / 60)

    def at(self):
        d, dx, dy = (time.time() - self.t) * SPEED, self.b[0] - self.a[0], self.b[1] - self.a[1]
        far = max(abs(dx), abs(dy))
        return self.b if far <= d else (self.a[0] + math.copysign(min(d, abs(dx)), dx), self.a[1] + math.copysign(min(d, abs(dy)), dy))

    def lon(self):
        return (self.at()[0] - 37143) / 23

    def to(self, x, y):
        if (x, y) != self.b:
            self.a, self.b, self.t = self.at(), (float(x), float(y)), time.time()

    def go(self, lon):
        if abs(self.x(lon) - self.b[0]) > 1:
            self.to(self.x(lon), self.y(lon))

    def turning(self):
        return self.at() != self.b

    def status(self):
        t, (x, y) = self.turning(), self.at()
        r = {'x': int(x), 'y': int(y), 'lon': round(self.lon(), 1), 'status': 'Moving' if t else 'Idle', 'auto': t,
             'position_uncertain': os.environ.get('FAKE_LOST') == '1'}
        if t:
            r.update(target_x=int(self.b[0]), target_y=int(self.b[1]), dx=1 if self.b[0] > x else -1, dy=0)
        return r

    def order(self, path, a):
        """a POST of the positioner: status, answer"""
        num = lambda k: int(a[k]) if re.fullmatch(r'\d+', a.get(k, '')) else None
        if path == '/api/stop':
            self.a = self.b = tuple(float(int(v)) for v in self.at())
            return 200, {'success': True}
        if path == '/api/goto':
            if ('slot' in a) + ('lon' in a) + ('x' in a or 'y' in a) != 1:
                return 400, {'error': 'Give one target: slot, or lon, or x and y'}
            if 'slot' in a:
                p = self.places.get(num('slot'))
                if not p:
                    return 200, {'success': False, 'error': 'No satellite is stored in this slot'}
                x, y = p['x'], p['y']
            elif 'lon' in a:
                x, y = self.x(float(a['lon'])) + 6, self.y(float(a['lon'])) - 4  # (worked out, so not quite there)
            else:
                x, y = num('x'), num('y')
            self.to(x, y)
            return 200, {'success': True, 'x': x, 'y': y}
        slot = num('slot')
        if slot is None or slot > 255:
            return 400, {'error': 'slot must be a whole number from 0 to 255'}
        if self.turning():
            return 409, {'error': 'Stop the dish first: storing needs the flash'}
        if path == '/api/satellite/delete':
            if slot not in self.places:
                return 404, {'error': 'No satellite is stored in this slot'}
            del self.places[slot]
            return 200, {'success': True}
        if path == '/api/satellite':
            if FAIL == 'store':
                return 200, {'success': False, 'error': 'The flash did not take the satellite'}
            if 'name' not in a:
                return 400, {'error': 'name is missing'}
            p = self.places.setdefault(slot, {'lon': None})
            x, y = (num('x'), num('y')) if 'x' in a else (int(v) for v in self.at())
            p.update(name=a['name'].encode()[:15].decode(errors='ignore'), x=x, y=y, pol_hv=num('pol_hv') if 'pol_hv' in a else 80, pol_lr=num('pol_lr') if 'pol_lr' in a else 35)
            if 'lon' in a:
                p['lon'] = float(a['lon']) if a['lon'] else None
            return 200, {'success': True}
        return 404, {'error': 'unknown'}


dish = Dish()

# ---- tuners, subscriptions, scans ----

TUNERS = ['Tuner A : DVB-S #0', 'Tuner A : DVB-S #1', 'Tuner B : DVB-S #0', 'Tuner B : DVB-S #1', 'Tuner C : DVB-S #0']
on_tuner = {}   # name -> (mux, network name, who, since)
scanq = []      # mux uuids
errors = {t: 0 for t in TUNERS}


def network_of(m):
    return NET[m['network_uuid']]


def take(m, who):
    for t in TUNERS[::-1]:
        if t not in on_tuner:
            on_tuner[t] = (m, network_of(m)['networkname'], who, time.time())
            if network_of(m).get('ways') == 'rotor':
                dish.go(network_of(m)['lon'])
            return t


def let_go(who):
    for t in list(on_tuner):
        if on_tuner[t][2] == who:
            del on_tuner[t]


def first_ok(name, k):
    return [m for m in muxes[uid('net', name)] if m['scan_result'] == 1 and m['num_svc'] > 2][k]


if BUSY:
    for t, n, k, who in ((TUNERS[0], 'Aquila 19.2E', 3, 'tv1'), (TUNERS[1], 'Aquila 19.2E', 9, 'tv2')):
        on_tuner[t] = (first_ok(n, k), n, who, T0)


def scanner():
    if STUCK:
        for m in [m for n in ('Vela 30W', 'Orion 42E') for m in muxes[uid('net', n)][:5]]:
            m['scan_state'] = 1
    while True:
        time.sleep(0.2)
        with lock:
            if STUCK:
                scanq[:] = [x for x in scanq if network_of(find_mux(x))['networkname'] != 'Vela 30W']
            for t in list(on_tuner):
                m, _, who, since = on_tuner[t]
                if who == 'scan' and time.time() - since > 1.6 and not (network_of(m).get('ways') == 'rotor' and dish.turning()):
                    del on_tuner[t]
                    m['scan_state'] = 0
                    m['scan_tried'] = time.time()
                    if m['scan_result'] == 0 or (m['scan_result'] == 2 and rnd.random() < 0.3):
                        m['scan_result'], m['scan_lock'] = 1, 2
                        n = rnd.randrange(1, 9)
                        services[m['uuid']] = [{'uuid': uid('new', m['uuid'], k), 'svcname': 'Neu %d' % (k + 1), 'provider': 'MEDIA ONE', 'sid': 100 + k,
                                                'dvb_servicetype': 25, 'enabled': True, 'encrypted': k % 3 == 0, 'channel': []} for k in range(n)]
                        m['num_svc'] = n
            while scanq and len(on_tuner) < len(TUNERS) - 1:
                m = find_mux(scanq.pop(0))
                m['scan_state'] = 3
                take(m, 'scan')


def wobble(m, t):
    return m.get('cn', 12) + 0.25 * math.sin(time.time() / 7 + len(t)) + rnd.uniform(-0.12, 0.12)


def inputs():
    out = []
    for t in TUNERS:
        e = {'uuid': uid('adapter', t), 'input': t, 'stream': '', 'subs': 0, 'weight': 0, 'signal': 0, 'signal_scale': 0, 'snr': 0, 'snr_scale': 0,
             'unc': 0, 'te': 0, 'cc': 0, 'bps': 0}
        if t in on_tuner:
            m, n, who, since = on_tuner[t]
            away = network_of(m).get('ways') == 'rotor' and dish.turning()
            if t.endswith('#1') and who.startswith('tv'):
                errors[t] += 1
            e.update(uuid=uid('mmi', t, m['uuid']), stream='%s in %s' % (m['name'], n), subs=1, weight=100, unc=errors[t], snr_scale=2, signal_scale=2,
                     snr=int((0.0 if away else wobble(m, t)) * 1000), signal=int((-71 if away else -41 + m.get('cn', 12) / 3 + rnd.uniform(-0.2, 0.2)) * 1000),
                     bps=0 if away else 41000000 + rnd.randrange(900000))
        out.append(e)
    return out


def subscriptions():
    out = []
    for i, (t, (m, n, who, since)) in enumerate(sorted(on_tuner.items())):
        s = services.get(m['uuid']) or [{'svcname': ''}]
        e = {'id': i + 1, 'start': int(since), 'state': 'Running', 'title': {'scan': 'scan', 'finder': 'HTTP', 'blind': 'Blind scan'}.get(who, 'TVF'),
             'service': '%s/%s/%s/%s' % (t, n, m['name'], s[0]['svcname'])}
        if who.startswith('tv'):
            e.update(username=who, channel=s[0]['svcname'], hostname='192.0.2.%d' % (20 + i))
        out.append(e)
    return out


# ---- blind scan: a spectrum made of the transponders of the network, and some that are not in it ----

blind = {}  # network -> state


def carriers(net, pol):
    out = [(m['frequency'], m['symbolrate'], m['cn'] + (0 if m['scan_result'] == 1 else -4)) for m in muxes[net]
           if m.get('polarisation') == pol and m.get('scan_result') != 0 and not (m['scan_result'] == 2 and not m['scan_lock'])]
    r = random.Random(net + pol)
    for i in range(5):
        out.append((10760000 + i * 390000 + r.randrange(150000), r.choice([1500, 3300, 6600, 22000]) * 1000, r.uniform(4, 12)))
    return sorted(out)


SKY = [(n['lon'], n['uuid']) for n in nets if n['lon'] is not None] + [(-47.5, 'hidden')]


def in_the_dish(pol):
    """the carriers of the satellite the dish looks at, weaker beside it"""
    x, y = dish.at()
    lon, net = min(SKY, key=lambda s: abs(Dish.x(s[0]) - x))
    loss = ((Dish.x(lon) - x) ** 2 + (Dish.y(lon) - y) ** 2) * 0.09
    if net == 'hidden':
        r = random.Random('hidden' + pol)
        cs = [(10965000 + i * 58000 + r.randrange(9000), r.choice([30000, 27500, 6600]) * 1000, r.uniform(9, 15)) for i in range(28)]
    else:
        cs = carriers(net, pol)
    return [(f, sr, cn - loss) for f, sr, cn in cs if cn - loss > 0.5]


def level_at(f, cs, noise):
    p = 10 ** (noise / 10)
    for fc, sr, cn in cs:
        half = sr / 2000 * 1.18
        d = abs(f - fc)
        if d < half * 1.25:
            shape = 1 if d < half * 0.85 else max(0, 1 - (d - half * 0.85) / (half * 0.4))
            p += 10 ** ((noise + cn) / 10) * shape
    return 10 * math.log10(p)


def spectrum(net, pol, f0=10700000, f1=12750000, n=8000):
    cs = carriers(net, pol)
    r = random.Random(pol + net)
    fr, lv, step = [], [], (f1 - f0) / n
    k = 0
    for i in range(n):
        f = f0 + i * step
        while k < len(cs) and cs[k][0] + 45000 < f:
            k += 1
        near = [c for c in cs[k:k + 6] if abs(c[0] - f) < 45000]
        noise = -58 - (f - f0) / 1e6 * 1.5 + 1.1 * math.sin(f / 240000)
        fr.append(int(f))
        lv.append(int((level_at(f, near, noise) + r.uniform(-0.35, 0.35)) * 100))
    ff = list(range(int(f0), int(f1) + 1, 20000))
    return {'freq': fr, 'level': lv, 'noise': -5900, 'floor_freq': ff, 'floor': [int((-58 - (f - f0) / 1e6 * 1.5 + 1.1 * math.sin(f / 240000)) * 100) for f in ff],
            'time': int(time.time()), 'element': 'Tuner C : DVB-S #0', 'path': 'rotor',
            'carriers': [{'freq': c[0], 'bw': int(c[1] * 1.35 / 1000), 'sr': c[1], 'snr': int(c[2] * 100), 'peak': -4500} for c in cs]}


def blind_state(net):
    b = blind.get(net)
    if b is None:
        b = blind[net] = {'state': 'done', 'pols': {}, 'slices': 0, 'slice': 0}
        if NET[net]['networkname'].startswith('Aquila'):
            b['pols'] = {'H': spectrum(net, 'H'), 'V': spectrum(net, 'V')}
    return b


def blind_run(net, pols):
    b = blind_state(net)
    b.update(state='running', slices=8 * len(pols), slice=0, error='', pol='')
    n = NET[net]
    with lock:
        if n.get('ways') == 'rotor':
            dish.go(n['lon'])
        take(muxes[net][0], 'blind')
    while dish.turning():
        time.sleep(0.2)
    for p in pols:
        b['pol'] = p
        for k in range(8):
            b['slice'] += 1  # (the one being swept, from 1)
            time.sleep(0.35)
            if b['state'] != 'running':
                break
        if b['state'] != 'running':
            break
        time.sleep(0.5)  # (the search for the carriers)
        b['pols'][p] = spectrum(net, p)
    with lock:
        let_go('blind')
    if b['state'] == 'running':
        b['state'] = 'done'


# ---- live view ----

live = {'run': 0, 'net': None, 'until': 0, 'lock': None, 'path': None}
box = []


def live_loop():
    while True:
        time.sleep(0.25)
        if not live['net'] or time.time() > live['until']:
            live['net'] = None
            continue
        c, s, p, net = live['freq'], live['span'], live['pol'], live['net']
        cs = in_the_dish(p) if live['path'] == 'rotor' else carriers(net, p)
        n = 400
        gain = 1.2 * math.sin(time.time() / 5)
        w = min(s, SPAN_MAX)
        fr = [int(c - w / 2 + w * i / (n - 1)) for i in range(n)]
        lv = [int((level_at(f, [(a, b, cn + gain) for a, b, cn in cs], -60) + rnd.uniform(-0.4, 0.4)) * 100) for f in fr]
        m = {'notificationClass': 'blindscan_live', 'uuid': net, 'run': live['run'], 'state': 'running', 'center': c, 'span': s, 'pol': p, 'ms': 210,
             'freq': fr, 'level': lv}
        if live['lock']:
            lf, ls, at = live['lock']
            near = min(cs or [(0, 0, 0)], key=lambda x: abs(x[0] - lf))
            if time.time() - at < 1.5 or abs(near[0] - lf) > 3000:
                m['lock'] = {'tuner': 'Tuner B : DVB-S #1', 'state': 'searching', 'freq': lf, 'sr': ls}
            else:
                m['lock'] = {'tuner': 'Tuner B : DVB-S #1', 'state': 'locked', 'freq': lf, 'sr': ls, 'cnr': int((near[2] + gain + rnd.uniform(-0.1, 0.1)) * 100),
                             'level': -4100, 'found': 'DVB-S2 8PSK 2/3', 'found_sr': ls, 'found_freq': near[0]}
        with lock:
            box.append(m)
            del box[:-4]


# ---- LNB alignment ----

align = {}


def align_status(net, lnb):
    ls = [{'uuid': uid('lnb', 0), 'name': 'Universal LNB', 'tuner': 'Tuner A : DVB-S #0', 'path': 'fixed', 'type': 'Universal', 'lo': [9750000, 10600000], 'corr': [0, 0]},
          {'uuid': uid('lnb', 1), 'name': 'Rotor LNB', 'tuner': 'Tuner C : DVB-S #0', 'path': 'rotor', 'type': 'Universal', 'lo': [9750000, 10600000], 'corr': [-310, 145]}]
    for l in ls:
        l['corr'] = align.get('corr', {}).get(l['uuid'], l['corr'])
    cs = [{'uuid': m['uuid'], 'freq': m['frequency'], 'pol': m['polarisation'], 'sr': m['symbolrate'], 'delsys': m['delsys'],
           'band': int(m['frequency'] >= 11700000), 'received': m['scan_result'] == 1, 'cn': int(m['cn'] * 100)} for m in muxes[net] if m['scan_result'] == 1]
    for b in (0, 1):
        for c in cs:
            if c['band'] == b:
                c['ref'] = c['freq']
                break
    return {'lnbs': ls, 'lnb': lnb or ls[0]['uuid'], 'carriers': cs, 'run': align.get('run', {})}


def align_run(net, lnb, refs):
    run = align['run'] = {'lnb': lnb, 'state': 'running', 'element': 'x', 'refs': [
        {'band': b, 'mux': m, 'freq': f, 'state': 'waiting', 'dev': 0, 'corr_old': 0, 'corr_new': 0} for b, m, f in refs]}
    n = NET[net]
    if lnb == uid('lnb', 1):
        dish.go(n['lon'])
        while dish.turning():
            time.sleep(0.2)
    for r in run['refs']:
        r['state'] = 'running'
        for _ in range(12):
            time.sleep(0.2)
            if run['state'] != 'running':
                return
        r.update(state='found', dev=rnd.randrange(-900, 900), corr_old=0)
        r['corr_new'] = -r['dev']
    c = align.setdefault('corr', {}).setdefault(lnb, [0, 0])
    for r in run['refs']:
        c[r['band']] = r['corr_new']
    run.update(state='done', elements=3)


# ---- the tuners as they are configured: a tree of objects ----

objects = {}  # uuid -> {'class', 'text', 'v': values, 'sub': the uuids below, 'up'}
LISTS = ('networks', 'network_a', 'network_b')
FIXED = ('active', 'lfo', 'hfo')


def add(cls, text, up=None, first=False, **v):
    u = uid('objects', len(objects), text)
    objects[u] = {'class': cls, 'text': text, 'v': v, 'sub': [], 'up': up}
    if up:
        objects[up]['sub'].insert(0 if first else len(objects[up]['sub']), u)
    return u


PARTS = {'lnb_type': ('linuxdvb_lnb_basic', dict(active=True, lfo=9750000, hfo=10600000, lfo_corr=0, hfo_corr=0)),
         'switch_type': ('linuxdvb_switch', dict(active=True, committed=-1, uncommitted=-1, toneburst=-1)),
         'rotor_type': ('linuxdvb_rotor_external', dict(active=True, powerup_time=100, cmd_time=25, position=0, sat_lon=0.0))}


def add_position(satconf, name, slot=None, lon=None, networks=()):
    u = add('linuxdvb_satconf_ele', name, satconf, enabled=slot is not None, displayname=name, priority=0, networks=list(networks), lnb_type='', switch_type='',
            rotor_type='', en50494_type='')
    set_values(u, {'lnb_type': 'Universal'})
    if slot is not None:
        set_values(u, {'switch_type': 'Generic', 'rotor_type': 'EXTERNAL'})
        for c in objects[u]['sub']:
            v = objects[c]['v']
            v.update({k: x for k, x in dict(lfo_corr=-310, hfo_corr=145, uncommitted=14, position=slot, sat_lon=lon).items() if k in v})
    return u


def set_values(u, new):
    n = objects[u]
    for k, x in new.items():
        if k == 'uuid' or k not in n['v'] or k in FIXED:
            continue
        if k in PARTS and x != n['v'][k]:
            cls, v = PARTS[k]
            for c in [c for c in n['sub'] if objects[c]['class'] == cls]:
                n['sub'].remove(c)
                del objects[c]
            if x:
                add(cls, str(x), u, **v)
        n['v'][k] = x
        if k == 'orbital_pos':
            while len(n['sub']) > x:
                del objects[n['sub'].pop()]
            while len(n['sub']) < x:
                add_position(u, 'Position #%d' % (len(n['sub']) + 1))


def tree(u):
    out = []
    for c in ROOT if u == 'root' else objects[u]['sub'] if u in objects else []:
        n = objects[c]
        ps = []
        for k, x in n['v'].items():
            p = {'id': k, 'caption': k.replace('_', ' ').capitalize(), 'type': 'str'}
            if x is not None:
                p['value'] = x
            if k in LISTS:
                p.update(list=True, enum={'type': 'api', 'uri': 'idnode/load'})
            if k in FIXED:
                p.update(rdonly=True, nosave=True)
            ps.append(p)
        out.append({'uuid': c, 'id': c, 'text': n['v'].get('displayname') or n['text'], 'class': n['class'], 'leaf': 0 if n['sub'] else 1, 'params': ps})
    return sorted(out, key=lambda e: e['text'])  # (as tvheadend does: this is not the order of the positions)


ROOT = [add('linuxdvb_adapter', 'Tuner %s' % t) for t in 'ACD']
n_of = lambda name: uid('net', name)
f = add('linuxdvb_frontend_dvbs', 'x', ROOT[0], displayname=TUNERS[0], enabled=True, satconf='en50607')
add('linuxdvb_satconf_en50607', 'Unicable II switch', f, active=True, network_a=[n_of('Aquila 19.2E')], network_b=[n_of('Corvus 13E')])
f = add('linuxdvb_frontend_dvbs', 'x', ROOT[1], displayname=TUNERS[4], enabled=True, satconf='advanced')
dish_conf = add('linuxdvb_satconf_advanced', 'Advanced', f, active=True, orbital_pos=0, external_cmd='turn')
for pos, lon, name, ways in sorted(SATS, key=lambda s: -s[1]):
    slot = [k for k, p in dish.places.items() if abs(p['lon'] - lon) < 0.05][0]
    add_position(dish_conf, 'Dish ' + name, slot, lon, [n_of(name)])
objects[dish_conf]['v']['orbital_pos'] = len(objects[dish_conf]['sub'])
add('linuxdvb_frontend_dvbt', 'x', ROOT[2], displayname='Tuner D : DVB-T #0', enabled=True, networks=[])
add('linuxdvb_frontend_dvbc', 'x', ROOT[2], displayname='Tuner D : DVB-C #0', enabled=False, networks=[])


def network_create(cls, conf):
    n = {'uuid': uid('made', len(nets), time.time()), 'networkname': conf.get('networkname', ''), 'pnetworkname': '', 'enabled': conf.get('enabled', True), 'class': cls,
         'orbital_pos': '', 'lon': None}
    n.update({k: x for k, x in conf.items() if k not in ('networkname', 'scanfile')})
    if cls == 'dvb_network_dvbs':
        x = re.fullmatch(r'(\d+\.\d)([EW])', n['orbital_pos'])
        n['lon'] = float(x[1]) * (-1 if x[2] == 'W' else 1) if x else None
        if not PLAIN:
            n['ways'] = ''
    if cls.startswith('iptv'):
        n.setdefault('max_streams', 0)
    nets.append(n)
    NET[n['uuid']] = n
    muxes[n['uuid']] = [{'uuid': uid('mux', n['uuid'], i), 'name': '%dH' % (11000 + 40 * i), 'network': n['networkname'], 'network_uuid': n['uuid'], 'enabled': 1,
                         'delsys': 'DVB-S', 'frequency': 11000000 + 40000 * i, 'symbolrate': 27500000, 'polarisation': 'H', 'scan_state': 0, 'scan_result': 0,
                         'num_svc': 0, 'num_chn': 0, 'onid': 65536, 'tsid': 65536} for i in range(6 if conf.get('scanfile') else 0)]
    return n['uuid']


def network_delete(u, cls):
    if u not in NET or (cls and NET[u]['class'] != cls):
        return 400
    nets.remove(NET.pop(u))
    del muxes[u]
    for n in objects.values():
        for k in LISTS:
            if u in (n['v'].get(k) or []):
                n['v'][k] = [x for x in n['v'][k] if x != u]
    return {}


def ways_of(u):
    """from the tree, once it was changed here"""
    w = {'rotor' if n['class'] == 'linuxdvb_satconf_ele' and n['v']['rotor_type'] else 'fixed' for n in objects.values() for k in LISTS if u in (n['v'].get(k) or [])}
    return ' '.join(sorted(w))


SCANFILES = {'dvbs': [('sat', 'Aquila-19.2E', 192), ('sat', 'Unknown-47.5W', -475)], 'dvbt': [('at', 'Wien', None), ('at', 'Graz', None), ('de', 'Berlin', None)],
             'dvbc': [('at', 'Kabelnetz', None)]}


# ---- requests ----

def api(path, a):
    g = lambda k, d=None: a.get(k, [d])[0]
    if path == 'hardware/tree':
        return tree(g('uuid', ''))
    if path == 'mpegts/network/builders':
        return {'entries': [{'class': c, 'caption': c, 'props': []} for c in
                            ('iptv_auto_network', 'iptv_network', 'dvb_network_isdb_t', 'dvb_network_dvbs', 'dvb_network_dvbc', 'dvb_network_dvbt')]}
    if path == 'mpegts/network/create':
        time.sleep(0.3)
        return 400 if FAIL == 'create' else {'uuid': network_create(g('class'), json.loads(g('conf')))}
    if path == 'idnode/delete':
        time.sleep(0.3)
        return network_delete(g('uuid'), g('class'))
    if path == 'dvb/scanfile/list':
        sp = g('satpos')
        l = SCANFILES.get(g('type'))
        return {'entries': [{'key': '%s/%s/%s' % (g('type'), r, n), 'val': n if g('type') == 'dvbs' else '%s: %s' % (r, n)} for r, n, p in l
                            if sp is None or abs(p - int(sp)) <= 2]} if l else 400
    if path == 'idnode/save':
        o = json.loads(g('node'))
        if o.get('uuid') in (objects if isinstance(o['uuid'], str) else ()):
            if FAIL == 'copy' and 'sat_lon' in o:
                return 400
            set_values(o['uuid'], o)
            if not PLAIN:
                for n in nets:
                    if 'ways' in n and any(k in o for k in LISTS):
                        n['ways'] = ways_of(n['uuid']) or n['ways']
            return {}
        if isinstance(o['uuid'], str) and o['uuid'] in NET:
            NET[o['uuid']].update({k: x for k, x in o.items() if k != 'uuid'})
            return {}
    if path == 'serverinfo':
        return {'sw_version': '4.3-test', 'capabilities': ['caclient', 'tvadapters', 'timeshift'] + ([] if PLAIN else ['blindscan'])}
    if path == 'status/inputs':
        return {'entries': inputs(), 'totalCount': len(TUNERS)}
    if path == 'status/inputclrstats':
        for t in errors:
            errors[t] = 0
        return {}
    if path == 'status/subscriptions':
        s = subscriptions()
        return {'entries': s, 'totalCount': len(s)}
    if path == 'mpegts/network/grid':
        out = []
        for n in nets:
            ml = muxes[n['uuid']]
            e = {k: x for k, x in n.items() if k != 'lon'}
            e.update(num_mux=len(ml), num_svc=sum(m['num_svc'] for m in ml), num_chn=sum(m['num_chn'] for m in ml),
                     scanq_length=sum(m['scan_state'] != 0 for m in ml))
            out.append(e)
        return {'entries': out, 'total': len(out)}
    if path in ('mpegts/mux/grid', 'mpegts/service/grid'):
        v = json.loads(g('filter', '[]'))[0]['value']
        l = muxes.get(v, []) if 'mux/' in path else services.get(v, [])
        return {'entries': l, 'total': len(l)}
    if path == 'mpegts/mux/scan' and PLAIN:
        return 404
    if path in ('mpegts/network/scan', 'mpegts/mux/scan', 'idnode/save'):
        u = g('uuid')
        if path == 'idnode/save':  # {"uuid": one or a list, "scan_state": 1}
            node = json.loads(g('node'))
            l = node['uuid'] if isinstance(node['uuid'], list) else [node['uuid']]
        elif path == 'mpegts/network/scan':
            l = [m['uuid'] for m in muxes.get(u, []) if m['enabled'] == 1]
        else:
            l = json.loads(u) if u.startswith('[') else [u]
        for x in l:
            m = find_mux(x)
            if m and m['scan_state'] == 0:
                m['scan_state'] = 1
                scanq.append(x)
        return {}
    if PLAIN:
        return 404
    if path == 'mpegts/network/lnb_align_status':
        return align_status(g('uuid'), g('lnb')) if g('uuid') in muxes else 400
    if path == 'mpegts/network/lnb_align':
        refs = [(b, g(k), int(g(k + '_freq'))) for b, k in enumerate(('low', 'high')) if g(k)]
        threading.Thread(target=align_run, args=(g('uuid'), g('lnb') or uid('lnb', 0), refs), daemon=True).start()
        return {'started': 1}
    if path == 'mpegts/network/blindscan':
        if blind_state(g('uuid'))['state'] == 'running':
            return {'started': 0, 'error': 'A blind scan of this network runs already'}
        threading.Thread(target=blind_run, args=(g('uuid'), g('pols', 'HV')), daemon=True).start()
        time.sleep(0.05)
        return {'started': 1}
    if path == 'mpegts/network/blindscan_stop':
        if g('run'):
            live['net'] = None
        else:
            if blind_state(g('uuid'))['state'] == 'running':
                blind_state(g('uuid'))['state'] = 'cancelled'
            if align.get('run', {}).get('state') == 'running':
                align['run']['state'] = 'cancelled'
        return {}
    if path == 'mpegts/network/blindscan_result':
        b = dict(blind_state(g('uuid')))
        if int(g('points', '0')) < 100 and b['state'] == 'running':
            b['pols'] = {}  # (as tvheadend: how far it is, without the spectra)
        elif int(g('points', '0')) < 100:
            b['pols'] = {k: dict(x, freq=[], level=[], floor=[], floor_freq=[]) for k, x in b['pols'].items()}
        return b
    if path == 'mpegts/network/blindscan_tune':
        m = find_mux(g('mux')) if g('mux') else None
        if not m:
            f, net = int(g('freq')), g('uuid')
            m = {'uuid': uid('mux', net, f), 'name': '%g%s' % (round(f / 1000), g('pol')), 'network_uuid': net, 'delsys': 'DVB-S2', 'frequency': f,
                 'symbolrate': int(g('sr')), 'polarisation': g('pol'), 'modulation': 'PSK/8', 'fec': 'AUTO', 'enabled': 1, 'scan_state': 0, 'scan_result': 0,
                 'num_svc': 0, 'num_chn': 0, 'onid': 65536, 'tsid': 65536, 'cn': 9.0}
            muxes[net].append(m)
            services[m['uuid']] = []
        m['scan_state'] = 1
        scanq.append(m['uuid'])
        return {'started': 1, 'mux': m['uuid']}
    if path == 'mpegts/network/blindscan_live':
        new = live['net'] != g('uuid')
        if new:
            live.update(run=live['run'] + 1, net=g('uuid'), lock=None, held=time.time() + HOLD)
        live.update(freq=int(g('freq')), span=int(g('span')), pol=g('pol'), until=time.time() + 15, path=g('path'))
        if g('lock') and time.time() < live['held']:
            return {'started': 1, 'run': live['run'], 'path': g('path') or 'rotor', 'span_max': SPAN_MAX, 'lock_error': 'no second tuner on the RF input is free'}
        if g('lock'):
            live['lock'] = (int(g('lock_freq')), int(g('lock_sr')), time.time()) if int(g('lock_freq', '0')) else None
        return {'started': 1, 'run': live['run'], 'path': g('path') or 'rotor', 'span_max': SPAN_MAX}
    return 404


class H(BaseHTTPRequestHandler):
    def log_message(self, f, *a):
        if os.environ.get('FAKE_LOG'):
            sys.stderr.write('%.2f %s\n' % (time.time() - T0, f % a))
            sys.stderr.flush()

    def reply(self, code, obj=None, extra=()):
        b = json.dumps(obj if obj is not None else {}).encode()
        self.send_response(code)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(b)))
        for k, v in extra:
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(b)

    def allowed(self):
        if not LOGIN:
            return True
        h = self.headers.get('Authorization', '')
        d = dict(re.findall(r'(\w+)="?([^",]*)"?', h))
        user, pw = LOGIN.split(':')
        md = lambda s: hashlib.md5(s.encode()).hexdigest()
        a1, a2 = md('%s:tvheadend:%s' % (user, pw)), md(self.command + ':' + self.path)
        want = md(':'.join((a1, d.get('nonce', ''), d.get('nc', ''), d.get('cnonce', ''), d.get('qop', ''), a2))) if d.get('qop') else md(':'.join((a1, d.get('nonce', ''), a2)))
        return d.get('response') == want

    def do_POST(self):
        form = parse_qs(self.rfile.read(int(self.headers.get('Content-Length', 0))).decode(), keep_blank_values=True)
        if os.environ.get('FAKE_LOG'):
            sys.stderr.write('%.2f POST %s %s\n' % (time.time() - T0, self.path, {k: v[0] for k, v in form.items()}))
            sys.stderr.flush()
        if self.path in ('/api/goto', '/api/stop', '/api/satellite', '/api/satellite/delete'):
            with lock:
                return self.reply(*dish.order(self.path, {k: v[0] for k, v in form.items()}))
        self.do_GET(form)

    def do_GET(self, form=None):
        u = urlparse(self.path)
        a = dict(parse_qs(u.query), **(form or {}))
        if u.path == '/api/satellites':
            return self.reply(200, {'satellites': [dict(p, slot=i) for i, p in sorted(dish.places.items())]})
        if u.path == '/api/status':
            return self.reply(200, dish.status())
        if u.path == '/fake/dish':  # turn it: ?lon=28.2
            dish.go(float(a['lon'][0]))
            return self.reply(200)
        if not self.allowed():
            return self.reply(401, None, [('WWW-Authenticate', 'Digest realm="tvheadend", qop="auth", nonce="%s", opaque="x"' % uid(int(time.time() / 60)))])
        if u.path == '/comet/poll':
            with lock:
                m = box[:]
                del box[:]
            return self.reply(200, {'boxid': 'fake', 'messages': m})
        if u.path.startswith('/stream/mux/'):
            m = find_mux(u.path.split('/')[-1])
            who = 'finder%d' % id(self)
            with lock:
                t = m and take(m, who)
            if not t:
                return self.reply(503 if m else 400)
            try:
                while m['scan_result'] != 1 or dish.turning():  # (no header before the first data, as tvheadend)
                    if select.select([self.connection], [], [], 0.2)[0] and not self.connection.recv(1, socket.MSG_PEEK):
                        return None
                self.send_response(200)
                self.send_header('Content-Type', 'video/mp2t')
                self.end_headers()
                while True:
                    self.wfile.write(b'\x47\x40\x00\x10' + b'\xff' * 184)
                    time.sleep(0.1)
            except OSError:
                pass
            finally:
                with lock:
                    let_go(who)
            return None
        if u.path.startswith('/api/'):
            if REFUSE:
                return self.reply(403)
            with lock:
                r = api(u.path[5:], a)
            return self.reply(r) if isinstance(r, int) else self.reply(200, r)
        return self.reply(404)


if __name__ == '__main__':
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 19981
    for f in (scanner, live_loop):
        threading.Thread(target=f, daemon=True).start()
    print('faketvh on 127.0.0.1:%d' % port, flush=True)
    ThreadingHTTPServer(('127.0.0.1', port), H).serve_forever()
