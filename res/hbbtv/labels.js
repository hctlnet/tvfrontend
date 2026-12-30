// SPDX-License-Identifier: GPL-3.0-or-later
// What there is to see of the page, for src/app/hbbweb.c.
// window.__tvfShows() -> whether there is anything at all. An app that asks for the arrows, OK and Back before the
// viewer has opened it with Red gets them only then. Empty and transparent elements do not count, nor does what lies
// outside of the window. A frame of another origin counts, as nobody can look into it.
window.__tvfShows = (function () {
  'use strict';
  var FAINT = 0.1, MIN = 4;   // less than that nobody sees

  function solid(color) {
    var m = /rgba?\([\d.]+, [\d.]+, [\d.]+(?:, ([\d.]+))?\)/.exec(color);
    return !m || m[1] === undefined || +m[1] >= FAINT;
  }
  function cut(a, b) { return {l: Math.max(a.l, b.l), t: Math.max(a.t, b.t), r: Math.min(a.r, b.r), b: Math.min(a.b, b.b)}; }
  function open(a) { return a.r - a.l >= MIN && a.b - a.t >= MIN; }
  function drawn(canvas) {   // is there anything on it?
    var c = document.createElement('canvas'), x = c.getContext('2d');
    c.width = 64;
    c.height = 36;
    try {
      x.drawImage(canvas, 0, 0, 64, 36);
      for (var d = x.getImageData(0, 0, 64, 36).data, i = 3; i < d.length; i += 4) if (d[i] > 25) return true;
      return false;
    } catch (e) { return !!(canvas.width && canvas.height); /* tainted */ }
  }
  function text(node, clip, dx, dy) {
    if (!/\S/.test(node.nodeValue)) return false;
    var r = node.ownerDocument.createRange();
    r.selectNodeContents(node);
    for (var i = 0, l = r.getClientRects(); i < l.length; i++)
      if (open(cut(clip, {l: l[i].left + dx, t: l[i].top + dy, r: l[i].right + dx, b: l[i].bottom + dy}))) return true;
    return false;
  }
  // el or something in it, within clip; dx, dy = place of its document in the window
  function look(el, clip, dx, dy) {
    var cs = getComputedStyle(el);
    if (cs.display === 'none' || +cs.opacity < FAINT) return false;
    var q = el.getBoundingClientRect(), tag = el.tagName.toUpperCase();
    var box = cut(clip, {l: q.left + dx, t: q.top + dy, r: q.right + dx, b: q.bottom + dy});
    if (cs.visibility === 'visible') {
      if (open(box)) {
        if (cs.backgroundColor !== 'transparent' && solid(cs.backgroundColor)) return true;
        if (cs.backgroundImage !== 'none') return true;
        if (['Top', 'Right', 'Bottom', 'Left'].some(function (s) { return parseFloat(cs['border' + s + 'Width']) >= 1 && cs['border' + s + 'Style'] !== 'none' && solid(cs['border' + s + 'Color']); })) return true;
        if (tag === 'IMG' && el.complete && el.naturalWidth > 1) return true;
        if (tag === 'VIDEO' && el.readyState > 1 && !el.ended) return true;
        if (tag === 'CANVAS' && drawn(el)) return true;
        if (tag === 'SVG') return !!el.firstElementChild;
        if (tag === 'IFRAME' || tag === 'FRAME') {
          var doc = null;
          try { doc = el.contentDocument; } catch (e) { /* another origin */ }
          if (!doc) return true;
          return !!doc.body && look(doc.body, box, q.left + dx + el.clientLeft, q.top + dy + el.clientTop);
        }
      }
    }
    if (cs.overflowX !== 'visible' && cs.overflowY !== 'visible' && tag !== 'BODY') {
      if (!open(box)) return false;
      clip = box;
    }
    if (cs.visibility === 'visible' && solid(cs.color))
      for (var n = el.firstChild; n; n = n.nextSibling) if (n.nodeType === 3 && text(n, clip, dx, dy)) return true;
    for (var c = el.firstElementChild; c; c = c.nextElementSibling) if (look(c, clip, dx, dy)) return true;
    return false;
  }
  return function () {
    return !!document.body && look(document.body, {l: 0, t: 0, r: window.innerWidth, b: window.innerHeight}, 0, 0);
  };
})();

// What the page on the screen writes next to the signs of its colour keys, for a remote that shows it on its own
// keys: src/app/hbbweb.c runs this now and then while one asks. HbbTV knows no such labels. They are read from what
// is visible, without rules for single broadcasters, and only if there is no doubt; otherwise there is no label.
// A sign is a small coloured box or picture, or an element that is named after the colour. Signs count if two or
// more colours are drawn alike, each once, below or beside another one. A single one has to be called a key as well.
// window.__tvfLabels(keys): keys = the colours wanted (1 red, 2 green, 4 yellow, 8 blue) -> [red, green, yellow, blue]
// (assigned here: packaging minifies this file and would drop the value of a mere expression)
window.__tvfLabels = (function () {
  'use strict';
  var NAMES = [/^(?:red|rot|rouge|rojo|rosso)$/, /^(?:green|gruen|grün|vert|verde)$/, /^(?:yellow|gelb|jaune|amarillo|giallo)$/, /^(?:blue|blau|bleu|azul|blu)$/];
  var AROUND = /^(?:btn|button|key|taste|icon|ico|color|colour)|(?:btn|button|key|taste|icon|ico)$/g;
  var SMALL = 48, OTHER = 4, pictures = {}, loads = 0;

  // the colour that a class or an id speaks of, or -1. The name of a picture says nothing: one file has several signs
  function named(s) {
    var c = -1;
    (s.match(/[A-Z]?[a-z\u00df-\u017f]+|[A-Z\u00c0-\u00de]+(?![a-z])/g) || []).forEach(function (part) {
      var p = part.toLowerCase().replace(AROUND, '');
      for (var i = 0; i < 4; i++) if (NAMES[i].test(p)) c = c < 0 || c === i ? i : OTHER;
    });
    return c === OTHER ? -1 : c;
  }
  // 0..3 = a colour of the keys, OTHER = another one, -1 = none (grey, dark)
  function hue(r, g, b) {
    var hi = Math.max(r, g, b), lo = Math.min(r, g, b), d = hi - lo;
    if (hi < 90 || d < hi * 0.45) return -1;
    var h = 60 * (hi === r ? (g - b) / d + (g < b ? 6 : 0) : hi === g ? (b - r) / d + 2 : (r - g) / d + 4);
    return h >= 335 || h <= 14 ? 0 : h >= 80 && h <= 168 ? 1 : h >= 43 && h <= 68 ? 2 : h >= 185 && h <= 252 ? 3 : OTHER;
  }
  function css(color) {
    var m = /rgba?\((\d+), (\d+), (\d+)(?:, ([\d.]+))?\)/.exec(color);
    return !m || (m[4] !== undefined && +m[4] < 0.6) ? -1 : hue(+m[1], +m[2], +m[3]);
  }
  // the colour of a small picture. One from another origin does not show its pixels
  function picture(url, w, h, cs) {
    var p = pictures[url];
    if (!p) {
      if (loads++ > 60) return -1;
      p = pictures[url] = {img: new Image(), at: {}};
      p.img.src = url;
    }
    if (!p.img.complete || !p.img.naturalWidth) return -1;
    var key = cs ? [w, h, cs.backgroundPosition, cs.backgroundSize].join() : w + ',' + h;
    if (key in p.at) return p.at[key];
    var c = document.createElement('canvas'), x = c.getContext('2d'), iw = p.img.naturalWidth, ih = p.img.naturalHeight, l = 0, t = 0, n = [0, 0, 0, 0, 0], ink = 0;
    c.width = w = Math.max(1, Math.round(w));
    c.height = h = Math.max(1, Math.round(h));
    if (cs) {
      var size = cs.backgroundSize.split(' '), pos = cs.backgroundPosition.split(' '), k = size[0] === 'cover' ? Math.max(w / iw, h / ih) : size[0] === 'contain' ? Math.min(w / iw, h / ih) : 0;
      var len = function (v, all) { return /%$/.test(v) ? all * parseFloat(v) / 100 : parseFloat(v); };
      var sw = k ? iw * k : len(size[0], w), sh = k ? ih * k : len(size[1] || 'auto', h);
      if (!(sw > 0)) sw = sh > 0 ? iw * sh / ih : iw;
      if (!(sh > 0)) sh = ih * sw / iw;
      iw = sw;
      ih = sh;
      l = len(pos[0], w - iw) || 0;
      t = len(pos[1] || '0', h - ih) || 0;
    } else {
      iw = w;
      ih = h;
    }
    var r = -1;
    try {
      x.drawImage(p.img, l, t, iw, ih);
      for (var d = x.getImageData(0, 0, w, h).data, i = 0; i < d.length; i += 4) {
        if (d[i + 3] < 128) continue;
        ink++;
        var o = hue(d[i], d[i + 1], d[i + 2]);
        if (o >= 0) n[o]++;
      }
      var sum = n[0] + n[1] + n[2] + n[3] + n[4], best = n.indexOf(Math.max.apply(null, n));
      if (sum >= ink * 0.4 && sum >= 20) r = n[best] >= sum * 0.85 ? best : OTHER;
    } catch (e) { /* tainted */ }
    return p.at[key] = r;
  }
  function clean(s) { return s.replace(/[\s\u00a0]+/g, ' ').trim(); }
  function good(s) { return s.length <= 40 && /[A-Za-z\u00c0-\u024f\u0370-\u04ff]/.test(s); }

  return function (keys) {
    var W = window.innerWidth, H = window.innerHeight, signs = [], docs = [], lines = null, count = 0;

    function shown(el) {   // opacity is not inherited
      for (; el && el.nodeType === 1; el = el.parentNode) if (+getComputedStyle(el).opacity < 0.3) return false;
      return true;
    }
    // the elements of a document and of its frames, positions in those of the window
    function look(doc, dx, dy) {
      docs.push({doc: doc, dx: dx, dy: dy});
      var all = doc.body ? doc.body.getElementsByTagName('*') : [];
      for (var i = 0; i < all.length && count < 9000; i++, count++) {
        var el = all[i], b = el.getBoundingClientRect(), l = b.left + dx, t = b.top + dy, w = b.width, h = b.height;
        if (w < 5 || h < 5) continue;
        if (el.tagName === 'IFRAME' || el.tagName === 'FRAME') {
          var inner = null;
          try { inner = el.contentDocument; } catch (e) { /* another origin */ }
          if (inner && getComputedStyle(el).visibility === 'visible' && shown(el)) look(inner, l + el.clientLeft, t + el.clientTop);
          continue;
        }
        if (h > 80 || w > 520 || l < 0 || t < 0 || l + w > W + 1 || t + h > H + 1) continue;
        var cs = getComputedStyle(el);
        if (cs.visibility !== 'visible') continue;
        var small = w <= SMALL && h <= SMALL, own = clean(el.innerText || ''), cls = typeof el.className === 'string' ? el.className : '';
        var url = el.tagName === 'IMG' ? el.src : (/^url\("?(.*?)"?\)$/.exec(cs.backgroundImage) || [])[1] || '';
        var name = named(cls + ' ' + (el.id || '')), c = css(cs.backgroundColor);
        if (/^[\u25a0\u25aa\u25cf\u25fc\u2022\u2b24\u2b1b]$/.test(own)) {   // a square or a dot as a character
          c = css(cs.color);
          own = '';
        }
        if (own ? name < 0 || !good(own) : !small) continue;
        if (name < 0 && c < 0 && !url) continue;
        signs.push({el: el, name: name, c: c, key: /btn|button|key|taste/i.test(cls + ' ' + el.id), url: c < 0 ? url : '', cs: el.tagName === 'IMG' ? null : cs, small: small,
                    l: l, r: l + w, w: w, h: h, m: t + h / 2, own: own, kind: own ? 'text ' + Math.round(h) : Math.round(w) + 'x' + Math.round(h)});
      }
    }
    function text() {
      if (lines) return lines;
      lines = [];
      docs.forEach(function (d) {
        var walk = d.doc.createTreeWalker(d.doc.body || d.doc, NodeFilter.SHOW_TEXT, null, false), r = d.doc.createRange(), n;
        while ((n = walk.nextNode()) && lines.length < 3000) {
          var s = clean(n.nodeValue), p = n.parentNode;
          if (!s || !p || p.nodeType !== 1 || getComputedStyle(p).visibility !== 'visible') continue;
          r.selectNodeContents(n);
          var box = r.getClientRects();
          if (box.length && box[0].width) lines.push({text: s, n: box.length, l: box[0].left + d.dx, r: box[0].right + d.dx, m: (box[0].top + box[0].bottom) / 2 + d.dy, el: p});
        }
      });
      return lines.sort(function (a, b) { return a.l - b.l; });
    }
    // the text that begins right of the sign and is nearer to it than to the next sign in the line
    function beside(s, next) {
      var end = next ? next.l : W, at = s.r, out = [], l = text();
      for (var k = 0; k < l.length; k++) {
        var x = l[k];
        if (Math.abs(x.m - s.m) > Math.max(10, s.h / 2) || x.l < at - 3 || x.l >= end || s.el.contains(x.el) || !shown(x.el)) continue;
        if (x.n > 1 || x.l - at > (out.length ? 14 : 36)) break;
        out.push(x);
        at = x.r;
      }
      if (!out.length || (next && end - at < out[0].l - s.r)) return '';
      return clean(out.map(function (x) { return x.text; }).join(' '));
    }

    look(document, 0, 0);
    signs = signs.filter(function (s) {
      if (!s.own && !beside(s, null)) return false;
      if (s.url) s.c = picture(s.url, s.w, s.h, s.cs);
      if (s.small && s.c >= 0 && s.c !== s.name) s.name = -1;   // it is not what it is called
      s.sure = s.key && s.name >= 0 && s.c === s.name && !(s.own && !s.url);   // not a coloured badge
      if (s.name >= 0) s.c = s.name;
      return s.c >= 0;
    });
    var kinds = {}, found = [null, null, null, null], doubt = [];
    signs.forEach(function (s) { (kinds[s.kind] = kinds[s.kind] || []).push(s); });
    Object.keys(kinds).forEach(function (kind) {
      var g = kinds[kind].filter(function (s) { return shown(s.el); }).map(function (s, i, a) {
        var row = a.filter(function (o) { return o !== s && o.l >= s.r && Math.abs(o.m - s.m) <= 10; }).sort(function (x, y) { return x.l - y.l; });
        s.label = s.own || beside(s, row[0]);
        return s;
      }).filter(function (s, i, a) {   // an element within another one that is named alike is the same sign
        return s.label && !a.some(function (o) { return o !== s && o.c === s.c && o.label === s.label && o.el.contains(s.el); });
      });
      var seen = {}, twice = false;
      g.forEach(function (s) { twice = twice || !!seen[s.c]; seen[s.c] = true; });
      if (twice || seen[OTHER]) return;   // dots of a list or a legend
      g.forEach(function (s) {
        var mate = g.some(function (o) { return o.c !== s.c && (Math.abs(o.m - s.m) <= 10 || Math.abs(o.l - s.l) <= 10); });
        if (!(mate || (s.sure && g.length === 1)) || !good(s.label)) return;
        if (found[s.c] !== null && found[s.c] !== s.label) doubt[s.c] = true;
        found[s.c] = s.label;
      });
    });
    return found.map(function (t, i) { return keys >> i & 1 && !doubt[i] ? t : null; });
  };
})();
