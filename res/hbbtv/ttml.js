// SPDX-License-Identifier: GPL-3.0-or-later
// EBU-TT-D subtitles that come as a document of their own (TS 102 796 7.3.1.5): <track> elements of
// HTML5 media, which WebKit only reads as WebVTT, and the <param> elements of A/V objects (polyfill.js).
// Those within a DASH stream are drawn by dash.js.
(function () {
  'use strict';
  if (window.__tvfTtml) return;
  var TTS = /#styling$/, EBUTTS = 'urn:ebu:tt:style';

  // "hh:mm:ss.fff" or "12.5s", seconds; undefined = not given
  function seconds(v) {
    var m = /^(\d+):(\d\d):(\d\d(?:\.\d+)?)$/.exec(v || ''), o = /^([\d.]+)(h|m|s|ms)$/.exec(v || '');
    if (m) return m[1] * 3600 + m[2] * 60 + +m[3];
    return o ? o[1] * { h: 3600, m: 60, s: 1, ms: 0.001 }[o[2]] : undefined;
  }
  function parts(v) { return String(v || '').trim().split(/\s+/); }
  function percent(v, fallback) { return /^[\d.]+%$/.test(v) ? parseFloat(v) : fallback; }

  // The styling attributes of an element: those of the styles it refers to, then its own
  function styleOf(el, styles, into) {
    parts(el.getAttribute('style')).forEach(function (id) {
      if (styles[id]) for (var n in styles[id]) into[n] = styles[id][n];
    });
    for (var i = 0; i < el.attributes.length; i++) {
      var a = el.attributes[i];
      if (TTS.test(a.namespaceURI || '') || a.namespaceURI === EBUTTS) into[a.localName] = a.value;
    }
    return into;
  }
  function all(root, name) {
    return Array.prototype.filter.call(root.getElementsByTagName('*'), function (e) { return e.localName === name; });
  }
  function xmlId(el) { return el.getAttribute('xml:id') || el.getAttribute('id') || ''; }

  function parse(text) {
    var doc = new DOMParser().parseFromString(text, 'text/xml'), tt = doc.documentElement;
    if (!tt || tt.localName !== 'tt') return null;
    var grid = Array.prototype.filter.call(tt.attributes, function (a) { return a.localName === 'cellResolution'; })[0];
    var cells = parts(grid ? grid.value : '32 15'), styles = {}, regions = {};
    all(tt, 'style').forEach(function (s) { if (xmlId(s)) styles[xmlId(s)] = s; });
    // a style may refer to others
    function resolve(id, seen) {
      var s = styles[id];
      if (!s || !s.attributes) return;
      styles[id] = {};
      parts(s.getAttribute('style')).forEach(function (r) { if (seen.indexOf(r) < 0) resolve(r, seen.concat(id)); });
      styles[id] = styleOf(s, styles, {});
    }
    Object.keys(styles).forEach(function (id) { resolve(id, [id]); });
    all(tt, 'region').forEach(function (r) { regions[xmlId(r)] = styleOf(r, styles, {}); });
    // the time of a paragraph or span is relative to that of the element around it
    var body = all(tt, 'body')[0], ps = [];
    (function walk(el, from, to, region, chain) {
      var b = seconds(el.getAttribute('begin')), e = seconds(el.getAttribute('end')), d = seconds(el.getAttribute('dur'));
      if (e === undefined && d !== undefined) e = (b || 0) + d;
      to = e === undefined ? to : Math.min(to, from + e);
      from += b || 0;
      region = el.getAttribute('region') || region;
      chain = chain.concat(styleOf(el, styles, {}));
      if (el.localName === 'p') ps.push({ el: el, from: from, to: to, region: region, chain: chain });
      else for (var c = el.firstElementChild; c; c = c.nextElementSibling) walk(c, from, to, region, chain);
    })(body || tt, 0, Infinity, '', []);
    return { columns: +cells[0] || 32, rows: +cells[1] || 15, styles: styles, regions: regions, ps: ps,
             preserve: tt.getAttribute('xml:space') === 'preserve' };
  }

  var SANS = 'TiresiasScreenfont, sans-serif', MONO = '"Letter Gothic", monospace';
  var FAMILY = { sansSerif: SANS, proportionalSansSerif: SANS, monospace: MONO, monospaceSansSerif: MONO, monospaceSerif: MONO,
                 serif: 'serif', proportionalSerif: 'serif', 'default': SANS };
  // One element of the document as HTML. size: font size of the parent in pixels
  function dress(html, s, size) {
    var c = html.style, px = s.fontSize ? percent(parts(s.fontSize).pop(), 100) / 100 * size : size;
    c.fontSize = px + 'px';
    if (s.color) c.color = s.color;
    if (s.fontFamily) c.fontFamily = s.fontFamily.split(',').map(function (f) { return FAMILY[f.trim()] || f.trim(); }).join(', ');
    if (s.fontStyle) c.fontStyle = s.fontStyle;
    if (s.fontWeight) c.fontWeight = s.fontWeight;
    if (s.textDecoration) c.textDecoration = s.textDecoration.replace('lineThrough', 'line-through');
    if (s.direction) c.direction = s.direction;
    if (s.unicodeBidi) c.unicodeBidi = s.unicodeBidi === 'bidiOverride' ? 'bidi-override' : s.unicodeBidi;
    if (s.wrapOption === 'noWrap') c.whiteSpace = 'nowrap';
    if (s.lineHeight) c.lineHeight = percent(s.lineHeight, 0) ? percent(s.lineHeight) / 100 : 'normal';
    return px;
  }
  // The content of a paragraph. now: since the paragraph has begun; marks: the pieces with a background, texts: all of them
  function inline(from, to, size, d, now, marks, texts) {
    for (var n = from.firstChild; n; n = n.nextSibling) {
      if (n.nodeType === 3 || n.nodeType === 4) {
        if (d.preserve && /^[ \t\r\n]*\n[ \t\r\n]*$/.test(n.data)) continue; // between the elements
        var text = document.createElement('span');
        text.textContent = d.preserve ? n.data : n.data.replace(/[ \t\r\n]+/g, ' ');
        texts.push(text);
        to.appendChild(text);
      } else if (n.localName === 'br') to.appendChild(document.createElement('br'));
      else if (n.localName === 'span') {
        var b = seconds(n.getAttribute('begin')), e = seconds(n.getAttribute('end'));
        if ((b !== undefined && now < b) || (e !== undefined && now >= e)) continue;
        var s = document.createElement('span'), style = styleOf(n, d.styles, {}), px = dress(s, style, size);
        if (style.backgroundColor) marks.push({ el: s, color: style.backgroundColor });
        inline(n, s, px, d, now, marks, texts);
        to.appendChild(s);
      }
    }
  }

  // The backgrounds of a paragraph's text, line by line: ebutts:linePadding widens a line at both ends,
  // itts:fillLineGap closes the gaps between the lines
  function backgrounds(area, marks, texts, pad, fill) {
    var at = area.getBoundingClientRect(), k = at.width ? area.offsetWidth / at.width : 1, lines = [];
    function lineOf(r) {
      var c = (r.top + r.bottom) / 2;
      return lines.filter(function (l) { return c > l.top && c < l.bottom; })[0];
    }
    texts.forEach(function (t) {
      Array.prototype.forEach.call(t.getClientRects(), function (r) {
        if (!r.width) return;
        var l = lineOf(r);
        if (!l) lines.push({ left: r.left, right: r.right, top: r.top, bottom: r.bottom });
        else {
          l.left = Math.min(l.left, r.left);
          l.right = Math.max(l.right, r.right);
          l.top = Math.min(l.top, r.top);
          l.bottom = Math.max(l.bottom, r.bottom);
        }
      });
    });
    lines.sort(function (x, y) { return x.top - y.top; });
    lines.forEach(function (l, i) {
      var next = lines[i + 1];
      if (fill && next && next.top > l.bottom) l.to = next.from = (l.bottom + next.top) / 2;
    });
    marks.forEach(function (m) {
      Array.prototype.forEach.call(m.block ? [m.el.getBoundingClientRect()] : m.el.getClientRects(), function (r) {
        var l = m.block ? null : lineOf(r), b = document.createElement('div');
        if (!r.width || (!l && !m.block)) return;
        var left = l && r.left <= l.left + 1 ? r.left - pad / k : r.left, right = l && r.right >= l.right - 1 ? r.right + pad / k : r.right;
        var top = l && l.from !== undefined ? l.from : r.top, bottom = l && l.to !== undefined ? l.to : r.bottom;
        b.style.cssText = 'position:absolute;z-index:-1;left:' + (left - at.left) * k + 'px;top:' + (top - at.top) * k + 'px;width:' +
                          (right - left) * k + 'px;height:' + (bottom - top) * k + 'px';
        b.style.backgroundColor = m.color;
        area.appendChild(b);
      });
    });
  }

  function render(box, d, time) {
    var w = box.host.clientWidth, h = box.host.clientHeight, row = h / d.rows, column = w / d.columns, made = {};
    box.textContent = '';
    var later = [];
    d.ps.forEach(function (p) {
      if (time < p.from || time >= p.to) return;
      var r = d.regions[p.region] || {}, area = made[p.region];
      if (!area) {
        var o = parts(r.origin), x = parts(r.extent), pad = parts(r.padding);
        area = made[p.region] = document.createElement('div');
        area.style.cssText = 'position:absolute;isolation:isolate;box-sizing:border-box;display:flex;flex-direction:column;white-space:' +
                             (d.preserve ? 'pre-wrap' : 'normal');
        area.style.left = percent(o[0], 0) + '%';
        area.style.top = percent(o[1], 0) + '%';
        area.style.width = percent(x[0], 100) + '%';
        area.style.height = percent(x[1], 100) + '%';
        area.style.justifyContent = { center: 'center', after: 'flex-end' }[r.displayAlign] || 'flex-start';
        area.style.overflow = r.overflow === 'visible' ? 'visible' : 'hidden';
        // before end after start -> top right bottom left, of the height and the width of the region
        pad = pad.map(function (v) { return percent(v, 0) / 100; });
        if (pad.length === 1) pad = [pad[0], pad[0], pad[0], pad[0]];
        else if (pad.length === 2) pad = [pad[0], pad[1], pad[0], pad[1]];
        else if (pad.length === 3) pad = [pad[0], pad[1], pad[2], pad[1]];
        var rh = percent(x[1], 100) / 100 * h, rw = percent(x[0], 100) / 100 * w;
        if (r.padding) area.style.padding = pad[0] * rh + 'px ' + pad[1] * rw + 'px ' + pad[2] * rh + 'px ' + pad[3] * rw + 'px';
        dress(area, r, row);
        if (r.backgroundColor) area.style.backgroundColor = r.backgroundColor;
        area.style.color = r.color || '#fff';
        area.style.fontFamily = area.style.fontFamily || FAMILY['default'];
        box.appendChild(area);
      }
      var para = document.createElement('div'), s = {}, size = r.fontSize ? percent(parts(r.fontSize).pop(), 100) / 100 * row : row;
      p.chain.forEach(function (c) {
        if (c.fontSize) size *= percent(parts(c.fontSize).pop(), 100) / 100;
        for (var n in c) if (n !== 'fontSize') s[n] = c[n];
      });
      dress(para, s, size);
      var align = { left: 'left', center: 'center', right: 'right', start: 'start', end: 'end' }[s.textAlign || r.textAlign] || 'start';
      para.style.textAlign = align;
      var into = para, rows = s.multiRowAlign;
      if (rows && rows !== 'auto') { // the lines among themselves
        into = document.createElement('div');
        into.style.cssText = 'display:inline-block;text-align:' + rows;
        para.appendChild(into);
      }
      var marks = s.backgroundColor ? [{ el: para, color: s.backgroundColor, block: true }] : [], texts = [];
      var pad = parseFloat(s.linePadding || r.linePadding || 0) * column || 0;
      if (pad) { // makes the room for it
        var line = document.createElement('span');
        line.style.cssText = '-webkit-box-decoration-break:clone;box-decoration-break:clone;padding:0 ' + pad + 'px';
        into.appendChild(line);
        into = line;
      }
      inline(p.el, into, size, d, time - p.from, marks, texts);
      area.appendChild(para);
      later.push(function () { backgrounds(area, marks, texts, pad, (s.fillLineGap || r.fillLineGap) === 'true'); });
    });
    // when everything has its place
    later.forEach(function (f) { f(); });
  }
  // which paragraphs and spans are on, to draw only when that changes
  function state(d, time) {
    return d.ps.map(function (p, i) {
      if (time < p.from || time >= p.to) return '';
      return i + ':' + all(p.el, 'span').map(function (s) {
        var b = seconds(s.getAttribute('begin')), e = seconds(s.getAttribute('end'));
        return (b === undefined || time - p.from >= b) && (e === undefined || time - p.from < e) ? 1 : 0;
      }).join('');
    }).join('|');
  }

  // What TVF lays over a video comes right after it in the document: first the hole for LG's player
  // (media.js), then the subtitles
  function layer(v, box) {
    var last = v;
    box.__tvfLayer = true;
    for (var n = v.nextSibling; n && n.__tvfLayer; n = n.nextSibling) {
      if (n === box) return;
      last = n;
    }
    v.parentNode.insertBefore(box, last.nextSibling);
  }

  var shown = []; // {video, url, doc, box, root, key}
  function place(s) {
    var v = s.video, c = getComputedStyle(v), b = s.box.style;
    layer(v, s.box);
    b.display = v.getClientRects().length ? 'block' : 'none';
    b.position = c.position === 'fixed' ? 'fixed' : 'absolute';
    b.left = (c.position === 'fixed' ? v.getBoundingClientRect().left : v.offsetLeft) + 'px';
    b.top = (c.position === 'fixed' ? v.getBoundingClientRect().top : v.offsetTop) + 'px';
    b.width = v.offsetWidth + 'px';
    b.height = v.offsetHeight + 'px';
    b.zIndex = c.zIndex;
  }
  function tick() {
    tracked = tracked.filter(function (ref) {
      var v = ref.deref();
      if (v) follow(v);
      return v;
    });
    shown.forEach(function (s) {
      if (!s.video.isConnected) { // it may come back
        s.box.remove();
        s.key = null;
        return;
      }
      if (!s.doc) return;
      place(s);
      var key = state(s.doc, s.video.currentTime) + '/' + s.box.clientWidth + 'x' + s.box.clientHeight;
      if (key === s.key) return;
      s.key = key;
      render(s.root, s.doc, s.video.currentTime);
    });
    if (!shown.length && !tracked.length) { clearInterval(timer); timer = null; }
  }
  function run() { if (!timer) timer = setInterval(tick, 100); }
  var timer = null, docs = []; // the last documents: {url, doc}
  function load(url, done) {
    var known = docs.filter(function (o) { return o.url === url; })[0];
    if (known) return done(known.doc);
    var x = new XMLHttpRequest();
    x.onload = function () {
      var d = null;
      try { if (x.status >= 200 && x.status < 300) d = parse(x.responseText); } catch (e) { /* no TTML */ }
      if (d) docs = docs.concat({ url: url, doc: d }).slice(-3);
      done(d);
    };
    x.onerror = function () { done(null); };
    try { x.open('GET', url); x.send(); } catch (e) { done(null); }
  }
  function hide(video) {
    shown = shown.filter(function (s) {
      if (s.video === video) s.box.remove();
      return s.video !== video;
    });
  }
  function show(video, url) {
    var s = { video: video, url: url, doc: null, key: null, box: document.createElement('div') };
    hide(video);
    // the style sheets of the page are not for the subtitles
    s.box.style.cssText = 'all:initial;overflow:hidden;pointer-events:none';
    s.root = s.box.attachShadow({ mode: 'open' });
    shown.push(s);
    load(url, function (d) {
      s.doc = d;
      if (d) return;
      console.log('TVF: no TTML subtitles');
      shown = shown.filter(function (x) { return x !== s; });
    });
    run();
  }
  window.__tvfTtml = { show: show, hide: hide, parse: parse, layer: layer,
                       url: function (video) { var s = shown.filter(function (x) { return x.video === video; })[0]; return s && s.url; } };

  // <track>: WebKit has loaded it and found no WebVTT. Its TextTrack stays, with the mode that the page sets
  var tracked = []; // the videos with such tracks
  function follow(video) {
    var on = null, url = window.__tvfTtml.url(video);
    // (one that the page has removed must not be held here)
    if (video.isConnected) Array.prototype.forEach.call(video.querySelectorAll('track'), function (t) {
      if (t.__ttml && t.__ttml.doc && t.__ttml.url === t.src && t.track.mode === 'showing') on = t.src;
    });
    if (on ? url !== on : url) {
      hide(video);
      if (on) show(video, on);
    }
  }
  document.addEventListener('error', function (e) {
    var t = e.target, video = t && t.localName === 'track' ? t.parentNode : null, url;
    if (!video || !t.track || !(video instanceof HTMLMediaElement)) return;
    url = t.src;
    if (t.__ttml && t.__ttml.url === url) return;
    t.__ttml = { url: url, doc: null };
    load(url, function (d) {
      if (t.__ttml.url === url) t.__ttml.doc = d;
      if (!d) return;
      if (!tracked.some(function (r) { return r.deref() === video; })) tracked.push(new WeakRef(video));
      follow(video);
      run();
    });
  }, true);
})();
