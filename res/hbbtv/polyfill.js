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
// Keys arrive as real key presses. What the page asks for (keyset, position of
// the TV picture, "exit app" ...) goes straight to TVF, never through the page:
// pages listen for messages themselves and take each of them for their own.
(function () {
  'use strict';
  // what TVF says about the app and the channel (hbbweb.c user_script)
  var TVF = window.__HBBTV_FWD || {};
  // Documents outside the application boundary, i.e. from another origin, are not
  // trusted (TS 102 796, 6.3): for a frame of another site this throws, and what it
  // asks for stays without effect. A frame of the application's own origin belongs to it.
  var TOP = window.top === window;
  function post(msg) {
    msg.app = TVF.app;   // a message can be late: the app that has sent it
    try { window.top.webkit.messageHandlers.tvf.postMessage(msg); } catch (e) { /* no TVF, or a foreign frame */ }
  }
  // Chromium shows "Couldn't load plugin" for unknown plugin objects:
  // the OIPF objects invisible (their position stays measurable); A/V objects
  // are shown by a <video> next to them (see below) if the page does not hide them itself
  try {
    var st = document.createElement('style');
    // TVF's renderer with the compositor hole (compositorHole below): the
    // broadcast object stays visible - an invisible element punches no hole,
    // and WebKit draws nothing for it - so the app's own visibility applies
    var bc = TVF.hole ? ':not([type="video/broadcast" i])' : '';
    // HbbTV devices show no scrollbars
    st.textContent = 'object[type^="application/"]:not([type*="dash+xml" i]):not([type*="mpegurl" i])' +
                     '{visibility:hidden !important}' +
                     'object[type^="video/"]' + bc + ',object[type^="audio/"],object[type*="dash+xml" i],object[type*="mpegurl" i]' +
                     '{opacity:0 !important;pointer-events:none}::-webkit-scrollbar{display:none}';
    if (document.documentElement) (document.head || document.documentElement).appendChild(st);
    else new MutationObserver(function (m, o) { // some browsers run this before there is anything
      if (!document.documentElement) return;
      o.disconnect();
      document.documentElement.appendChild(st);
    }).observe(document, { childList: true });
  } catch (e) { /* ignore */ }

  // the channel: name, number, DVB ID onid/tsid/sid, components, programmes and AIT. Broadcaster apps
  // choose their content by it, e.g. the ARD start bar
  var channel = TVF.channel || {};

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
  var activated = TVF.activated !== false;
  if (!activated) {
    // (the key may go to a frame, but the keyset is the one of the top document)
    window.__tvfKey = function () { activated = true; };
    window.addEventListener('keydown', function first() {
      window.__tvfKey();
      if (!TOP) try { window.top.__tvfKey(); } catch (e) { /* a foreign frame */ }
      window.removeEventListener('keydown', first, true);
    }, true);
  }
  // The keyset belongs to the application, not to the page: TVF passes on what the page before has
  // set (TVF.keyset). At its start an app of the channel has no keys, a broadcast-independent
  // one has all of them (OIPF DAE 7.2.5). There are pages that call setValue() only when value is
  // still 0, and others that add keys to it.
  var keyValue = 0;
  var keyset = {
    RED: 0x1, GREEN: 0x2, YELLOW: 0x4, BLUE: 0x8, NAVIGATION: 0x10, VCR: 0x20,
    SCROLL: 0x40, INFO: 0x80, NUMERIC: 0x100, ALPHA: 0x200, OTHER: 0x400,
    setValue: function (v) {
      keyValue = v & keyset.maximumValue;
      post({ type: 'hbbtv-keyset', value: keyValue });
      return keyValue;
    },
    getKeyIcon: function () { return null; }
  };
  getter(keyset, 'value', function () { return keyValue; });
  // the keys of TS 102 796 table 12: colours, navigation, player, digits
  getter(keyset, 'maximumValue', function () { return activated ? 0x13F : 0x1F; });
  if (typeof TVF.keyset === 'number') keyValue = TVF.keyset & keyset.maximumValue;
  else if (TVF.independent) keyValue = keyset.maximumValue;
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

  // ---- Application Manager ----
  // The object of an application that createApplication() has started is that of this one, too: the new
  // one takes its place when it has loaded
  var managers = [], started = null;
  function application(mine) {
    var o = {
      keyset: keyset,
      visible: mine && !!TVF.visible,
      // free memory: not known
      privateData: { keyset: keyset, getFreeMem: function () { return -1; } },
      show: function () { o.visible = true; post({ type: 'hbbtv-show', other: !mine }); return true; },
      hide: function () { o.visible = false; post({ type: 'hbbtv-hide', other: !mine }); return true; },
      createApplication: function (url) {
        var u = String(url), ait = /^dvb:\/\/current\.ait\/([0-9a-f]+)\.([0-9a-f]+)/i.exec(u), known = !!ait;
        if (ait) {
          // An app from the AIT of the channel, TVF resolves the address. One that is not in it cannot
          // be created: the ARD start bar then loads the section itself (Film/Serien Highlights)
          var org = parseInt(ait[1], 16), id = parseInt(ait[2], 16);
          known = !channel.ait || channel.ait.some(function (a) { return a.org === org && a.app === id; });
        } else {
          try { u = new URL(u, document.baseURI).href; } catch (e) { u = ''; }
          known = /^https?:/i.test(u);
        }
        started = application(false);
        if (known) post({ type: 'hbbtv-launch', url: u });
        else window.__tvfLoadError();
        return known ? started : null;
      },
      destroyApplication: function () { post({ type: 'hbbtv-exit', other: !mine }); }
    };
    o['private'] = o.privateData;
    return o;
  }
  var app = application(true), own = app;
  // TVF: the application that this one has started does not load (OIPF DAE 7.2.1.4)
  window.__tvfLoadError = function () {
    for (var n in started) delete started[n];
    managers.forEach(function (m) { fire(m, 'ApplicationLoadError', { appl: started }); });
  };
  // One application, whatever frame asks for it: the frames of its own origin share the object
  // of the top document, with its keyset
  var reached = TOP;   // by TVF, which speaks to the top document
  if (TOP) Object.defineProperty(window, '__tvfApp', { value: app });
  else {
    try { app = window.top.__tvfApp || app; } catch (e) { /* a foreign frame */ }
    reached = app !== own;
  }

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
  function currentChannel() {
    return new Channel({
      channelType: channel.radio ? 1 : 0, idType: 15, name: channel.name || '', ccid: 'ccid:' + (channel.sid || 0),
      onid: channel.onid, tsid: channel.tsid, sid: channel.sid, nid: channel.onid, dsd: undefined,
      majorChannel: undefined, terminalChannel: channel.number
    });
  }
  var ch = currentChannel();

  // A broadcast-independent application has no access to the channel (TS 102 796 6.2.2.6):
  // started with a web address, or after setChannel(null). TVF remembers it for the
  // following pages.
  var independent = !!TVF.independent;
  if (app === own) getter(app.privateData, 'currentChannel', function () { return independent ? null : ch; });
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
  function isBc(el) { return !!el && el.localName === 'object' && /^\s*video\/broadcast/i.test(nativeGetAttr.call(el, 'type') || ''); }
  function bcOf(el) {
    if (!el.__bc) {
      define(el, { __bc: { state: UNREALIZED, full: false, volume: 100 } });
      bcEls.push(el);
    }
    return el.__bc;
  }
  function bcActive(el) { return el.isConnected && (bcOf(el).state === CONNECTING || bcOf(el).state === PRESENTING); }

  function bcState(el, state, error) {
    bcOf(el).state = state;
    if (state === UNREALIZED) bcGone(el);
    fire(el, 'PlayStateChange', { state: state, error: error });
  }
  // An object that leaves the channel: its listeners and its volume (TS 102 796 8.2.1.1, 10.2.12)
  function bcGone(el) {
    seDrop(el);
    bcVolume(el, 100);
  }
  // 0 to 100, from there on in decibels below the volume of the TV; TVF wants the amplitude
  function bcVolume(el, v) {
    var b = bcOf(el);
    if (v === b.volume) return false;
    b.volume = v;
    post({ type: 'hbbtv-volume', percent: v > 0 ? Math.round(100 * Math.pow(10, (v - 100) / 20)) : 0 });
    return true;
  }
  function bcError(el, c, error) { fire(el, 'ChannelChangeError', { channel: c, errorState: error }); }

  // only one object at a time can have the picture; one that the page has removed has lost it
  function bcTaken(el) {
    for (var i = 0; i < bcEls.length; i++) {
      if (bcEls[i] === el) continue;
      if (bcActive(bcEls[i])) return true;
      bcOf(bcEls[i]).state = UNREALIZED;
      bcGone(bcEls[i]);
    }
    return false;
  }

  // TVF: another channel is selected, and the application may be one of that channel, too
  window.__tvfMoved = function () {
    bcBound().forEach(function (el) {
      seDrop(el);
      bcState(el, CONNECTING);
    });
  };
  // TVF: it is, and this is the channel. __tvfBC follows with the picture of it
  window.__tvfChannel = function (c) {
    channel = c;
    ch = currentChannel();
    compsText = JSON.stringify(channel.components || []);
    comps = (channel.components || []).map(component);
    seDescs = {};
    window.__tvfProgrammes(channel.programmes || []);
  };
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
    if (!reached) later(window.__tvfBC);   // nobody reports the picture there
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

  // TVF's own renderer (TVF.hole, WebKit patch tvf-video-hole) punches
  // the hole in the compositor, as media.js does for <video>: everything
  // composited below the object is cut away, whatever draws there - also the
  // backgrounds of elements that are not its ancestors, which punchHole()
  // cannot reach (Anixe's film list: picture hidden, sound on). punchHole()
  // is for bundles without it.
  var NATIVE_HOLE = !!TVF.hole, holedBc = null;
  function closeCompositorHole() {
    if (!holedBc) return;
    Element.prototype.removeAttribute.call(holedBc, 'tvf-hole');
    holedBc.style.removeProperty('will-change');
    holedBc = null;
  }
  function compositorHole(el) {
    if (holedBc !== el) closeCompositorHole();
    holedBc = el;
    // own compositing layer, even if the page has overwritten will-change
    if (el.style.getPropertyValue('will-change') !== 'transform' || el.style.getPropertyPriority('will-change') !== 'important')
      el.style.setProperty('will-change', 'transform', 'important');
    if (!Element.prototype.hasAttribute.call(el, 'tvf-hole')) Element.prototype.setAttribute.call(el, 'tvf-hole', '');
  }

  function postRect(r) {
    var x = r.left, y = r.top, w = window;
    try {
      for (; w !== window.top; w = w.parent) {   // in a frame: from its corner to that of the page
        var f = w.frameElement, o = f.getBoundingClientRect();
        x += o.left + f.clientLeft;
        y += o.top + f.clientTop;
      }
    } catch (e) { return; /* a foreign frame */ }
    post({ type: 'hbbtv-video', x: x, y: y, w: r.width, h: r.height, vw: w.innerWidth, vh: w.innerHeight });
  }

  function videoRect(el) {
    try {
      // full screen: the whole window, whatever the size of the object is
      var r = bcOf(el).full ? { left: 0, top: 0, width: window.innerWidth, height: window.innerHeight }
                          : el.getBoundingClientRect();
      if (NATIVE_HOLE) compositorHole(el);
      else punchHole(el, r);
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
    return !!el && el.localName === 'object' && AV_TYPE.test(nativeGetAttr.call(el, 'type') || '');
  }

  function avOf(el) { return el.__av && isAv(el) ? el.__av : null; }

  function av(el) {
    if (!el.__av) {
      // start: position (ms) that seek() has set while nothing was playing; queued: see avQueue()
      el.__av = { url: '', state: 0, speed: 0, error: undefined, video: null, dash: null,
                  loaded: false, loadId: 0, full: false, timer: null, start: null, queued: null,
                  seen: false, texts: [], ttml: null };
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
    // "data" itself would make the browser load it. A copy of the object finds it here
    if (url) nativeSetAttr.call(el, 'data-tvf-url', url);
    else nativeRemoveAttr.call(el, 'data-tvf-url');
    if (url === a.url) return;
    if (a.state !== 0) avStop(el);
    a.url = url;
    a.start = a.queued = null;
    a.error = undefined;
  }

  // object from parser/innerHTML/.type=: take over the data attribute before
  // the browser loads it as a plugin
  function adopt(el) {
    if (!isAv(el)) { foreign(el); return; }
    var d = nativeGetAttr.call(el, 'data');
    if (d === null && !el.__av) d = nativeGetAttr.call(el, 'data-tvf-url');
    var a = av(el), type = nativeGetAttr.call(el, 'type');
    // another type stops it like another address (OIPF DAE 7.14.1.1)
    if (a.type !== undefined && a.type !== type && a.state !== 0) avStop(el);
    a.type = type;
    if (d !== null) {
      nativeRemoveAttr.call(el, 'data');
      setUrl(el, d);
    }
  }

  // The address was set before the type, and it is no A/V object: the browser loads it
  function foreign(el) {
    if (!el.__av || el.localName !== 'object' || !nativeGetAttr.call(el, 'type')) return;
    noAv(el);
  }
  function noAv(el) {
    var url = el.__av.url;
    if (el.__av.state !== 0) avStop(el);
    away(el);
    delete el.__av;
    nativeRemoveAttr.call(el, 'data-tvf-url');
    if (url && !isBc(el)) nativeSetAttr.call(el, 'data', url);
  }
  // Its video leaves the page. The next play() brings it back
  function away(el) {
    var a = el.__av, i = avEls.indexOf(el);
    if (i >= 0) avEls.splice(i, 1);
    clearInterval(a.timer);
    a.timer = null;
    if (a.ttml) a.ttml.remove();
    if (a.video && a.video.parentNode) a.video.parentNode.removeChild(a.video);
  }

  // In a page without layout yet, or while the object is hidden from the start, there is nothing to stop
  function gone(el) {
    if (!el.isConnected) return true;
    if (getComputedStyle(el).display !== 'none') el.__av.seen = true;
    return el.__av.seen && getComputedStyle(el).display === 'none';
  }

  function place(el) {
    var a = el.__av, v = a.video;
    if (!v) return;
    // "display: none" unloads the object like its removal (TS 102 796 A.2.5.2)
    if (gone(el)) {
      a.seen = false;
      if (a.state !== 0) avStop(el);
      if (!el.isConnected) away(el);
      return;
    }
    if (v.parentNode !== el.parentNode || v.previousSibling !== el) el.parentNode.insertBefore(v, el.nextSibling);
    var shown = a.loaded && el.getClientRects().length > 0 && getComputedStyle(el).visibility !== 'hidden';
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
    if (a.ttml) { // the subtitles that dash.js draws lie on the picture
      window.__tvfTtml.layer(v, a.ttml);
      ['display', 'position', 'left', 'top', 'width', 'height', 'zIndex'].forEach(function (n) {
        if (a.ttml.style[n] !== s[n]) a.ttml.style[n] = s[n];
      });
    }
  }

  function mediaError(v) {
    // OIPF error: 0 format not supported, 1 no connection, 2 other error, 4 corrupt content
    return [2, 2, 1, 4, 0][v.error ? v.error.code : 0];
  }

  function ensureVideo(el) {
    var a = av(el);
    if (!a.video) {
      var v = document.createElement('video');
      nativeSetAttr.call(v, 'data-hbbtv-av', '1');
      v.__tvfOf = el;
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
        // (dash.js goes to the start that it knows in this event, too)
        var start = a.start, id = a.loadId;
        a.start = null;
        if (!a.loaded || start === null) return;
        if (!a.dash) v.currentTime = start / 1000;
        else later(function () { if (id === a.loadId) v.currentTime = start / 1000; });
      });
      v.addEventListener('error', function () { if (a.loaded && v.error) fail(el, mediaError(v)); });
      v.addEventListener('seeked', function () {
        if (a.loaded) fire(el, 'PlayPositionChanged', { position: Math.floor(v.currentTime * 1000) });
      });
      if (a.volume !== undefined) v.volume = a.volume / 100;
      a.video = v;
    }
    if (avEls.indexOf(el) < 0) avEls.push(el);
    if (!a.timer) a.timer = setInterval(function () { place(el); }, 250);
    place(el);
    return a.video;
  }

  // Our dash.js sets window.__tvfDash and leaves the globals of the page alone (dash.all.min.js, first line).
  // The page may have another version, too
  var dashWait = null;
  function withDash(cb) {
    if (window.__tvfDash) { cb(true); return; }
    if (dashWait) { dashWait.push(cb); return; }
    dashWait = [cb];
    var s = document.createElement('script');
    function done(ok) {
      var w = dashWait;
      dashWait = null;
      for (var i = 0; i < w.length; i++) w[i](ok && !!(window.__tvfDash && window.__tvfDash.MediaPlayer));
    }
    s.onload = function () { done(true); };
    s.onerror = function () { done(false); };
    s.src = TVF.dash;
    (document.head || document.documentElement).appendChild(s);
  }

  // An error releases what the playback has used (OIPF DAE 7.14.1.1)
  function fail(el, error) {
    unload(el.__av);
    el.__av.queued = null;   // TS 102 796 A.2.5.1
    setState(el, 6, error);
  }
  // A segment did not come. dash.js goes on with the next ones: an error only if nothing plays then
  function lost(el) {
    var a = el.__av;
    if (!a.lost) a.lost = setTimeout(function () {
      a.lost = 0;
      if (a.state === 3 || a.state === 4) fail(el, 1);
    }, 10000);
  }

  function unload(a) {
    a.loadId++;
    a.loaded = false;
    clearTimeout(a.lost);
    a.lost = 0;
    a.texts = [];
    if (a.video && window.__tvfTtml) window.__tvfTtml.hide(a.video);
    if (a.ttml) {
      a.ttml.remove();
      a.ttml = null;
    }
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
        if (!ok) { fail(el, 2); return; }
        try {
          var events = window.__tvfDash.MediaPlayer.events;
          a.dash = window.__tvfDash.MediaPlayer().create();
          var keys = window.__tvfDrm && window.__tvfDrm.keys(v); // drm.js: after a PlayReady initiator
          if (keys) a.dash.setProtectionData(keys);
          a.dash.on(events.ERROR, function (e) {
            if (id !== a.loadId) return;
            var error = e.error || {}, code = error.code, about = error.data || {};
            if (code === 33 || (about.request || about).mediaType === 'text') console.log('TVF: subtitles: ' + error.message);
            else if (code === 17 || code === 27) lost(el);
            // the manifest is not valid (TS 102 796 9.4.3), or its formats are not supported
            else fail(el, code === 10 || code === 31 || code === 32 ? 4 : code === 34 || code === 35 ? 0 : 1);
          });
          a.dash.on(events.MANIFEST_LOADED, function (e) {
            if (id === a.loadId) a.dash.updateSettings({ streaming: { delay: { liveDelay: dashLiveDelay(e.data) } } });
          });
          a.dash.on(events.TEXT_TRACKS_ADDED, function (e) {
            if (id === a.loadId) a.texts = e.tracks || [];
          });
          a.dash.updateSettings({ streaming: { text: { defaultEnabled: false } } });
          a.dash.initialize(v, a.url, a.speed > 0, a.start === null ? NaN : a.start / 1000);
          a.start = null;
          a.ttml = document.createElement('div');
          a.ttml.style.cssText = 'all:initial';
          a.dash.attachTTMLRenderingDiv(a.ttml);
          place(el);
        } catch (e) {
          console.log('TVF: dash.js: ' + e.message);
          fail(el, 2);
        }
      });
    } else {
      v.src = a.url;
    }
  }

  // Makes the picture run at the speed closest to the one asked for (OIPF DAE 7.14.1) and
  // returns it: TVF.speeds are those the TV's decoder can play at. LG's own player
  // (media.js) only knows normal speed and ignores any other value.
  var SPEEDS = TVF.speeds || [1];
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
      if (!a.url) setState(el, 6, 5);
      fire(el, 'PlaySpeedChanged', { speed: a.speed });
      return true;   // always (7.14.1), the event tells the speed
    }
    v = ensureVideo(el);
    if (!a.loaded || a.state === 0 || a.state === 6) {
      a.error = undefined;
      a.speed = speed;
      setState(el, 3);
      load(el);
      place(el);
      if (a.state === 6) return true;
    } else if (a.state === 5) {
      v.currentTime = (a.start || 0) / 1000;
      a.start = null;
    }
    a.speed = speed === 0 ? 0 : setRate(v, speed);
    fire(el, 'PlaySpeedChanged', { speed: a.speed });
    if (speed === 0) {
      v.pause();
      if (a.state === 1 || a.state === 4 || a.state === 5) setState(el, 2);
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
    if (!(ms >= 0) || (a.loaded && v && v.duration > 0 && ms > v.duration * 1000)) {
      fire(el, 'PlayPositionChanged', { position: el.playPosition });   // rejected: the one that stays
      return false;
    }
    if (!a.loaded || a.state === 0 || a.state === 5 || a.state === 6 || !v.readyState) {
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
    function each(list, fn) { for (var i = 0; list && i < list.length; i++) fn(list[i], i); }
    if (!v || !a.loaded) return out;
    // subtitles of their own, TTML documents (TS 102 796 A.2.5.3)
    function documents() {
      each(el.getElementsByTagName('param'), function (p) {
        var kind = (p.getAttribute('name') || '').trim().toLowerCase(), m = / *(srclang|src|label) *: */g, at, key = null, from, t = {};
        if (kind !== 'subtitles' && kind !== 'captions') return;
        var value = p.getAttribute('value') || '';
        while ((at = m.exec(value)) || key) {
          if (key) t[key] = value.slice(from, at ? at.index : undefined).trim();
          key = at && at[1];
          from = m.lastIndex;
          if (!at) break;
        }
        if (!t.src) return;
        // percent encoded as a whole, "http%3A%2F%2F...", which not every page does
        try { t.src = absolute(t.src.indexOf('://') < 0 ? decodeURIComponent(t.src) : t.src); } catch (e) { return; }
        add(2, { kind: kind, label: t.label, src: t.src }, window.__tvfTtml.url(v) === t.src, t.srclang);
        out[out.length - 1].encoding = 'application/ttml+xml';
      });
    }
    if (a.dash) {
      try {
        ['video', 'audio'].forEach(function (kind, type) {
          var now = a.dash.getCurrentTrackFor(kind);
          each(a.dash.getTracksFor(kind), function (t) {
            var roles = JSON.stringify([t.roles, t.accessibility]);
            add(type, t, !!now && now.index === t.index && now.id === t.id, t.lang, /descri|"1"/.test(roles), undefined);
          });
        });
        each(a.texts, function (t, i) {
          var roles = JSON.stringify([t.roles, t.accessibility]);
          add(2, { kind: /caption|"2"/.test(roles) ? 'captions' : 'subtitles', label: t.labels && t.labels[0] && t.labels[0].text, index: i },
              a.dash.isTextEnabled() && a.dash.getCurrentTextTrackIndex() === i, t.lang);
          if (/stpp|ttml/.test(t.codec + t.mimeType)) out[out.length - 1].encoding = 'application/ttml+xml';
        });
      } catch (e) { /* not ready yet */ }
      documents();
      return out;
    }
    each(v.videoTracks, function (t) { add(0, t, t.selected); });
    each(v.audioTracks, function (t) { add(1, t, t.enabled, t.language, /descriptions/.test(t.kind), undefined); });
    each(v.textTracks, function (t) {
      if (t.kind === 'subtitles' || t.kind === 'captions') add(2, t, t.mode === 'showing', t.language);
    });
    documents();
    return out;
  }
  function avSelect(el, c, on) {
    var all = avComponents(el), t;
    // the tracks of dash.js and the documents have an object made for this list
    function same(x, y) {
      return x === y || (!!x && !!y && x.kind !== undefined && (x.src || y.src ? x.src === y.src : x.index !== undefined && x.index === y.index));
    }
    if (c !== null && typeof c === 'object')
      t = all.filter(function (x) { return x.type === c.type && same(x.__track, c.__track); })[0];
    else {
      all = all.filter(function (x) { return x.type === Number(c); });
      t = all.filter(function (x) { return x.__active; })[0] || (on ? all[0] : undefined);
    }
    if (!t || t.__active === !!on || (t.type !== 2 && !on)) return;
    var a = el.__av, dash = a.dash;
    if (t.type === 2 && (t.__track.src || !on || window.__tvfTtml.url(a.video))) window.__tvfTtml.hide(a.video);
    if (t.type === 2 && t.__track.src && on) {
      if (dash) dash.setTextTrack(-1);
      all.forEach(function (x) { if (x.type === 2 && 'mode' in x.__track) x.__track.mode = 'disabled'; });
      window.__tvfTtml.show(a.video, t.__track.src);
    } else if (t.type === 2 && dash) {
      if (on) dash.enableText(true);
      dash.setTextTrack(on && !t.__track.src ? t.__track.index : -1);
    } else if (dash) dash.setCurrentTrack(t.__track);
    else {
      all.forEach(function (x) {
        if (x.type !== t.type) return;
        var chosen = on && x === t;
        if (x.type === 1) x.__track.enabled = chosen;
        else if (x.type === 2 && 'mode' in x.__track) x.__track.mode = chosen ? 'showing' : 'disabled';
        else if (x.type === 2) return;
        else x.__track.selected = chosen;
      });
    }
    selectedChanged(el, t.type);
  }

  // Playback in the HbbTV app (A/V object or its own <video>, even paused), for the extra
  // decoders below; "off" only after 1 s of quiet (ad -> content)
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
  // subtitles of the HTSP subscription with Component Tag (channel.components,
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
  var compsText = JSON.stringify(channel.components || []);
  window.__tvfComponents = function (list) {
    if (JSON.stringify(list) === compsText) return;   // the objects that the page has stay the same
    compsText = JSON.stringify(list);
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
  // languages follow TVF's UI language (TVF.lang, ISO 639-2), the country is that of the TV
  var configuration = (function () {
    var l = TVF.lang || 'deu';
    return {
      preferredAudioLanguage: l, preferredSubtitleLanguage: l, preferredUILanguage: l,
      preferredAudioLanguage47: TVF.lang47 || 'de', preferredSubtitleLanguage47: TVF.lang47 || 'de',
      countryId: TVF.country || 'DEU', regionId: 0, subtitlesEnabled: true, audioDescriptionEnabled: false,
      timeShiftSynchronized: false, dtt_network_ids: undefined,
      // no identifier of the device for the pages
      deviceId: '#4',
      requestAccessToDistinctiveIdentifier: function (callback) { later(function () { callback(false); }); }
    };
  })();

  // A page that copies its nodes (cloneNode(), innerHTML += ...) has copied the video of the object with them
  function copies(n) {
    if (n.localName === 'video' && nativeGetAttr.call(n, 'data-hbbtv-av') !== null && !n.__tvfOf) {
      nativeRemoveAttr.call(n, 'src');
      n.load();
      n.remove();
    }
  }
  new MutationObserver(function (ms) {
    for (var i = 0; i < ms.length; i++) {
      var m = ms[i];
      if (m.type === 'attributes') {
        if (m.target.localName === 'object') adopt(m.target);
        continue;
      }
      for (var j = 0; j < m.addedNodes.length; j++) {
        var n = m.addedNodes[j];
        if (n.nodeType !== 1) continue;
        if (n.localName === 'object') adopt(n);
        var inner = n.getElementsByTagName ? n.getElementsByTagName('object') : [];
        for (var k = 0; k < inner.length; k++) adopt(inner[k]);
        copies(n);
        if (n.querySelectorAll) Array.prototype.forEach.call(n.querySelectorAll('video[data-hbbtv-av]'), copies);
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
    var ev = new Event('StreamEvent');
    var values = { name: reg.name, data: hex || '', text: text || '', status: status, target: reg.obj, currentTarget: reg.obj };
    for (var n in values) Object.defineProperty(ev, n, { value: values[n], enumerable: true });
    try {
      if (typeof reg.listener === 'function') reg.listener.call(reg.obj, ev);
      else reg.listener.handleEvent(ev);
    } catch (e) { /* the app's own error */ }
  }
  // An object that leaves the channel loses its listeners (TS 102 796 8.2.1.1)
  function seDrop(el) {
    for (var i = seRegs.length - 1; i >= 0; i--) if (seRegs[i].obj === el) seRegs.splice(i, 1);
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
      // no type follows: the browser loads the address
      if (!isAv(el)) later(function () {
        if (el.__av && !nativeGetAttr.call(el, 'type')) noAv(el);
      });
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
      // still there after the change to the stopped state (TS 102 796 A.2.5.1)
      get: function () { var a = avOf(this); return a && (a.state === 6 || a.state === 0) ? a.error : undefined; },
      configurable: true
    });
    proto.play = function (speed) { return avPlay(this, speed); };
    proto.seek = function (ms) { return isAv(this) && avSeek(this, ms); };
    proto.setVolume = function (v) {
      v = Math.max(0, Math.min(100, Number(v)));
      if (isNaN(v)) return false;
      if (isBc(this)) return bcOf(this).state !== UNREALIZED && bcVolume(this, Math.round(v));
      if (!isAv(this)) return false;
      var a = av(this);
      a.volume = v;
      if (a.video) a.video.volume = a.volume / 100;
      return true;
    };
    proto.getVolume = function () {
      if (isBc(this)) return bcOf(this).volume;
      return this.__av && this.__av.volume !== undefined ? this.__av.volume : 100;
    };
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

    proto.getOwnerApplication = function () {
      if (managers.indexOf(this) < 0) managers.push(this);
      return app;
    };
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
      if (typeof listener !== 'function' && !(listener && typeof listener.handleEvent === 'function')) return;
      // only while the object presents the channel or is stopped (TS 102 796 8.2.1.1)
      if (!isBc(this) || (bcOf(this).state !== PRESENTING && bcOf(this).state !== STOPPED)) return;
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
    // HEVC up to UHD (TV with a UHD panel, TVF.uhd): the profile names of the
    // TV's own HbbTV browser (libHbbtv2Plugin) and its video_display_format - apps
    // such as ZDF only offer UHD to devices whose capabilities name them
    var HEVC_CAPS = (function () {
      var x = '';
      ['HEAAC', 'E-AC3'].forEach(function (audio) {
        ['HD_25_8', 'HD_25_10', 'UHD_25'].forEach(function (n) {
          n = '<video_profile name="MP4_HEVC_' + n + '_' + audio + '_EBUTTD" type="video/mp4"';
          x += n + '/>' + n + ' transport="dash"/>';
        });
      });
      return x + '<video_display_format width="3840" height="2160" frame_rate="50" bit_depth="10" colorimetry="bt709 bt2020"/>';
    })();
    window.__HBBTV_HEVC_CAPS = HEVC_CAPS;
    // H.264 in MP4 or DASH; more: further attributes. Subtitles in the stream come with DASH only
    var avcCaps = window.__HBBTV_AVC_CAPS = function (dash, more) {
      var x = '';
      (dash ? ['', '_EBUTTD'] : ['']).forEach(function (sub) {
        ['HEAAC', 'E-AC3'].forEach(function (audio) {
          ['SD', 'HD'].forEach(function (size) {
            x += '<video_profile name="MP4_AVC_' + size + '_25_' + audio + sub + '" type="video/mp4"' +
                 (dash ? ' transport="dash"' : '') + (more || '') + '/>';
          });
        });
      });
      return x;
    };
    // The document of TS 102 796 10.2.4.7 with what works here. drm.js uses it, too. Missing are the
    // profiles with MPEG-2 transport streams, and the synchronisation.
    var UHD = !!TVF.uhd;
    var capsXml = window.__HBBTV_CAPS_XML = function (options, audio, video) {
      return '<profilelist xmlns="urn:hbbtv:config:oitf:oitfCapabilities:2017-1">' +
        '<ui_profile name="OITF_HD_UIPROF+DVB_S+TRICKMODE' + options + '"><ext>' +
        '<parentalcontrol schemes="dvb-si">true</parentalcontrol><clientMetadata type="dvb-si">true</clientMetadata>' +
        '<temporalClipping/><pointer>true</pointer></ext></ui_profile>' +
        audio.map(function (a) { return '<audio_profile name="' + a + '"/>'; }).join('') + video +
        '<html5_media>true</html5_media>' +
        (TVF.inches > 0 ? '<display_size width="' + Math.round(TVF.inches * 2.54 * 16 / Math.sqrt(337)) + '" height="' +
          Math.round(TVF.inches * 2.54 * 9 / Math.sqrt(337)) + '" measurement_type="built-in"/>' : '') +
        ['video:25_Hz_H.264_AVC_HDTV_IRD'].concat(UHD ? ['video:50_Hz_HEVC_HDTV_10-bit_IRD', 'video:HEVC_UHDTV_IRD'] : [],
          'audio:MPEG-1_and_MPEG-2_backwards_compatible', 'audio:AC-3_and_enhanced_AC-3', 'audio:MPEG-4_AAC_family')
          .map(function (b) { return '<broadcast>urn:dvb:broadcast:ird:' + b + '</broadcast>'; }).join('') +
        '</profilelist>';
    };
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
              capsXml('', ['MPEG1_L3" type="audio/mpeg', 'HEAAC" type="audio/mp4', 'MP4_HEAAC" type="audio/mp4" transport="dash',
                           'MP4_E-AC3" type="audio/mp4', 'MP4_E-AC3" type="audio/mp4" transport="dash'],
                      avcCaps(true) + avcCaps(false) + (UHD ? HEVC_CAPS : '')), 'text/xml');
          return caps;
        }, configurable: true
      });
      // There is one decoder, it is free once the TV picture is stopped and no video plays (A.2.30)
      var decodes = function (uhd) {
        var stopped = independent || bcEls.some(function (el) { return bcOf(el).state === STOPPED; });
        return stopped && !mediaOn && (!uhd || TVF.uhd) ? 1 : 0;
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
  // What follows is about the page as a whole, not about its frames.
  if (TOP) post({ type: 'hbbtv-page' });
  if (TOP) document.addEventListener('DOMContentLoaded', function () {
    post({ type: 'hbbtv-loaded', url: String(window.location.href), pointer: pointer });
  });
  // The objects of the page before are gone. If the new one has not taken the picture when it
  // is loaded, it is TVF's again - also after a stop() of the page before.
  function each(name, args) {   // in the frames of this origin
    var any = false;
    for (var i = 0; i < window.frames.length; i++) {
      try { any = window.frames[i][name].apply(null, args) || any; } catch (e) { /* a foreign frame, or none of ours */ }
    }
    return any;
  }
  window.__tvfTaken = function () {
    return bcEls.some(function (el) { return bcOf(el).state !== UNREALIZED; }) || each('__tvfTaken', []);
  };
  // TVF only speaks to the top document
  ['__tvfMoved', '__tvfChannel', '__tvfBC', '__tvfComponents', '__tvfProgrammes', '__tvfSE'].forEach(function (name) {
    var here = window[name];
    window[name] = function () {
      here.apply(null, arguments);
      each(name, arguments);
    };
  });
  if (TOP) window.addEventListener('load', function () {
    if (!independent && !window.__tvfTaken()) post({ type: 'hbbtv-broadcast', on: true, why: 'new page' });
  });
  if (TOP) window.close = function () { post({ type: 'hbbtv-exit' }); };
})();
