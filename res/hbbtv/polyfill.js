// SPDX-License-Identifier: GPL-3.0-or-later
// HbbTV/OIPF polyfill for the HbbTV apps in TVF's own renderer: TVF injects
// it as a user script before the page's scripts (src/app/hbbweb.c),
// dash.js for the A/V objects is served by TVF's relay
// (__HBBTV_FWD.dash, 127.0.0.1). Emulates the plugin objects that a
// normal browser lacks:
//   application/oipfApplicationManager  getOwnerApplication() -> Application
//                                        (keyset, show/hide, create/destroy)
//   video/broadcast                      states, events and the current channel -
//                                        TVF shows the picture itself beneath
//                                        the page
//   application/oipfConfiguration        configuration / localSystem
//   A/V control (video/mp4, DASH, HLS)   play/stop/seek/playState via a
//                                        <video> next to the object
// Keys arrive via postMessage from the app ({type:'key', keyCode}), the
// position of the TV picture and "exit app" go back via postMessage.
// Channel info: window.name (JSON, set by the app).
(function () {
  'use strict';
  // forward proxy (hbbtv-fwd-proxy.js): the page has its real address,
  // nothing is rewritten - the redirections below are skipped
  var FWD = !!window.__HBBTV_FWD;
  var parentWin = window.parent;
  function post(msg) {
    try { parentWin.postMessage(msg, '*'); } catch (e) { /* ignore */ }
  }
  // Chromium shows "Couldn't load plugin" for unknown plugin objects:
  // the OIPF objects invisible (their position stays measurable); A/V objects
  // are shown by a <video> next to them (see below)
  try {
    var st = document.createElement('style');
    // TVF's renderer with the compositor hole (compositorHole below): the
    // broadcast object stays visible - an invisible element punches no hole,
    // and WebKit draws nothing for it - so the app's own visibility applies
    var bc = FWD && window.__HBBTV_FWD.hole ? ':not([type="video/broadcast" i])' : '';
    // HbbTV devices show no scrollbars
    st.textContent = 'object[type^="video/"]' + bc + ',object[type^="audio/"],object[type^="application/"]' +
                     '{visibility:hidden !important}::-webkit-scrollbar{display:none}';
    (document.head || document.documentElement).appendChild(st);
  } catch (e) { /* ignore */ }

  // device detection of the apps (e.g. SAT.1/ProSieben): HbbTV in the User-Agent
  var ua = navigator.userAgent;
  if (!/HbbTV\//.test(ua)) {
    ua += ' HbbTV/1.5.1 (+DRM; LGE; webOS; WEBOS6.0; 1; ;)';
    try { Object.defineProperty(navigator, 'userAgent', { get: function () { return ua; } }); } catch (e) { /* ignore */ }
  }

  // channel: inserted by the gateway (name, number, DVB ID onid/tsid/sid -
  // broadcaster apps choose their content by it, e.g. the ARD start bar),
  // otherwise from window.name (set by the app, some pages clear it)
  var channel = {};
  if (FWD && window.__HBBTV_FWD.channel) channel = window.__HBBTV_FWD.channel;
  else {
    try { channel = JSON.parse(window.name || '{}'); } catch (e) { channel = {}; }
  }

  // ---- keys ----
  var K = {
    VK_RED: 403, VK_GREEN: 404, VK_YELLOW: 405, VK_BLUE: 406,
    VK_UP: 38, VK_DOWN: 40, VK_LEFT: 37, VK_RIGHT: 39, VK_ENTER: 13, VK_BACK: 461,
    VK_PLAY: 415, VK_PAUSE: 19, VK_PLAY_PAUSE: 463, VK_STOP: 413, VK_FAST_FWD: 417, VK_REWIND: 412,
    VK_PAGE_UP: 33, VK_PAGE_DOWN: 34, VK_INFO: 457
  };
  for (var d = 0; d <= 9; d++) K['VK_' + d] = 48 + d;
  window.KeyEvent = window.KeyEvent || {};
  for (var k in K) if (!(k in window.KeyEvent)) window.KeyEvent[k] = K[k];
  for (var k2 in K) if (!(k2 in window)) window[k2] = K[k2];

  function getter(obj, name, get) {
    Object.defineProperty(obj, name, { get: get, set: function () { /* read only */ }, enumerable: true, configurable: true });
  }
  // The application that the terminal starts by itself gets digits and player keys only
  // after the viewer has pressed a key for it (TS 102 796 10.2.2.1). What it requests
  // before is dropped, it has to ask again.
  var activated = !FWD || window.__HBBTV_FWD.activated !== false;
  if (!activated) {
    window.addEventListener('keydown', function first() {
      activated = true;
      window.removeEventListener('keydown', first, true);
    }, true);
  }
  // No keys until the page asks for them (OIPF DAE 7.2.5): there are pages that call
  // setValue() only when value is still 0
  var keyValue = 0, keysSet = false;
  var keyset = {
    RED: 0x1, GREEN: 0x2, YELLOW: 0x4, BLUE: 0x8, NAVIGATION: 0x10, VCR: 0x20,
    SCROLL: 0x40, INFO: 0x80, NUMERIC: 0x100, ALPHA: 0x200, OTHER: 0x400,
    setValue: function (v) {
      keyValue = v & keyset.maximumValue;
      keysSet = true;
      post({ type: 'hbbtv-keyset', value: keyValue });
      return keyValue;
    },
    getKeyIcon: function () { return null; }
  };
  getter(keyset, 'value', function () { return keyValue; });
  // the keys that TVF passes on: colours, navigation, player, info, digits
  getter(keyset, 'maximumValue', function () { return activated ? 0x1BF : 0x9F; });
  // pointer control (OIPF DAE 7.2.5.2): the page sets supportsPointer = true
  // when it handles mouse events - only then does TVF pass the Magic Remote's
  // pointer and wheel on as a mouse (otherwise click = OK, wheel = up/down)
  var pointer = false;
  try {
    Object.defineProperty(keyset, 'supportsPointer', {
      enumerable: true,
      get: function () { return pointer; },
      set: function (v) {
        v = !!v;
        if (v === pointer) return;
        pointer = v;
        post({ type: 'hbbtv-pointer', on: v });
      }
    });
  } catch (e) { keyset.supportsPointer = false; }

  // key/code like a real key press (pages that check event.key)
  var KEY_NAMES = { 13: 'Enter', 37: 'ArrowLeft', 38: 'ArrowUp', 39: 'ArrowRight', 40: 'ArrowDown',
    461: 'GoBack', 403: 'ColorF0Red', 404: 'ColorF1Green', 405: 'ColorF2Yellow', 406: 'ColorF3Blue',
    415: 'MediaPlay', 19: 'MediaPause', 413: 'MediaStop', 417: 'MediaFastForward', 412: 'MediaRewind',
    463: 'MediaPlayPause', 457: 'Info' };
  function keyEvent(type, code) {
    var name = KEY_NAMES[code] || (code >= 48 && code <= 57 ? String(code - 48) : '');
    var ev;
    try {
      ev = new KeyboardEvent(type, { bubbles: true, cancelable: true, key: name,
        code: code >= 48 && code <= 57 ? 'Digit' + name : name });
    } catch (e) {
      ev = document.createEvent('KeyboardEvent');
      ev.initEvent(type, true, true);
    }
    return ev;
  }

  function sendKey(code) {
    var ev = keyEvent('keydown', code);
    try { Object.defineProperty(ev, 'keyCode', { get: function () { return code; } }); } catch (e) { /* ignore */ }
    try { Object.defineProperty(ev, 'which', { get: function () { return code; } }); } catch (e) { /* ignore */ }
    ev.__hbbtvSynthetic = true;
    var target = document.activeElement || document.body || document;
    target.dispatchEvent(ev);
    // a synthetic Enter triggers no default action: click the focused
    // button/link if the page has not handled it itself
    if (code === 13 && !ev.defaultPrevented && target && target.click &&
        /^(BUTTON|A|INPUT|SELECT|LABEL)$/.test(target.tagName))
      target.click();
    try {
      var up = keyEvent('keyup', code);
      Object.defineProperty(up, 'keyCode', { get: function () { return code; } });
      Object.defineProperty(up, 'which', { get: function () { return code; } });
      up.__hbbtvSynthetic = true;
      target.dispatchEvent(up);
    } catch (e) { /* ignore */ }
  }

  // Real key presses with the focus in this page (it navigates with
  // DOM focus, e.g. Tele 5 consent): they stay here, with the browser's default
  // actions - except for the TV's keys (CH+/-, Stop, Back without a
  // keyset, everything outside the keyset): those go to the webOS app
  function keyMask(k) {
    return k === 403 ? 0x1 : k === 404 ? 0x2 : k === 405 ? 0x4 : k === 406 ? 0x8
      : (k >= 37 && k <= 40) || k === 13 || k === 461 ? 0x10
      : k === 415 || k === 19 || k === 413 || k === 417 || k === 412 || k === 463 ? 0x20
      : k === 457 ? 0x80
      : k >= 48 && k <= 57 ? 0x100 : 0x400;
  }
  function hostKey(k) {
    if (k === 33 || k === 34 || k === 427 || k === 428 || k === 413) return true;
    if (!keysSet) return k === 461;
    return (keyValue & keyMask(k)) === 0;
  }
  if (window.top !== window) {
    // emergency exit: Back three times within 2 s ends the HbbTV app, even if the
    // page handles Back itself and hangs (Tele 5 player after an error);
    // the first two go to the page as usual
    var backTimes = [];
    window.addEventListener('keydown', function (e) {
      if (e.keyCode !== 461 || e.__hbbtvSynthetic) return;
      var now = Date.now();
      backTimes = backTimes.filter(function (t) { return now - t < 2000; });
      backTimes.push(now);
      if (backTimes.length < 3) return;
      backTimes = [];
      e.preventDefault();
      e.stopImmediatePropagation();
      try { window.top.postMessage({ type: 'hbbtv-escape' }, '*'); } catch (x) { /* ignore */ }
    }, true);
    window.addEventListener('keydown', function (e) {
      if (e.__hbbtvSynthetic || !hostKey(e.keyCode)) return;
      e.preventDefault();
      e.stopImmediatePropagation();
      try { window.top.postMessage({ type: 'hbbtv-hostkey', keyCode: e.keyCode }, '*'); } catch (x) { /* ignore */ }
    }, true);
  }

  window.addEventListener('message', function (e) {
    var m = e.data;
    if (m && m.type === 'key') sendKey(m.keyCode);
  });

  // absolute URL of another server -> /hbbtv/<scheme>/<host>/...
  function viaProxy(u) {
    try {
      var x = new URL(u, document.baseURI);
      // proxy URLs "normalized" to https by apps: "https://" +
      // "/hbbtv/https/host/..." and https to the proxy itself
      if (x.hostname === 'hbbtv' && /^\/https?\//.test(x.pathname))
        return '/hbbtv' + x.pathname + x.search + x.hash;
      if (x.host === window.location.host && x.protocol !== window.location.protocol)
        return x.pathname + x.search + x.hash;
      if (/^https?:$/.test(x.protocol) && x.origin !== window.location.origin)
        return '/hbbtv/' + x.protocol.replace(':', '') + '/' + x.host + x.pathname + x.search + x.hash;
      return x.href;
    } catch (e) {
      return u;
    }
  }

  // Real server of this page (from /hbbtv/<scheme>/<host>/...; without
  // prefix: the remembered one). In the HbbTV main frame the prefix is removed from
  // the address before the app scripts run: single-page apps route via
  // location.pathname (new ZDF app: React Router). The proxy then maps
  // root-relative requests to the server via the hbbtvup cookie.
  var upstream = null;
  (function () {
    if (FWD) return;
    var m = /^\/hbbtv\/(https?)\/([^\/]+)(\/.*)?$/.exec(window.location.pathname);
    // main frame: directly beneath the webOS app (or alone in the browser);
    // window.name is no good, apps reset it (ZDF Start)
    var appFrame = window.parent === window.top;
    try {
      if (m) sessionStorage.setItem('hbbtvUpstream', m[1] + '|' + m[2]);
      else m = [null].concat((sessionStorage.getItem('hbbtvUpstream') || '').split('|'));
    } catch (e) { /* no storage */ }
    if (m && m[1] && m[2]) upstream = { protocol: m[1] + ':', host: m[2] };
    if (upstream && appFrame) {
      document.cookie = 'hbbtvup=' + encodeURIComponent(m[1] + '|' + m[2]) + '; path=/';
      if (m[0] !== null) {   // prefix was in the path
        try {
          history.replaceState(history.state, '', (m[3] || '/') + window.location.search + window.location.hash);
        } catch (e) { /* address stays */ }
      }
    }
  })();

  // target of the location accesses rewritten by the proxy
  var L = window.location;
  window.__hbbtvLoc = {
    get href() { return L.href; },
    set href(u) { L.href = viaProxy(String(u)); },
    replace: function (u) { L.replace(viaProxy(String(u))); },
    assign: function (u) { L.assign(viaProxy(String(u))); },
    reload: function () { L.reload(); },
    get protocol() { return upstream ? upstream.protocol : L.protocol; },
    get host() { return upstream ? upstream.host : L.host; },
    get hostname() { return upstream ? upstream.host.replace(/:\d+$/, '') : L.hostname; },
    get port() { var p = upstream ? /:(\d+)$/.exec(upstream.host) : null; return upstream ? (p ? p[1] : '') : L.port; },
    get origin() { return L.origin; },
    get pathname() { return L.pathname; },
    get search() { return L.search; },
    get hash() { return L.hash; },
    set hash(h) { L.hash = h; },
    toString: function () { return L.href; }
  };

  // postMessage to this window (the function belongs to the receiver): it
  // comes via the proxy, its origin is the proxy's. A target other
  // than "*" - the real server (location.protocol + "//" + location.host),
  // an address rewritten by the proxy ("/hbbtv/https/app.usercentrics.eu/
  // ...") - was discarded by the browser: ORF player, Usercentrics consent
  (function () {
    if (FWD) return;
    var pm = window.postMessage;
    window.postMessage = function (msg, target) {
      var args = Array.prototype.slice.call(arguments);
      if (typeof target === 'string' && target !== '*' && target !== window.location.origin) {
        var o = null;
        try { o = new URL(target, document.baseURI).origin; } catch (e) { o = null; }
        if (o !== window.location.origin) args[1] = window.location.origin;
      }
      return pm.apply(window, args);
    };
  })();

  // XHR/fetch/sendBeacon to other servers (URLs assembled at runtime, e.g. from
  // location.origin): via the proxy, otherwise CORS/mixed content
  (function () {
    if (FWD) return;
    var open = XMLHttpRequest.prototype.open;
    XMLHttpRequest.prototype.open = function (method, url) {
      var args = Array.prototype.slice.call(arguments);
      args[1] = viaProxy(String(url));
      return open.apply(this, args);
    };
    if (navigator.sendBeacon) {
      var beacon = navigator.sendBeacon;
      navigator.sendBeacon = function (url, data) { return beacon.call(navigator, viaProxy(String(url)), data); };
    }
    if (window.fetch) {
      var f = window.fetch;
      window.fetch = function (input, init) {
        if (typeof input === 'string') input = viaProxy(input);
        else if (input && input.url && window.Request && input instanceof window.Request) {
          var u = viaProxy(input.url);
          if (u !== input.url) input = new window.Request(u, input);
        }
        return f.call(window, input, init);
      };
    }
  })();

  // ---- Application Manager ----
  var app = {
    keyset: keyset,
    visible: false,
    // free memory: not known
    privateData: { keyset: keyset, getFreeMem: function () { return -1; } },
    show: function () { this.visible = true; post({ type: 'hbbtv-show' }); return true; },
    hide: function () { this.visible = false; post({ type: 'hbbtv-hide' }); return true; },
    createApplication: function (url) {
      // dvb://current.ait/<org>.<app>: an app from the broadcaster's AIT - the
      // webOS app resolves and loads it. If it is not in the AIT, the
      // launch fails (null) as on a TV: the ARD start bar then loads the
      // section itself via http (Film/Serien Highlights: 13.14 is missing)
      var m = /^dvb:\/\/current\.ait\/([0-9a-f]+)\.([0-9a-f]+)/i.exec(String(url));
      if (m && FWD && window.__HBBTV_FWD.channel && window.__HBBTV_FWD.channel.ait) {
        var org = parseInt(m[1], 16), id = parseInt(m[2], 16);
        var known = window.__HBBTV_FWD.channel.ait.some(function (a) { return a.org === org && a.app === id; });
        if (!known) return null;
      }
      // another HbbTV app (e.g. a catch-up service): in the same iframe, via the
      // proxy (otherwise this polyfill is missing there)
      post({ type: 'hbbtv-launch', url: String(url) });
      if (m || /^dvb:/i.test(String(url))) return app;
      window.location.href = FWD ? String(url) : viaProxy(String(url));
      return app;
    },
    destroyApplication: function () { post({ type: 'hbbtv-exit' }); },
    activate: function () {}, deactivate: function () {},
    addEventListener: function () {}, removeEventListener: function () {}
  };
  app['private'] = app.privateData;

  // ---- video/broadcast (OIPF DAE 7.13, TS 102 796 A.2.4) ----
  // methods and constants of the classes: not enumerable, "for in" finds the data only
  function define(obj, values) {
    for (var n in values) Object.defineProperty(obj, n, { value: values[n], writable: true, configurable: true });
    return obj;
  }
  // Collection of OIPF DAE annex K: an array with item()
  function collection(list, methods) {
    define(list, { item: function (i) { return list[i]; } });
    return define(list, methods);
  }

  // What does not apply or is not known is undefined
  function Channel(values) { for (var n in values) this[n] = values[n]; }
  define(Channel.prototype, {
    TYPE_TV: 0, TYPE_RADIO: 1, TYPE_OTHER: 2, TYPE_ALL: 128, TYPE_HBBTV_DATA: 256,
    ID_ANALOG: 0, ID_DVB_C: 10, ID_DVB_S: 11, ID_DVB_T: 12, ID_DVB_SI_DIRECT: 13, ID_DVB_C2: 14, ID_DVB_S2: 15,
    ID_DVB_T2: 16, ID_ISDB_C: 20, ID_ISDB_S: 21, ID_ISDB_T: 22, ID_ATSC_T: 30, ID_IPTV_SDS: 40, ID_IPTV_URI: 41
  });
  function dvbId(type) { return type >= 10 && type <= 16; }

  // terminalChannel is the number in TVF, majorChannel would be that of the broadcaster
  var ch = new Channel({
    channelType: channel.radio ? 1 : 0, idType: 15, name: channel.name || '', ccid: 'ccid:' + (channel.sid || 0),
    onid: channel.onid, tsid: channel.tsid, sid: channel.sid, nid: channel.onid, dsd: undefined,
    majorChannel: undefined, terminalChannel: channel.number
  });

  // A broadcast-independent application has no access to the channel (TS 102 796 6.2.2.6):
  // started with a web address, or after setChannel(null). TVF remembers it for the
  // following pages.
  var independent = FWD && !!window.__HBBTV_FWD.independent;
  getter(app.privateData, 'currentChannel', function () { return independent ? null : ch; });
  function broadcastRelated() {
    if (independent) throw new DOMException('The application is broadcast-independent', 'SecurityError');
  }

  function isTriplet(c, onid, tsid, sid) {
    // without a transport stream id (null), original network and service id decide
    return c.sid !== undefined && c.onid === +onid && c.sid === +sid && (tsid == null || c.tsid === +tsid);
  }

  // The channel list of the terminal: only the current channel is known here
  function channelList() {
    var list = [ch];
    function find(match) {
      for (var i = 0; i < list.length; i++) if (match(list[i])) return list[i];
      return null;
    }
    return collection(list, {
      getChannel: function (id) { return find(function (c) { return c.ccid === String(id); }); },
      getChannelByTriplet: function (onid, tsid, sid) {
        return find(function (c) { return isTriplet(c, onid, tsid, sid); });
      },
      // source ids are ATSC only
      getChannelBySourceID: function () { return null; }
    });
  }

  // createChannelObject(ID_DVB_SI_DIRECT, dsd, sid) or (idType, onid, tsid, sid)
  function createChannel(type, a, b, sid) {
    type = Number(type);
    if (type === 13) return b >= 1 && b <= 65535 ? new Channel({ idType: type, dsd: String(a), sid: +b }) : null;
    if (!dvbId(type) || a == null || sid == null || isNaN(a) || isNaN(sid)) return null;
    if (isTriplet(ch, a, b, sid)) return new Channel(ch);
    return new Channel({ idType: type, onid: +a, tsid: b == null ? undefined : +b, sid: +sid });
  }

  // States of the objects (7.13.1.1)
  var UNREALIZED = 0, CONNECTING = 1, PRESENTING = 2, STOPPED = 3;
  var bcEls = [];
  function isBc(el) { return !!el && el.tagName === 'OBJECT' && /^\s*video\/broadcast/i.test(nativeGetAttr.call(el, 'type') || ''); }
  function bcOf(el) {
    if (!el.__bc) {
      define(el, { __bc: { state: UNREALIZED, full: false } });
      bcEls.push(el);
    }
    return el.__bc;
  }
  function bcActive(el) { return el.isConnected && (bcOf(el).state === CONNECTING || bcOf(el).state === PRESENTING); }

  function bcState(el, state, error) {
    bcOf(el).state = state;
    fire(el, 'PlayStateChange', { state: state, error: error });
  }
  function bcError(el, c, error) { fire(el, 'ChannelChangeError', { channel: c, errorState: error }); }

  // only one object at a time can have the picture; one that the page has removed has lost it
  function bcTaken(el) {
    for (var i = 0; i < bcEls.length; i++) {
      if (bcEls[i] === el) continue;
      if (bcActive(bcEls[i])) return true;
      bcOf(bcEls[i]).state = UNREALIZED;
    }
    return false;
  }

  // TVF shows the picture (again): connecting objects are presenting
  window.__tvfBC = function () {
    bcEls.forEach(function (el) {
      if (bcOf(el).state !== CONNECTING) return;
      fire(el, 'ChannelChangeSucceeded', { channel: ch });
      bcState(el, PRESENTING);
    });
  };
  function bcConnect(el, why) {
    bcState(el, CONNECTING);
    post({ type: 'hbbtv-broadcast', on: true, why: why });
    if (!FWD || parentWin !== window) later(window.__tvfBC);   // nobody reports the picture there
  }

  function bcBind(el) {
    var state = bcOf(el).state;
    if (state === CONNECTING || state === PRESENTING) return ch;
    if (bcTaken(el)) {
      bcError(el, ch, 2);
      return null;
    }
    if (state === STOPPED) bcConnect(el, 'bindToCurrentChannel');
    else {
      bcState(el, PRESENTING);
      post({ type: 'hbbtv-broadcast', on: true, why: 'bindToCurrentChannel' });
    }
    watch(el);
    return ch;
  }

  function bcSetChannel(el, c) {
    if (c === null || c === undefined) {
      independent = true;
      post({ type: 'hbbtv-broadcast', on: false, independent: true, why: 'setChannel(null)' });
      fire(el, 'ChannelChangeSucceeded', { channel: null });
      bcEls.forEach(function (o) { if (bcOf(o).state !== UNREALIZED) bcState(o, UNREALIZED); });
      fullPicture();
      return;
    }
    // The ccid identifies the channel, else the DVB triplet. TVF cannot look up another
    // channel by its triplet: unknown channel.
    if (c.ccid !== undefined ? c.ccid !== ch.ccid : !isTriplet(ch, c.onid, c.tsid, c.sid)) {
      bcError(el, c, c.idType === undefined || dvbId(c.idType) ? 5 : 0);
      return;
    }
    if (bcTaken(el)) {
      bcError(el, c, 2);
      return;
    }
    independent = false;
    bcConnect(el, 'setChannel');
    watch(el);
  }

  function bcStep(el, dir) {
    broadcastRelated();
    if (bcOf(el).state === UNREALIZED) bcError(el, null, 10);
    else post({ type: 'hbbtv-step', dir: dir });
  }

  // the picture is TVF's again, in the whole window
  function bcRelease(el) {
    if (independent || bcOf(el).state === UNREALIZED) return;
    post({ type: 'hbbtv-broadcast', on: true, why: 'release' });
    bcState(el, UNREALIZED);
    fullPicture();
  }

  // The TV picture lies beneath the whole iframe; an HbbTV device punches a
  // hole into the graphics at the position of the video/broadcast object. Here:
  //  - ancestors with the same area (black letterbox, SAT.1): background
  //    transparent
  //  - larger ancestors with a background (gradient across the whole page): the
  //    background moves to a fixed copy behind them (z-index -1) with
  //    a hole (mask) at the object's position; children and layout stay
  var holes = [];
  var BG_PROPS = ['backgroundColor', 'backgroundImage', 'backgroundSize', 'backgroundPosition', 'backgroundRepeat'];
  function punchHole(el, r) {
    for (var p = el.parentElement; p; p = p.parentElement) {
      var cs = getComputedStyle(p), h = p.__hbbtvHole;
      var hasBg = cs.backgroundColor !== 'rgba(0, 0, 0, 0)' || cs.backgroundImage !== 'none';
      if (!hasBg && !h) continue;
      var q = p.getBoundingClientRect();
      if (!h && q.width <= r.width + 4 && q.height <= r.height + 4) {
        p.style.background = 'transparent';
        continue;
      }
      if (!h) {
        h = p.__hbbtvHole = document.createElement('div');
        holes.push(h);
        var st = 'position:fixed;z-index:-1;pointer-events:none;';
        h.style.cssText = st;
        for (var i = 0; i < BG_PROPS.length; i++) h.style[BG_PROPS[i]] = cs[BG_PROPS[i]];
        p.style.background = 'transparent';
      }
      if (!h.isConnected) (document.body || document.documentElement).appendChild(h);
      var s = h.style;
      s.left = q.left + 'px';
      s.top = q.top + 'px';
      s.width = q.width + 'px';
      s.height = q.height + 'px';
      var m = 'linear-gradient(#000,#000),linear-gradient(#000,#000)';
      s.webkitMaskImage = s.maskImage = m;
      s.webkitMaskRepeat = s.maskRepeat = 'no-repeat';
      s.webkitMaskSize = s.maskSize = '100% 100%,' + r.width + 'px ' + r.height + 'px';
      s.webkitMaskPosition = s.maskPosition = '0 0,' + (r.left - q.left) + 'px ' + (r.top - q.top) + 'px';
      s.webkitMaskComposite = 'xor';
      s.maskComposite = 'exclude';
    }
  }

  // TVF's own renderer (__HBBTV_FWD.hole, WebKit patch tvf-video-hole) punches
  // the hole in the compositor, as media.js does for <video>: everything
  // composited below the object is cut away, whatever draws there - also the
  // backgrounds of elements that are not its ancestors, which punchHole()
  // cannot reach (Anixe's film list: picture hidden, sound on). punchHole()
  // stays for bundles without it and does no harm with it.
  var NATIVE_HOLE = FWD && !!window.__HBBTV_FWD.hole, holedBc = null;
  function closeCompositorHole() {
    if (!holedBc) return;
    Element.prototype.removeAttribute.call(holedBc, 'tvf-hole');
    holedBc.style.removeProperty('will-change');
    holedBc = null;
  }
  function compositorHole(el) {
    if (!NATIVE_HOLE) return;
    if (holedBc !== el) closeCompositorHole();
    holedBc = el;
    // own compositing layer, even if the page has overwritten will-change
    if (el.style.getPropertyValue('will-change') !== 'transform' || el.style.getPropertyPriority('will-change') !== 'important')
      el.style.setProperty('will-change', 'transform', 'important');
    if (!Element.prototype.hasAttribute.call(el, 'tvf-hole')) Element.prototype.setAttribute.call(el, 'tvf-hole', '');
  }

  function postRect(r) {
    post({ type: 'hbbtv-video', x: r.left, y: r.top, w: r.width, h: r.height,
           vw: window.innerWidth, vh: window.innerHeight });
  }

  function videoRect(el) {
    try {
      // full screen: the whole window, whatever the size of the object is
      var r = bcOf(el).full ? { left: 0, top: 0, width: window.innerWidth, height: window.innerHeight }
                          : el.getBoundingClientRect();
      compositorHole(el);
      punchHole(el, r);
      postRect(r);
    } catch (e) { /* ignore */ }
  }

  // Without an object that has the picture, it fills the window beneath the page
  // (OIPF DAE annex H.2)
  function fullPicture() {
    closeCompositorHole();
    holes.forEach(function (h) { h.style.webkitMaskImage = h.style.maskImage = 'none'; });
    postRect({ left: 0, top: 0, width: window.innerWidth, height: window.innerHeight });
  }

  // ---- A/V control objects (OIPF DAE 7.14) ----
  // Catch-up services and ad spots play via <object type="video/mp4|
  // application/dash+xml|...">: ZDF-Mediathek, RTL player (HbbTV 1.5),
  // SAT.1 spot overlay. Emulated with a <video> as a sibling of the
  // object (same position, same stacking context). The object itself stays
  // invisible and loads nothing: data is intercepted (property, attribute,
  // parser/innerHTML via MutationObserver). DASH via dash.js (relay).
  var AV_TYPE = /^(video\/(mp4|mpeg|mpeg4|mp2t|x-mpegurl)|audio\/(mp4|mpeg|mp3|x-mpegurl)|application\/(dash\+xml|vnd\.apple\.mpegurl|x-mpegurl))\s*(;.*)?$/i;
  var nativeGetAttr = Element.prototype.getAttribute;
  var nativeSetAttr = Element.prototype.setAttribute;
  var nativeRemoveAttr = Element.prototype.removeAttribute;
  var avEls = [];

  function isAv(el) {
    return !!el && el.tagName === 'OBJECT' && AV_TYPE.test(nativeGetAttr.call(el, 'type') || '');
  }

  function avOf(el) { return el.__av && isAv(el) ? el.__av : null; }

  function av(el) {
    if (!el.__av) {
      // start: position (ms) that seek() has set while nothing was playing; queued: see avQueue()
      el.__av = { url: '', state: 0, speed: 0, error: undefined, video: null, dash: null,
                  loaded: false, loadId: 0, full: false, timer: null, start: null, queued: null };
      avEls.push(el);
    }
    return el.__av;
  }

  function later(fn) { setTimeout(function () { try { fn(); } catch (e) { /* app error */ } }, 0); }

  // Event of an object: the handler onName() gets the values, the DOM event has them as properties
  function fire(el, name, fields) {
    later(function () {
      var h = el['on' + name];
      if (typeof h === 'function') h.apply(el, Object.keys(fields || {}).map(function (k) { return fields[k]; }));
    });
    later(function () {
      var ev = document.createEvent('Event');
      ev.initEvent(name, false, false);
      for (var k in fields) ev[k] = fields[k];
      el.dispatchEvent(ev);
    });
  }

  function setState(el, s, err) {
    var a = el.__av;
    if (err !== undefined) a.error = err;
    if (a.state === s) return;
    a.state = s;
    fire(el, 'PlayStateChange', { state: s, error: s === 6 ? a.error : undefined });
    mediaCheck();
  }

  function absolute(v) {
    var url = v === null || v === undefined ? '' : String(v);
    if (url) { try { url = new URL(url, document.baseURI).href; } catch (e) { /* as given */ } }
    return url;
  }
  function setUrl(el, v) {
    var a = av(el), url = absolute(v);
    if (url === a.url) return;
    if (a.state !== 0) avStop(el);
    a.url = url;
    a.start = a.queued = null;
  }

  // object from parser/innerHTML/.type=: take over the data attribute before
  // the browser loads it as a plugin
  function adopt(el) {
    if (!isAv(el)) return;
    var d = nativeGetAttr.call(el, 'data');
    av(el);
    if (d !== null) {
      nativeRemoveAttr.call(el, 'data');
      setUrl(el, d);
    }
  }

  function place(el) {
    var a = el.__av, v = a.video;
    if (!v) return;
    if (!el.isConnected) {
      avStop(el);
      if (v.parentNode) v.parentNode.removeChild(v);
      clearInterval(a.timer);
      a.timer = null;
      return;
    }
    if (v.parentNode !== el.parentNode || v.previousSibling !== el) el.parentNode.insertBefore(v, el.nextSibling);
    var shown = a.loaded && el.getClientRects().length > 0 && el.style.visibility !== 'hidden';
    var s = v.style;
    s.display = shown ? '' : 'none';
    if (a.full) {
      s.position = 'fixed';
      s.left = s.top = '0px';
      s.width = '100%';
      s.height = '100%';
    } else {
      s.position = 'absolute';
      s.left = el.offsetLeft + 'px';
      s.top = el.offsetTop + 'px';
      s.width = el.offsetWidth + 'px';
      s.height = el.offsetHeight + 'px';
    }
    var z = '';
    try { z = getComputedStyle(el).zIndex; } catch (e) { z = ''; }
    s.zIndex = z && z !== 'auto' ? z : '';
  }

  function mediaError(v) {
    // OIPF error: 0 format not supported, 1 no connection, 2 other error
    var c = v.error ? v.error.code : 0;
    return c === 4 ? 0 : c === 2 ? 1 : 2;
  }

  function ensureVideo(el) {
    var a = av(el);
    if (!a.video) {
      var v = document.createElement('video');
      nativeSetAttr.call(v, 'data-hbbtv-av', '1');
      v.style.cssText = 'position:absolute;background:#000;pointer-events:none;object-fit:contain;display:none';
      v.controls = false;
      v.autoplay = false;
      v.addEventListener('playing', function () { if (a.loaded && a.speed !== 0) setState(el, 1); });
      v.addEventListener('waiting', function () { if (a.state === 1) setState(el, 4); });
      v.addEventListener('canplay', function () { if (a.loaded && a.speed === 0 && a.state === 3) setState(el, 2); });
      v.addEventListener('ended', function () {
        if (!a.loaded) return;
        var speed = a.speed;
        a.speed = 0;
        setState(el, 5);
        fire(el, 'PlaySpeedChanged', { speed: 0 });
        if (a.queued) later(function () { avNext(el, speed); });
      });
      v.addEventListener('loadedmetadata', function () {
        if (a.loaded && a.start !== null && !a.dash) v.currentTime = a.start / 1000;   // dash.js: see load()
        a.start = null;
      });
      v.addEventListener('error', function () { if (a.loaded && v.error) setState(el, 6, mediaError(v)); });
      v.addEventListener('seeked', function () {
        if (a.loaded) fire(el, 'PlayPositionChanged', { position: Math.floor(v.currentTime * 1000) });
      });
      a.video = v;
    }
    if (!a.timer) a.timer = setInterval(function () { place(el); }, 250);
    place(el);
    return a.video;
  }

  var dashWait = null;
  function withDash(cb) {
    if (window.dashjs && window.dashjs.MediaPlayer) { cb(true); return; }
    if (dashWait) { dashWait.push(cb); return; }
    dashWait = [cb];
    // dash.js is UMD: if the page uses AMD/CommonJS, there is no window.dashjs
    var saved = { define: window.define, exports: window.exports, module: window.module };
    window.define = window.exports = window.module = undefined;
    var s = document.createElement('script');
    function done(ok) {
      window.define = saved.define;
      window.exports = saved.exports;
      window.module = saved.module;
      var w = dashWait;
      dashWait = null;
      for (var i = 0; i < w.length; i++) w[i](ok && !!window.dashjs);
    }
    s.onload = function () { done(true); };
    s.onerror = function () { done(false); };
    s.src = FWD ? window.__HBBTV_FWD.dash : '/hbbtv-dash.js';
    (document.head || document.documentElement).appendChild(s);
  }

  function unload(a) {
    a.loadId++;
    a.loaded = false;
    if (a.dash) {
      try { a.dash.reset(); } catch (e) { /* ignore */ }
      a.dash = null;
    }
    if (a.video) {
      try { a.video.pause(); } catch (e) { /* ignore */ }
      if (a.video.hasAttribute('src')) {
        nativeRemoveAttr.call(a.video, 'src');
        try { a.video.load(); } catch (e) { /* ignore */ }
      }
    }
  }

  // Live streams often count their time from 1970. Such a number leaves a double no room for the
  // last digits of a frame's time, and WebKit compares the exact time: the start of a buffered
  // range can then lie a fraction of a microsecond behind its own first frame. remove() leaves that
  // frame in the buffer, and a player that jumps back in front of it may load no video any more.
  function removeFromStart() {
    var proto = window.SourceBuffer && window.SourceBuffer.prototype, remove = proto && proto.remove;
    if (!remove) return;
    proto.remove = function (start, end) {
      return remove.call(this, start > 1e-6 ? start - 1e-6 : start, end);
    };
  }
  removeFromStart();

  // MP4 does not allow a track to have the number 0. Some players that build their MP4 in the page
  // use it all the same, and browsers play it. GStreamer finds no track with this number and drops
  // the media data without an error. Such a track gets a free number here.
  function numberTracks() {
    var proto = window.SourceBuffer && window.SourceBuffer.prototype, append = proto && proto.appendBuffer;
    if (!append) return;

    // Collects where the complete MP4 boxes between start and end hold the number of a track.
    function collect(view, start, end, init, media) {
      for (var size, at; start + 8 <= end; start += size) {
        size = view.getUint32(start);
        if (size < 8 || start + size > end) return;
        at = start + 8;
        switch (view.getUint32(start + 4)) {
        case 0x6D6F6F76: // moov
        case 0x7472616B: // trak
        case 0x6D766578: // mvex
        case 0x6D6F6F66: // moof
        case 0x74726166: // traf
          collect(view, at, start + size, init, media);
          break;
        case 0x746B6864: // tkhd, version 1 has longer times in front of the number
          init.push(at + (view.getUint8(at) === 1 ? 20 : 12));
          break;
        case 0x74726578: // trex
          init.push(at + 4);
          break;
        case 0x74666864: // tfhd
          media.push(at + 4);
          break;
        }
      }
    }

    function renumber(buffer, data) {
      var bytes = data.buffer ? new Uint8Array(data.buffer, data.byteOffset, data.byteLength) : new Uint8Array(data);
      var view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength), init = [], media = [];
      function number(at) { return view.getUint32(at); }
      function isZero(at) { return number(at) === 0; }
      collect(view, 0, bytes.length, init, media);
      if (init.length) buffer._tvfTrack = init.some(isZero) ? Math.max.apply(null, init.map(number)) + 1 : 0;
      var zero = buffer._tvfTrack ? init.concat(media).filter(isZero) : [];
      if (!zero.length) return data;
      bytes = new Uint8Array(bytes); // the page keeps its own data as it is
      view = new DataView(bytes.buffer);
      zero.forEach(function (at) { view.setUint32(at, buffer._tvfTrack); });
      return bytes;
    }

    proto.appendBuffer = function (data) {
      try { data = renumber(this, data); } catch (e) { /* not MP4: the browser judges it */ }
      return append.call(this, data);
    };
  }
  numberTracks();

  // A live stream has the duration Infinity (TS 102 796, 9.4.2). WebKit gives it only to streams that
  // come without a length. The manifest of a DASH or HLS stream has one, so the duration of a live
  // stream is 0 there, and after a pause it is the time of that pause. When the metadata is loaded,
  // the duration of a recording is known, so 0 can only be a live stream.
  function liveDuration() {
    var proto = window.HTMLMediaElement && window.HTMLMediaElement.prototype;
    var native = proto && Object.getOwnPropertyDescriptor(proto, 'duration');
    var ended = proto && Object.getOwnPropertyDescriptor(proto, 'ended');
    if (!native || !native.get || !ended || !ended.get) return;
    // while a live stream plays, WebKit's duration follows the position, so that its "ended" is
    // true all the time; only the event tells the real end
    ['ended', 'playing', 'seeking'].forEach(function (name) {
      window.addEventListener(name, function (e) { e.target._tvfEnded = name === 'ended'; }, true);
    });
    function check(e) {
      var el = e.target;
      if (!(el instanceof window.HTMLMediaElement)) return;
      el._tvfEnded = false;
      el._tvfLive = e.type === 'loadedmetadata' && /^[^?#]*\.(mpd|m3u8)([?#;]|$)/i.test(el.currentSrc) && native.get.call(el) === 0;
    }
    ['loadstart', 'emptied', 'loadedmetadata'].forEach(function (name) { window.addEventListener(name, check, true); });
    Object.defineProperty(proto, 'duration', {
      configurable: true, enumerable: native.enumerable,
      get: function () { return this._tvfLive && !this._tvfEnded ? Infinity : native.get.call(this); }
    });
    Object.defineProperty(proto, 'ended', {
      configurable: true, enumerable: ended.enumerable,
      get: function () { return this._tvfLive ? !!this._tvfEnded : ended.get.call(this); }
    });
  }
  liveDuration();

  // Seconds that dash.js has to stay behind the live point, or NaN for its own default. A live
  // manifest that lists its segments one by one gets old until dash.js loads it again after
  // minimumUpdatePeriod. A player that is closer to the live point than that reaches the end
  // of the list every time and stands still until the new one arrives.
  function dashLiveDelay(mpd) {
    var delay = mpd.minimumUpdatePeriod + 2 * mpd.minBufferTime, listed = false;
    if (mpd.type !== 'dynamic' || !(delay > mpd.minimumUpdatePeriod)) return NaN;
    (mpd.Period_asArray || []).forEach(function (period) {
      (period.AdaptationSet_asArray || []).forEach(function (set) {
        (set.Representation_asArray || []).forEach(function (rep) {
          if (rep.SegmentList || (rep.SegmentTemplate && rep.SegmentTemplate.SegmentTimeline)) listed = true;
        });
      });
    });
    if (!listed || delay <= mpd.suggestedPresentationDelay) return NaN;
    // at the far end of the time window the segments are about to disappear
    return delay < (mpd.timeShiftBufferDepth || Infinity) ? delay : NaN;
  }

  function load(el) {
    var a = el.__av, v = a.video, id;
    unload(a);
    a.loaded = true;
    id = a.loadId;
    if (/dash\+xml/i.test(nativeGetAttr.call(el, 'type') || '') || /\.mpd(\?|$)/i.test(a.url)) {
      withDash(function (ok) {
        if (id !== a.loadId) return;       // stopped in the meantime
        if (!ok) { setState(el, 6, 2); return; }
        try {
          a.dash = window.dashjs.MediaPlayer().create();
          a.dash.on(window.dashjs.MediaPlayer.events.ERROR, function () {
            if (id === a.loadId) setState(el, 6, 1);
          });
          a.dash.on(window.dashjs.MediaPlayer.events.MANIFEST_LOADED, function (e) {
            if (id === a.loadId) a.dash.updateSettings({ streaming: { delay: { liveDelay: dashLiveDelay(e.data) } } });
          });
          a.dash.initialize(v, a.url, a.speed > 0, a.start === null ? NaN : a.start / 1000);
        } catch (e) {
          setState(el, 6, 2);
        }
      });
    } else {
      v.src = a.url;
    }
  }

  // Makes the picture run at the speed closest to the one asked for (OIPF DAE 7.14.1) and
  // returns it: __HBBTV_FWD.speeds are those the TV's decoder can play at. LG's own player
  // (media.js) only knows normal speed and ignores any other value.
  var SPEEDS = (FWD && window.__HBBTV_FWD.speeds) || [1];
  function setRate(v, speed) {
    var best = SPEEDS[0], i;
    for (i = 1; i < SPEEDS.length; i++) {
      if (Math.abs(SPEEDS[i] - speed) < Math.abs(best - speed)) best = SPEEDS[i];
    }
    v.defaultPlaybackRate = best;   // it has to survive the loading of the source
    v.playbackRate = best;
    return v.playbackRate;
  }

  // Every call is answered by PlaySpeedChanged with the resulting speed, whether it has
  // changed or not (TS 102 796, table A.1)
  function avPlay(el, speed) {
    adopt(el);   // innerHTML + immediate play(): the observer would come too late
    var a = av(el), v;
    speed = speed === undefined ? 1 : Number(speed);
    if (!a.url || isNaN(speed) || speed < 0) {   // no rewind
      fire(el, 'PlaySpeedChanged', { speed: a.speed });
      return true;   // always (7.14.1), the event tells the speed
    }
    v = ensureVideo(el);
    if (!a.loaded || a.state === 0 || a.state === 6) {
      a.speed = speed;
      load(el);
      setState(el, 3);
      place(el);
    } else if (a.state === 5) {
      v.currentTime = (a.start || 0) / 1000;
      a.start = null;
    }
    a.speed = speed === 0 ? 0 : setRate(v, speed);
    fire(el, 'PlaySpeedChanged', { speed: a.speed });
    if (speed === 0) {
      v.pause();
      if (a.state === 1 || a.state === 4) setState(el, 2);
    } else {
      if (!a.dash && v.hasAttribute('src')) {
        var p = v.play();
        if (p && p.catch) p.catch(function () { /* the 'error' event reports it */ });
      } else if (a.dash) {
        try { a.dash.play(); } catch (e) { /* not ready yet: autoplay */ }
      }
    }
    return true;
  }

  function avStop(el) {
    var a = el.__av;
    if (!a) return true;
    unload(a);
    a.speed = 0;
    a.start = a.queued = null;
    if (a.video) a.video.style.display = 'none';
    setState(el, 0);
    return true;
  }

  // seek(): while nothing plays, the position is kept for the next play()
  function avSeek(el, ms) {
    var a = av(el), v = a.video;
    ms = Number(ms);
    if (!(ms >= 0)) return false;
    if (a.loaded && v && v.duration > 0 && ms > v.duration * 1000) return false;
    if (!a.loaded || a.state === 0 || a.state === 5 || a.state === 6 || (!v.readyState && !a.dash)) {
      a.start = ms;
      fire(el, 'PlayPositionChanged', { position: ms });
    } else {
      v.currentTime = ms / 1000;   // seeked: PlayPositionChanged
    }
    return true;
  }

  // queue(): one medium that starts when the current one has ended
  function avQueue(el, url) {
    var a = av(el);
    if (url === null) {
      a.queued = null;
      return true;
    }
    if (a.queued) return false;
    if (a.state === 0 || a.state === 5 || a.state === 6) {
      setUrl(el, url);
      return avPlay(el, 1);
    }
    a.queued = absolute(url);
    return true;
  }
  function avNext(el, speed) {
    var a = el.__av;
    if (a.state !== 5 || !a.queued) return;
    unload(a);
    a.url = a.queued;
    a.queued = null;
    avPlay(el, speed || 1);
  }

  // Tracks of the medium as AVComponent (7.14.4): video, audio and, as far as WebKit
  // shows them itself, subtitles
  function avComponents(el) {
    var a = el.__av, v = a && a.video, out = [];
    function add(type, track, active, language, description, channels) {
      var o = { componentTag: undefined, pid: undefined, type: type, encoding: '', encrypted: false };
      if (type === 0) o.aspectRatio = v.videoHeight ? Math.round(100 * v.videoWidth / v.videoHeight) / 100 : undefined;
      else o.language = language || '';
      if (type === 1) {
        o.audioDescription = description;
        o.audioChannels = channels;
      }
      if (type === 2) {
        o.hearingImpaired = track.kind === 'captions';
        o.label = track.label || '';
      }
      out.push(define(o, { __track: track, __active: active, __sub: '' }));
    }
    function each(list, fn) { for (var i = 0; list && i < list.length; i++) fn(list[i]); }
    if (!v || !a.loaded) return out;
    if (a.dash) {
      try {
        ['video', 'audio'].forEach(function (kind, type) {
          var now = a.dash.getCurrentTrackFor(kind);
          each(a.dash.getTracksFor(kind), function (t) {
            var roles = JSON.stringify([t.roles, t.accessibility]);
            add(type, t, !!now && now.index === t.index && now.id === t.id, t.lang, /descri|"1"/.test(roles), undefined);
          });
        });
      } catch (e) { /* not ready yet */ }
      return out;
    }
    each(v.videoTracks, function (t) { add(0, t, t.selected); });
    each(v.audioTracks, function (t) { add(1, t, t.enabled, t.language, /descriptions/.test(t.kind), undefined); });
    each(v.textTracks, function (t) {
      if (t.kind === 'subtitles' || t.kind === 'captions') add(2, t, t.mode === 'showing', t.language);
    });
    return out;
  }
  function avSelect(el, c, on) {
    var all = avComponents(el), t;
    if (c !== null && typeof c === 'object') t = all.filter(function (x) { return x.__track === c.__track; })[0];
    else {
      all = all.filter(function (x) { return x.type === Number(c); });
      t = all.filter(function (x) { return x.__active; })[0] || (on ? all[0] : undefined);
    }
    if (!t || t.__active === !!on || (t.type !== 2 && !on)) return;
    if (el.__av.dash) el.__av.dash.setCurrentTrack(t.__track);
    else {
      all.forEach(function (x) {
        if (x.type !== t.type) return;
        var chosen = on && x === t;
        if (x.type === 1) x.__track.enabled = chosen;
        else if (x.type === 2) x.__track.mode = chosen ? 'showing' : 'disabled';
        else x.__track.selected = chosen;
      });
    }
    selectedChanged(el, t.type);
  }

  // Playback in the HbbTV app (A/V object or its own <video>, even
  // paused): the webOS app stops its TV picture meanwhile; "off" only after
  // 1 s of quiet (ad -> content)
  var mediaOn = false, mediaOffTimer = null;
  function mediaCheck() {
    var on = false, i, m, list = document.querySelectorAll('video,audio');
    for (i = 0; i < avEls.length && !on; i++) {
      m = avEls[i].__av;
      if (m.state >= 1 && m.state <= 4) on = true;
    }
    for (i = 0; i < list.length && !on; i++) {
      m = list[i];
      if ((m.currentSrc || m.src) && !m.ended && !m.error && m.getClientRects().length > 0) on = true;
    }
    if (on) {
      clearTimeout(mediaOffTimer);
      mediaOffTimer = null;
      if (!mediaOn) { mediaOn = true; post({ type: 'hbbtv-media', playing: true }); }
    } else if (mediaOn && !mediaOffTimer) {
      mediaOffTimer = setTimeout(function () {
        mediaOffTimer = null;
        mediaOn = false;
        post({ type: 'hbbtv-media', playing: false });
      }, 1000);
    }
  }
  ['play', 'playing', 'pause', 'ended', 'emptied', 'error'].forEach(function (n) {
    document.addEventListener(n, function () { setTimeout(mediaCheck, 0); }, true);
  });
  setInterval(mediaCheck, 1000);

  function hasType(el, type) { return (nativeGetAttr.call(el, 'type') || '').toLowerCase() === type; }
  // for events of the channel: the objects that have the picture
  function bcBound() { return bcEls.filter(function (el) { return bcOf(el).state !== UNREALIZED; }); }

  // Components of the TV picture (OIPF DAE 7.16.5 AVComponent): video, audio,
  // subtitles of the HTSP subscription with Component Tag (__HBBTV_FWD.channel.components,
  // tvh with HTSP extension). Selecting goes to TVF (this session only).
  function component(c) {
    var o = { componentTag: c.tag, pid: c.index, type: c.kind, encoding: c.enc || '', encrypted: false };
    if (c.kind === 0) o.aspectRatio = undefined;   // not known here
    if (c.kind === 1) {
      o.language = c.lang || '';
      o.audioDescription = !!c.ad;
      o.audioChannels = c.ch === 6 ? 5 : c.ch === 8 ? 7 : c.ch;   // 5.1 is 5, 7.1 is 7
    }
    if (c.kind === 2) {
      o.language = c.lang || '';
      o.hearingImpaired = !!c.hi;
      o.label = '';
    }
    // internal: subtitle ID for TVF, active
    return define(o, { __sub: c.sub || '', __active: !!c.active });
  }
  var comps = (channel.components || []).map(component);
  function ofType(type) {
    return comps.filter(function (c) { return type === undefined || type === null || c.type === Number(type); });
  }
  function components(el, type) {
    return collection(isAv(el) ? avComponents(el).filter(function (c) { return type == null || c.type === Number(type); })
                               : ofType(type));
  }
  function activeComponents(el, type) {
    return collection(components(el, type).filter(function (c) { return c.__active; }));
  }
  function selectedChanged(el, type) {
    // the handler is onSelectedComponentChanged, but the DOM event SelectedComponentChange (7.16.5.1.4)
    fire(el, 'SelectedComponentChanged', { componentType: type });
    fire(el, 'SelectedComponentChange', { componentType: type });
  }
  // selectComponent(AVComponent) or (type), the default one of the type: audio switches,
  // subtitles on; unselectComponent: subtitles off, the audio stays (a device always plays one)
  function selectComponent(el, c, on) {
    if (isAv(el)) return avSelect(el, c, on);
    var t = null, list;
    if (c !== null && typeof c === 'object') {
      t = comps.filter(function (x) { return x.type === c.type && x.pid === c.pid && x.__sub === (c.__sub || ''); })[0];
    } else {
      list = ofType(Number(c));
      t = list.filter(function (x) { return x.__active; })[0];
      if (!t && on) t = list.filter(function (x) { return x.language === configuration.preferredSubtitleLanguage; })[0] || list[0];
    }
    if (!t || t.type === 0 || (t.type === 1 && !on) || t.__active === !!on) return;
    comps.forEach(function (x) { if (x.type === t.type) x.__active = on && x === t; });
    post({ type: 'hbbtv-component', kind: t.type, index: t.pid, sub: t.__sub, on: !!on });
    selectedChanged(el, t.type);
  }
  // TVF: the components of the channel have changed, or which of them is active
  window.__tvfComponents = function (list) {
    function key(all, type, active) {
      return all.filter(function (c) { return c.type === type && (!active || c.__active); }).map(function (c) {
        return [c.pid, c.__sub, c.componentTag, c.language].join('/');
      }).join();
    }
    function changed(old, active) {
      var types = [0, 1, 2].filter(function (t) { return key(old, t, active) !== key(comps, t, active); });
      return types.length === 1 ? types[0] : types.length ? undefined : null;   // undefined: several types
    }
    var old = comps;
    comps = list.map(component);
    var set = changed(old, false), active = changed(old, true);
    bcBound().forEach(function (el) {
      if (set !== null) fire(el, 'ComponentChanged', { componentType: set });
      if (active !== null) selectedChanged(el, active);
    });
  };

  // ---- programmes and parental rating (OIPF DAE 7.13.3, 7.16.2, 7.9; TS 102 796 A.2.28) ----
  // Ratings are ages, TVF does not block anything: no threshold
  function rating(age) {
    var known = age >= 4 && age <= 18;
    return { name: known ? String(age) : undefined, scheme: 'dvb-si', value: known ? age : undefined, labels: 0,
             region: undefined };
  }
  var schemes = [define(collection([]), { name: 'dvb-si', threshold: rating(0), indexOf: function () { return -1; },
                                          iconUri: function () { return undefined; } })];
  collection(schemes, { getParentalRatingScheme: function (name) { return name === 'dvb-si' ? schemes[0] : undefined; } });

  function Programme(p) {
    this.name = p.name;
    this.description = p.text;
    this.longDescription = p.long;
    this.startTime = p.start;
    this.duration = p.duration;
    this.channelID = ch.ccid;
    // the event id and the descriptors of the broadcast do not come with the data of tvheadend
    this.programmeID = this.programmeIDType = undefined;
    this.parentalRatings = collection(p.age >= 4 && p.age <= 18 ? [rating(p.age)] : []);
  }
  define(Programme.prototype, { ID_TVA_CRID: 0, ID_DVB_EVENT: 1, ID_TVA_GROUP_CRID: 2, getSIDescriptors: function () { return null; } });

  var schedule = (channel.programmes || []).map(function (p) { return new Programme(p); });
  // the known events from a time on (seconds), the one that is on at that time first
  function programmesFrom(time) {
    return schedule.filter(function (p) { return p.startTime + p.duration > time; });
  }
  // present and following
  function programmes(el) {
    return collection(independent || bcOf(el).state === UNREALIZED ? [] : programmesFrom(Date.now() / 1000).slice(0, 2));
  }
  function programmeKey(p) { return p ? [p.name, p.startTime, p.duration, p.description, p.longDescription].join('/') : ''; }
  function ratingKey(p) { return p && p.parentalRatings.length ? p.parentalRatings[0].name : ''; }
  var shownProgrammes = programmesFrom(Date.now() / 1000).slice(0, 2);
  function checkProgrammes() {
    var now = programmesFrom(Date.now() / 1000).slice(0, 2), old = shownProgrammes;
    if (programmeKey(now[0]) + programmeKey(now[1]) === programmeKey(old[0]) + programmeKey(old[1])) return;
    shownProgrammes = now;
    bcBound().forEach(function (el) {
      fire(el, 'ProgrammesChanged');
      if (now[0] && ratingKey(now[0]) !== ratingKey(old[0]))
        fire(el, 'ParentalRatingChange', { contentID: null, ratings: now[0].parentalRatings, DRMSystemID: null, blocked: false });
    });
  }
  setInterval(checkProgrammes, 5000);   // time goes on
  // TVF: the events of the channel have changed
  window.__tvfProgrammes = function (list) {
    schedule = list.map(function (p) { return new Programme(p); });
    checkProgrammes();
  };

  // ---- metadata search (OIPF DAE 7.12), over the known events of the channel ----
  var COMPARE = [
    function (a, b) { return a === b; }, function (a, b) { return a !== b; },
    function (a, b) { return a > b; }, function (a, b) { return a >= b; },
    function (a, b) { return a < b; }, function (a, b) { return a <= b; },
    function (a, b) { return String(a).toLowerCase().indexOf(String(b).toLowerCase()) >= 0; }
  ];
  function Query(match) { define(this, { __match: match }); }
  define(Query.prototype, {
    and: function (q) { var m = this.__match; return new Query(function (p) { return m(p) && q.__match(p); }); },
    or: function (q) { var m = this.__match; return new Query(function (p) { return m(p) || q.__match(p); }); },
    not: function () { var m = this.__match; return new Query(function (p) { return !m(p); }); }
  });
  function createSearch(manager, target) {
    var query = null, channels = [], from = null, run = 0, busy = false;
    var result = collection([], {
      offset: 0, totalSize: 0,
      getResults: function (offset, count) {
        var id = ++run;
        clear();
        busy = true;
        later(function () {
          if (id !== run) return;   // changed or aborted in the meantime
          var found = independent || (channels.length && channels.indexOf(ch.ccid) < 0) ? []
            : programmesFrom(from === null ? 0 : from).filter(function (p) { return !query || query.__match(p); });
          busy = false;
          result.offset = offset;
          result.totalSize = found.length;
          found.slice(offset, offset + count).forEach(function (p) { result.push(p); });
          fire(manager, 'MetadataSearch', { search: search, state: 0 });
        });
        return false;
      },
      abort: function () { idle(); return true; }
    });
    function clear() { result.length = result.offset = result.totalSize = 0; }
    // other parameters: the results so far are void
    function idle() {
      var had = busy || result.totalSize > 0;
      run++;
      busy = false;
      clear();
      if (had) fire(manager, 'MetadataSearch', { search: search, state: 3 });
    }
    var search = define({ searchTarget: target, result: result }, {
      setQuery: function (q) { query = q; channels = []; from = null; idle(); },
      createQuery: function (field, comparison, value) {
        var m = /^programme\.(startTime|name|programmeID)$/i.exec(String(field)), compare = COMPARE[comparison];
        if (!m || !compare) return null;
        var name = { starttime: 'startTime', name: 'name', programmeid: 'programmeID' }[m[1].toLowerCase()];
        return new Query(function (p) {
          return p[name] !== undefined && compare(p[name], name === 'startTime' && comparison !== 6 ? Number(value) : String(value));
        });
      },
      addChannelConstraint: function (c) {
        if (c === null) channels = [];
        else channels = channels.concat(c.length === undefined ? c.ccid : Array.prototype.map.call(c, function (x) { return x.ccid; }));
        idle();
      },
      findProgrammesFromStream: function (c, start) {
        query = null;
        channels = [c.ccid];
        from = start === null || start === undefined ? Math.floor(Date.now() / 1000) : Number(start);
        idle();
      }
    });
    return target === 1 ? search : null;
  }

  // ---- configuration (OIPF DAE 7.3.2, TS 102 796 A.2.20) ----
  // languages follow TVF's UI language (__HBBTV_FWD.lang, ISO 639-2), the country is that of the TV
  var configuration = (function () {
    var f = window.__HBBTV_FWD || {}, l = f.lang || 'deu';
    return {
      preferredAudioLanguage: l, preferredSubtitleLanguage: l, preferredUILanguage: l,
      preferredAudioLanguage47: f.lang47 || 'de', preferredSubtitleLanguage47: f.lang47 || 'de',
      countryId: f.country || 'DEU', regionId: 0, subtitlesEnabled: true, audioDescriptionEnabled: false,
      timeShiftSynchronized: false, dtt_network_ids: undefined,
      // no identifier of the device for the pages
      deviceId: '#4',
      requestAccessToDistinctiveIdentifier: function (callback) { later(function () { callback(false); }); }
    };
  })();

  new MutationObserver(function (ms) {
    for (var i = 0; i < ms.length; i++) {
      var m = ms[i];
      if (m.type === 'attributes') {
        if (m.target.tagName === 'OBJECT') adopt(m.target);
        continue;
      }
      for (var j = 0; j < m.addedNodes.length; j++) {
        var n = m.addedNodes[j];
        if (n.nodeType !== 1) continue;
        if (n.tagName === 'OBJECT') adopt(n);
        var inner = n.getElementsByTagName ? n.getElementsByTagName('object') : [];
        for (var k = 0; k < inner.length; k++) adopt(inner[k]);
      }
    }
  }).observe(document, { childList: true, subtree: true, attributes: true, attributeFilter: ['type', 'data'] });

  // ---- DSM-CC stream events (see addStreamEventListener) ----
  var seRegs = [], seDescs = {};
  function seLog(reg, state) {
    post({ type: 'hbbtv-streamevent', url: reg.url, name: reg.name, state: state,
           tag: reg.tag === null ? -1 : reg.tag, id: reg.id === null ? -1 : reg.id });
  }
  function seFire(reg, status, hex, text) {
    var ev = { type: 'StreamEvent', name: reg.name, data: hex || '', text: text || '', status: status };
    try { reg.listener.call(reg.obj, ev); } catch (e) { /* the app's own error */ }
  }
  function seFail(reg, why) {
    seLog(reg, why);
    setTimeout(function () {
      var i = seRegs.indexOf(reg);
      if (i < 0) return;
      seRegs.splice(i, 1); /* an error ends the registration */
      seFire(reg, 'error');
    }, 0);
  }
  // stream event description (TS 102 809 8.2): <dsmcc_object component_tag=..>
  // <stream_event stream_event_id=.. stream_event_name=../>, any namespace
  function seParse(doc) {
    var map = {}, all = doc ? doc.getElementsByTagName('*') : [];
    for (var i = 0; i < all.length; i++) {
      var o = all[i];
      if (o.localName !== 'dsmcc_object') continue;
      var tag = parseInt(o.getAttribute('component_tag'), 10), evs = o.getElementsByTagName('*');
      for (var k = 0; k < evs.length; k++) {
        if (evs[k].localName !== 'stream_event') continue;
        var name = evs[k].getAttribute('stream_event_name'), id = parseInt(evs[k].getAttribute('stream_event_id'), 10);
        if (name !== null && !isNaN(id)) map[name] = { tag: isNaN(tag) ? null : tag, id: id };
      }
    }
    return map;
  }
  function seLoad(url, done) {
    var d = seDescs[url];
    if (d && d.map) return done(d.map);
    if (d) return d.wait.push(done);
    d = seDescs[url] = { map: null, wait: [done] };
    function finish(map) {
      if (map) d.map = map; else delete seDescs[url]; /* a later registration tries again */
      var w = d.wait;
      d.wait = [];
      for (var i = 0; i < w.length; i++) w[i](map);
    }
    var x = new XMLHttpRequest();
    x.onreadystatechange = function () {
      if (x.readyState !== 4) return;
      var map = null;
      try {
        if (x.status >= 200 && x.status < 300 || x.status === 0 && x.responseText)
          map = seParse(x.responseXML || new DOMParser().parseFromString(x.responseText, 'text/xml'));
      } catch (e) { map = null; }
      finish(map);
    };
    try { x.open('GET', url, true); x.send(); } catch (e) { x.onreadystatechange = null; finish(null); }
  }
  // TVF: a new stream event of the channel (component tag -1 = unknown, data hex)
  window.__tvfSE = function (tag, id, npt, hex) {
    var text = '';
    try {
      var b = new Uint8Array(hex.length / 2);
      for (var i = 0; i < b.length; i++) b[i] = parseInt(hex.substr(2 * i, 2), 16);
      text = typeof TextDecoder !== 'undefined' ? new TextDecoder('utf-8').decode(b)
                                                 : decodeURIComponent(hex.replace(/(..)/g, '%$1'));
    } catch (e) { text = ''; }
    var regs = seRegs.slice();
    for (var k = 0; k < regs.length; k++) {
      var r = regs[k];
      if (!r.bound || r.id !== id || (r.tag !== null && tag >= 0 && r.tag !== tag)) continue;
      if (!r.fired++) seLog(r, 'first event');
      seFire(r, 'trigger', hex, text);
    }
  };

  var proto = window.HTMLObjectElement && window.HTMLObjectElement.prototype;
  if (proto) {
    // data/attributes of the A/V objects (even if type is still missing: the order
    // data before type does occur)
    var nativeData = Object.getOwnPropertyDescriptor(proto, 'data');
    Object.defineProperty(proto, 'data', {
      get: function () {
        adopt(this);
        return this.__av ? this.__av.url : isBc(this) ? '' : nativeData.get.call(this);
      },
      set: function (v) {
        if (isBc(this)) return;   // no effect (OIPF DAE 7.13.1.2)
        if (isAv(this) || !nativeGetAttr.call(this, 'type')) setData(this, v);
        else nativeData.set.call(this, v);
      },
      configurable: true
    });
    // the set value wins: an attribute from parser/innerHTML (also data="")
    // is dropped, otherwise adopt() would take it later (play(), observer) and
    // clear the URL - Anixe: '<object type="video/mp4" data="">', then
    // vid.data = url; vid.play(1)
    function setData(el, v) {
      nativeRemoveAttr.call(el, 'data');
      setUrl(el, v);
    }
    proto.setAttribute = function (n, v) {
      var ln = String(n).toLowerCase();
      if (ln === 'data' && (isAv(this) || !nativeGetAttr.call(this, 'type'))) { setData(this, v); return; }
      nativeSetAttr.call(this, n, v);
      if (ln === 'type') adopt(this);
    };
    proto.getAttribute = function (n) {
      if (String(n).toLowerCase() === 'data') adopt(this);
      if (this.__av && String(n).toLowerCase() === 'data') return this.__av.url || null;
      return nativeGetAttr.call(this, n);
    };
    proto.removeAttribute = function (n) {
      if (this.__av && String(n).toLowerCase() === 'data') { setUrl(this, ''); return; }
      nativeRemoveAttr.call(this, n);
    };
    Object.defineProperty(proto, 'playState', {
      get: function () { var a = avOf(this); return a ? a.state : isBc(this) ? bcOf(this).state : 0; },
      configurable: true
    });
    Object.defineProperty(proto, 'fullScreen', {
      get: function () { var a = avOf(this); return a ? a.full : isBc(this) && bcOf(this).full; },
      configurable: true
    });
    Object.defineProperty(proto, 'playPosition', {
      get: function () {
        var a = avOf(this);
        if (a && a.start !== null) return a.start;
        return a && a.video && a.loaded ? Math.floor(a.video.currentTime * 1000) : 0;
      },
      configurable: true
    });
    Object.defineProperty(proto, 'playTime', {
      get: function () {
        // not known (yet): undefined; a live stream: Infinity (TS 102 796, 9.4.3)
        var a = avOf(this), d = a && a.video && a.loaded ? a.video.duration : NaN;
        return isNaN(d) ? undefined : Math.floor(d * 1000);
      },
      configurable: true
    });
    Object.defineProperty(proto, 'speed', {
      get: function () { var a = avOf(this); return a ? a.speed : 0; },
      configurable: true
    });
    Object.defineProperty(proto, 'error', {
      get: function () { var a = avOf(this); return a && a.state === 6 ? a.error : undefined; },
      configurable: true
    });
    proto.play = function (speed) { return avPlay(this, speed); };
    proto.seek = function (ms) { return isAv(this) && avSeek(this, ms); };
    // the volume of the TV picture cannot be changed here
    proto.setVolume = function (v) {
      if (!isAv(this)) return false;
      var a = av(this);
      a.volume = Math.max(0, Math.min(100, Number(v)));
      if (a.video) a.video.volume = a.volume / 100;
      return true;
    };
    proto.getVolume = function () { return this.__av && this.__av.volume !== undefined ? this.__av.volume : 100; };
    proto.queue = function (url) { return isAv(this) && avQueue(this, url); };
    Object.defineProperty(proto, 'programmes', {
      get: function () { return isBc(this) ? programmes(this) : undefined; }, configurable: true
    });
    Object.defineProperty(proto, 'parentalRatingSchemes', {
      get: function () { return hasType(this, 'application/oipfparentalcontrolmanager') ? schemes : undefined; },
      configurable: true
    });
    proto.createSearch = function (target) {
      return hasType(this, 'application/oipfsearchmanager') ? createSearch(this, Number(target)) : null;
    };
    proto.getComponents = function (type) { return components(this, type); };
    proto.getCurrentActiveComponents = function (type) { return activeComponents(this, type); };
    proto.selectComponent = function (c) { selectComponent(this, c, true); };
    proto.unselectComponent = function (c) { selectComponent(this, c, false); };
    proto.COMPONENT_TYPE_VIDEO = 0;
    proto.COMPONENT_TYPE_AUDIO = 1;
    proto.COMPONENT_TYPE_SUBTITLE = 2;

    proto.getOwnerApplication = function () { return app; };
    // video/broadcast: stop() ends the presentation, bindToCurrentChannel() brings it
    // back, release() gives the picture back to TVF, setChannel(null) makes the app
    // broadcast-independent (then no TV picture at all)
    proto.bindToCurrentChannel = function () {
      broadcastRelated();
      return isBc(this) ? bcBind(this) : null;
    };
    proto.setChannel = function (c) { if (isBc(this)) bcSetChannel(this, c); };
    proto.createChannelObject = createChannel;
    proto.prevChannel = function () { if (isBc(this)) bcStep(this, -1); };
    proto.nextChannel = function () { if (isBc(this)) bcStep(this, 1); };
    proto.setFullScreen = function (f) {
      f = !!f;
      if (isAv(this)) {
        if (av(this).full === f) return;
        av(this).full = f;
        place(this);
      } else {
        if (!isBc(this) || independent || bcOf(this).full === f) return;
        bcOf(this).full = f;
        if (bcOf(this).state !== UNREALIZED) videoRect(this);
      }
      fire(this, 'FullScreenChange');
    };
    proto.stop = function () {
      if (isAv(this)) return avStop(this);
      if (!isBc(this) || independent || (bcOf(this).state !== CONNECTING && bcOf(this).state !== PRESENTING)) return;
      bcState(this, STOPPED);
      post({ type: 'hbbtv-broadcast', on: false, why: 'stop' });
    };
    proto.release = function () {
      if (isAv(this)) return avStop(this);
      if (isBc(this)) bcRelease(this);
    };
    proto.getChannelConfig = function () {
      broadcastRelated();
      return { channelList: channelList(), currentChannel: ch };
    };
    // DSM-CC stream events (ETSI TS 102 796 8.2.1.2, OIPF DAE 7.13.21): the
    // tvheadend fork passes the stream descriptor sections of the channel, TVF
    // calls __tvfSE (below) for each new event. targetURL names a stream event
    // description file (XML) that maps the event names to component tag and
    // event id. StreamEvent objects in the object carousel (dvb: URLs) are not
    // available: status "error", as for an unknown name.
    proto.addStreamEventListener = function (url, name, listener) {
      if (typeof listener !== 'function') return;
      var reg = { obj: this, url: String(url), name: String(name), listener: listener, tag: null, id: null,
                  bound: false, fired: 0 };
      for (var i = 0; i < seRegs.length; i++) {
        var r = seRegs[i];
        if (r.obj === reg.obj && r.url === reg.url && r.name === reg.name && r.listener === listener) return;
      }
      seRegs.push(reg);
      if (/^dvb:/i.test(reg.url)) return seFail(reg, 'object carousel - not available');
      var abs = reg.url;
      try { abs = new URL(reg.url, location.href).href; } catch (e) { /* as it is */ }
      seLoad(abs, function (map) {
        if (seRegs.indexOf(reg) < 0) return;
        var ev = map && map[reg.name];
        if (!ev) return seFail(reg, map ? 'no such event' : 'description not loaded');
        reg.tag = ev.tag;
        reg.id = ev.id;
        reg.bound = true;
        seLog(reg, 'registered');
      });
    };
    proto.removeStreamEventListener = function (url, name, listener) {
      for (var i = seRegs.length - 1; i >= 0; i--) {
        var r = seRegs[i];
        if (r.obj === this && r.url === String(url) && r.name === String(name) && r.listener === listener)
          seRegs.splice(i, 1);
      }
    };
    // application/oipfCapabilities
    // HEVC up to UHD (TV with a UHD panel, __HBBTV_FWD.uhd): the profile names of the
    // TV's own HbbTV browser (libHbbtv2Plugin) and its video_display_format - apps
    // such as ZDF only offer UHD to devices whose capabilities name them
    var HEVC_CAPS = (function () {
      var x = '';
      ['MP4_HEVC_HD_25_8_HEAAC_EBUTTD', 'MP4_HEVC_HD_25_10_HEAAC_EBUTTD', 'MP4_HEVC_UHD_25_HEAAC_EBUTTD'].forEach(function (n) {
        x += '<video_profile name="' + n + '" type="video/mp4"/>' +
             '<video_profile name="' + n + '" type="video/mp4" transport="dash"/>';
      });
      return x + '<video_display_format width="3840" height="2160" frame_rate="50" bit_depth="10" colorimetry="bt709 bt2020"/>';
    })();
    window.__HBBTV_HEVC_CAPS = HEVC_CAPS;
    // the base profile and the options in the name of its ui_profile (TS 102 796 10.2.4.8)
    proto.hasCapability = function (c) {
      var ui = this.xmlCapabilities.getElementsByTagName('ui_profile')[0].getAttribute('name').split('+');
      return String(c).split('+').every(function (x, i) { return (x === '' && i === 0) || ui.indexOf(x) >= 0; }) && c !== '';
    };
    try {
      var caps = null;
      Object.defineProperty(proto, 'xmlCapabilities', {
        get: function () {
          if (!caps)
            caps = new DOMParser().parseFromString(
              '<profilelist><ui_profile name="OITF_HD_UIPROF+DVB_S+TRICKMODE"><ext><parentalcontrol schemes="dvb-si">true</parentalcontrol>' +
              '<clientMetadata type="dvb-si">true</clientMetadata></ext></ui_profile><audio_profile name="MPEG1_L3" type="audio/mpeg"/>' +
              '<video_profile name="MP4_AVC_SD_25_HEAAC" type="video/mp4"/><video_profile name="MP4_AVC_HD_25_HEAAC" type="video/mp4"/>' +
              '<video_profile name="MP4_AVC_SD_25_HEAAC" type="video/mp4" transport="dash"/>' +
              '<video_profile name="MP4_AVC_HD_25_HEAAC" type="video/mp4" transport="dash"/>' +
              (window.__HBBTV_FWD && window.__HBBTV_FWD.uhd ? HEVC_CAPS : '') +
              '</profilelist>', 'text/xml');
          return caps;
        }, configurable: true
      });
      // There is one decoder, it is free once the TV picture is stopped and no video plays (A.2.30)
      var decodes = function (uhd) {
        var stopped = independent || bcEls.some(function (el) { return bcOf(el).state === STOPPED; });
        return stopped && !mediaOn && (!uhd || (FWD && window.__HBBTV_FWD.uhd)) ? 1 : 0;
      };
      Object.defineProperty(proto, 'extraSDVideoDecodes', { get: function () { return decodes(false); }, configurable: true });
      Object.defineProperty(proto, 'extraHDVideoDecodes', { get: function () { return decodes(false); }, configurable: true });
      Object.defineProperty(proto, 'extraUHDVideoDecodes', { get: function () { return decodes(true); }, configurable: true });
    } catch (e) { /* ignore */ }
    Object.defineProperty(proto, 'currentChannel', {
      get: function () {
        if (!isBc(this)) return undefined;
        return independent || bcOf(this).state === UNREALIZED ? null : ch;
      }, configurable: true
    });
    // oipfConfiguration
    try {
      Object.defineProperty(proto, 'configuration', {
        get: function () { return configuration; }, configurable: true
      });
      Object.defineProperty(proto, 'localSystem', {
        get: function () { return { deviceID: 'tvh-webos', modelName: 'webOS', vendorName: 'LGE', softwareVersion: '1' }; },
        configurable: true
      });
    } catch (e) { /* ignore */ }
  }

  // Track the position of the TV picture (the apps scale it via style): one timer for
  // the object that has the picture. If the page removes it, the picture is TVF's again.
  var watched = null, watchTimer = null;
  function follow() {
    if (watched && watched.isConnected && bcOf(watched).state !== UNREALIZED) videoRect(watched);
    else if (holedBc || holes.length || watched) fullPicture();
  }
  function watch(el) {
    watched = el;
    // the rectangle as the next frame shows it: Anixe binds before it sizes
    // the object again (full size at the small position, until the next poll)
    var done = false;
    var first = function () { if (!done) { done = true; follow(); } };
    if (window.requestAnimationFrame) window.requestAnimationFrame(first);
    setTimeout(first, 100);
    if (!watchTimer) watchTimer = setInterval(follow, 400);
  }

  // OIPF DAE 7.1, drm.js adds the DRM agent
  var OBJECTS = { ApplicationManager: 'application/oipfApplicationManager', VideoBroadcast: 'video/broadcast',
    Configuration: 'application/oipfConfiguration', Capabilities: 'application/oipfCapabilities',
    ParentalControlManager: 'application/oipfParentalControlManager', SearchManager: 'application/oipfSearchManager',
    DrmAgent: 'application/oipfDrmAgent', VideoMpeg: 'video/mp4' };
  var factory = window.oipfObjectFactory = {
    isObjectSupported: function (type) {
      type = String(type).toLowerCase();
      return AV_TYPE.test(type) || Object.keys(OBJECTS).some(function (n) {
        return OBJECTS[n].toLowerCase() === type && typeof factory['create' + n + 'Object'] === 'function';
      });
    }
  };
  Object.keys(OBJECTS).forEach(function (n) {
    if (n === 'DrmAgent') return;
    factory['create' + n + 'Object'] = function () {
      var o = document.createElement('object');
      o.type = OBJECTS[n];
      return o;
    };
  });

  // OIPF DAE 7.15.5
  if (!window.debug) window.debug = function (text) { console.log(String(text)); };

  // The page's own background stays as it is. The view beneath it is transparent, so the TV
  // picture shows wherever the page does not paint; an application that wants to see it says so
  // in its style sheet (TS 102 796, 5.3.3.1).
  document.addEventListener('DOMContentLoaded', function () {
    // include a keyset already set during loading (otherwise all keys apply)
    post({ type: 'hbbtv-loaded', url: String(window.location.href), keyset: keysSet ? keyValue : null,
          pointer: pointer });
  });
  // The objects of the page before are gone. If the new one has not taken the picture when it
  // is loaded, it is TVF's again - also after a stop() of the page before.
  window.addEventListener('load', function () {
    var taken = bcEls.some(function (el) { return bcOf(el).state !== UNREALIZED; });
    if (!independent && !taken) post({ type: 'hbbtv-broadcast', on: true, why: 'new page' });
  });
  // the page is being left: if a page without the polyfill follows (https - the
  // polyfill cannot get in there, and only there is DRM/EME available), it gets
  // the real keys
  window.addEventListener('pagehide', function () { post({ type: 'hbbtv-unload' }); });
  window.close = function () { post({ type: 'hbbtv-exit' }); };
})();
